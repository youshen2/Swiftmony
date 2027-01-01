// fs-verity for native libraries installed from the read-only firmware.
// CommonCrypto measures file data. Security.framework validates the release
// certificate chain and the detached CMS signature. No host trust roots are used.
#include "../Kernel/Process.hpp"
#include <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <span>
#include <ranges>

namespace {
using Bytes = std::span<const u8>;
using Hash = std::array<u8, CC_SHA256_DIGEST_LENGTH>;
constexpr u32 block = 4096;
constexpr u32 enable = 0x40806685, enableCode = 0x408066c8, measure = 0xc0046686;
struct Request {
    u32 version, algorithm, blockSize, saltSize;
    u64 salt;
    u32 signatureSize, pad;
    u64 signature;
    u64 reserved[5];
    u32 padding, pageInfoSize;
    u64 pageInfoOffset, treeOffset, rootHash, dataSize;
    u32 flags, codeVersion;
};
static_assert(sizeof(Request) == 128);

Hash digest(Bytes data) {
    Hash result;
    CC_SHA256(data.data(), (CC_LONG)data.size(), result.data());
    return result;
}

Hash measurement(Bytes data, Bytes salt) {
    // SHA-256 leaves and all interior nodes are zero-padded to one filesystem
    // block. A nonempty salt is padded to the SHA-256 compression block size.
    std::array<u8, block + 64> input{};
    std::copy(salt.begin(), salt.end(), input.begin());
    auto prefix = salt.empty() ? 0 : 64;
    auto length = data.size();
    std::vector<u8> level;
    Hash root{};
    while (!data.empty()) {
        std::vector<u8> next;
        next.reserve((data.size() + block - 1) / block * root.size());
        while (!data.empty()) {
            auto n = std::min<size_t>(block, data.size());
            memcpy(input.data() + prefix, data.data(), n);
            if (n < block)
                memset(input.data() + prefix + n, 0, block - n);
            auto hash = digest(Bytes(input.data(), block + prefix));
            next.insert(next.end(), hash.begin(), hash.end());
            data = data.subspan(n);
        }
        if (next.size() == root.size()) {
            std::copy(next.begin(), next.end(), root.begin());
            break;
        }
        level = std::move(next);
        data = level;
    }
    std::array<u8, 256> descriptor{1, 1, 12, static_cast<u8>(salt.size())};
    memcpy(descriptor.data() + 8, &length, 8);
    std::copy(root.begin(), root.end(), descriptor.begin() + 16);
    std::copy(salt.begin(), salt.end(), descriptor.begin() + 80);
    return digest(descriptor);
}

// Strict DER reader for the detached SignedData form used in OHOS native
// library records. Unsupported encodings are rejected before calling Security.
struct Invalid {};
void require(bool value) {
    if (!value)
        throw Invalid{};
}
struct DER {
    Bytes bytes;
    bool has(u8 tag) const { return !bytes.empty() && bytes[0] == tag; }
    void end() const { require(bytes.empty()); }
    DER take(u8 tag, Bytes *encoded = nullptr) {
        require(bytes.size() >= 2 && bytes[0] == tag);
        size_t n = bytes[1], offset = 2;
        if (n & 128) {
            auto digits = n & 127;
            require(digits && digits <= 4 && bytes.size() >= 2 + digits && bytes[2] != 0);
            n = 0;
            while (digits--)
                n = n * 256 + bytes[offset++];
            require(n >= 128);
        }
        require(n <= bytes.size() - offset);
        if (encoded)
            *encoded = bytes.first(offset + n);
        DER result{bytes.subspan(offset, n)};
        bytes = bytes.subspan(offset + n);
        return result;
    }
    void expect(u8 tag, std::initializer_list<u8> expected) {
        require(std::ranges::equal(take(tag).bytes, expected));
    }
    unsigned digestLength() {
        auto algorithm = take(0x30);
        auto oid = algorithm.take(6).bytes;
        constexpr std::array<u8, 8> sha2 = {0x60, 0x86, 0x48, 1, 0x65, 3, 4, 2};
        require(oid.size() == 9 && std::ranges::equal(oid.first(8), sha2));
        require(oid[8] == 1 || oid[8] == 2);
        if (algorithm.has(5))
            algorithm.expect(5, {});
        algorithm.end();
        return oid[8] == 1 ? CC_SHA256_DIGEST_LENGTH : CC_SHA384_DIGEST_LENGTH;
    }
};

NSData *dataOf(Bytes bytes) { return [NSData dataWithBytes:bytes.data() length:bytes.size()]; }

// Match the firmware's complete ordered distinguished names, including the
// organization and unit. Reject ambiguous multi-valued or escaped forms.
NSString *distinguishedName(DER name) {
    NSMutableArray *parts = [NSMutableArray array];
    while (name.has(0x31)) {
        auto set = name.take(0x31);
        auto item = set.take(0x30);
        set.end();
        auto oid = item.take(6).bytes;
        require(oid.size() == 3 && oid[0] == 0x55 && oid[1] == 4);
        NSString *field;
        switch (oid[2]) {
        case 3:
            field = @"CN";
            break;
        case 6:
            field = @"C";
            break;
        case 7:
            field = @"L";
            break;
        case 8:
            field = @"ST";
            break;
        case 10:
            field = @"O";
            break;
        case 11:
            field = @"OU";
            break;
        default:
            throw Invalid{};
        }
        require(item.has(12) || item.has(19));
        auto text = item.take(item.bytes[0]).bytes;
        NSString *value = [[NSString alloc] initWithData:dataOf(text) encoding:NSUTF8StringEncoding];
        require(value.length && ![value containsString:@","] && ![value containsString:@"\\"]);
        [parts addObject:[NSString stringWithFormat:@"%@=%@", field, value]];
        item.end();
    }
    name.end();
    require(parts.count);
    return [parts componentsJoinedByString:@", "];
}

struct Signer {
    Bytes signature;
    File::Bytes signedBytes;
    SecKeyAlgorithm algorithm;
    NSData *certificate;
    NSArray *chain;
    NSString *issuer;
    NSString *subject;
};

Signer parseSignature(Bytes cms, const Hash &hash) {
    DER source{cms};
    auto envelope = source.take(0x30);
    source.end();
    envelope.expect(6, {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 2});
    auto wrapper = envelope.take(0xa0);
    envelope.end();
    auto content = wrapper.take(0x30);
    wrapper.end();
    content.expect(2, {1});
    auto algorithms = content.take(0x31);
    auto hashLength = algorithms.digestLength();
    algorithms.end();
    auto payload = content.take(0x30);
    payload.expect(6, {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 1});
    payload.end();
    auto certs = content.take(0xa0);
    auto signers = content.take(0x31);
    content.end();
    auto signer = signers.take(0x30);
    signers.end();
    signer.expect(2, {1});
    auto identifier = signer.take(0x30);
    Bytes issuer;
    identifier.take(0x30, &issuer);
    auto serial = identifier.take(2).bytes;
    identifier.end();
    require(signer.digestLength() == hashLength);
    Bytes encoded;
    auto attrs = signer.take(0xa0, &encoded);
    Signer result{};
    result.signedBytes.assign(encoded.begin(), encoded.end());
    result.signedBytes[0] = 0x31; // CMS signs the DER SET OF, not the implicit context tag.
    std::array<u8, 44> formatted{'F', 'S', 'V', 'e', 'r', 'i', 't', 'y', 1, 0, 32, 0};
    std::copy(hash.begin(), hash.end(), formatted.begin() + 12);
    // CMS chooses its own digest independently of the fs-verity tree.
    const bool sha384 = hashLength == CC_SHA384_DIGEST_LENGTH;
    std::array<u8, CC_SHA384_DIGEST_LENGTH> expected{};
    if (sha384)
        CC_SHA384(formatted.data(), (CC_LONG)formatted.size(), expected.data());
    else
        CC_SHA256(formatted.data(), (CC_LONG)formatted.size(), expected.data());
    bool checkedDigest = false, checkedType = false;
    while (attrs.has(0x30)) {
        auto attr = attrs.take(0x30);
        auto oid = attr.take(6).bytes;
        auto value = attr.take(0x31);
        attr.end();
        constexpr std::array<u8, 8> pkcs9 = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 9};
        if (oid.size() != 9 || !std::ranges::equal(oid.first(8), pkcs9))
            continue;
        if (oid[8] == 4) {
            require(!checkedDigest &&
                    std::ranges::equal(value.take(4).bytes, Bytes(expected).first(hashLength)));
            value.end();
            checkedDigest = true;
        } else if (oid[8] == 3) {
            require(!checkedType);
            value.expect(6, {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 1});
            value.end();
            checkedType = true;
        }
    }
    attrs.end();
    require(checkedDigest && checkedType);
    auto algorithm = signer.take(0x30);
    algorithm.expect(6, {0x2a, 0x86, 0x48, 0xce, 0x3d, 4, 3, static_cast<u8>(sha384 ? 3 : 2)});
    algorithm.end();
    result.algorithm = sha384 ? kSecKeyAlgorithmECDSASignatureMessageX962SHA384
                              : kSecKeyAlgorithmECDSASignatureMessageX962SHA256;
    result.signature = signer.take(4).bytes;
    if (signer.has(0xa1))
        signer.take(0xa1);
    signer.end();

    NSMutableArray *intermediates = [NSMutableArray array];
    while (certs.has(0x30)) {
        Bytes encodedCert, issuerCert;
        auto cert = certs.take(0x30, &encodedCert).take(0x30);
        if (cert.has(0xa0))
            cert.take(0xa0);
        auto serialCert = cert.take(2).bytes;
        cert.take(0x30);
        auto issuerName = cert.take(0x30, &issuerCert);
        if (!std::ranges::equal(serial, serialCert) || !std::ranges::equal(issuer, issuerCert)) {
            [intermediates addObject:dataOf(encodedCert)];
            continue;
        }
        require(!result.certificate);
        result.certificate = dataOf(encodedCert);
        result.issuer = distinguishedName(issuerName);
        cert.take(0x30);
        result.subject = distinguishedName(cert.take(0x30));
        cert.take(0x30);
        auto extensions = cert.take(0xa3).take(0x30);
        bool signing = false;
        while (extensions.has(0x30)) {
            auto ext = extensions.take(0x30);
            if (!std::ranges::equal(ext.take(6).bytes, std::array<u8, 3>{0x55, 0x1d, 0x25}))
                continue;
            if (ext.has(1))
                ext.take(1);
            auto uses = ext.take(4).take(0x30);
            while (uses.has(6))
                signing |=
                    std::ranges::equal(uses.take(6).bytes, std::array<u8, 8>{0x2b, 6, 1, 5, 5, 7, 3, 3});
        }
        require(signing);
    }
    certs.end();
    require(result.certificate != nil);
    result.chain = intermediates;
    return result;
}
} // namespace

struct CodeTrust {
    NSArray *anchors, *rules;
    NSMutableDictionary<NSData *, id> *verified;

    explicit CodeTrust(Volume &volume) {
        auto read = [&](const std::string &name) -> NSDictionary * {
            auto json = volume.lookup("/system/etc/security/" + name + ".json").read();
            id value = [NSJSONSerialization JSONObjectWithData:dataOf(json) options:0 error:nil];
            require([value isKindOfClass:NSDictionary.class]);
            return value;
        };
        auto roots = read("trusted_root_ca");
        NSMutableArray *list = [NSMutableArray array];
        for (NSString *pem in roots.allValues) {
            if (![pem isKindOfClass:NSString.class])
                continue;
            NSString *body = [[pem stringByReplacingOccurrencesOfString:@"-----BEGIN CERTIFICATE-----"
                                                             withString:@""]
                stringByReplacingOccurrencesOfString:@"-----END CERTIFICATE-----"
                                          withString:@""];
            NSData *der =
                [[NSData alloc] initWithBase64EncodedString:body
                                                    options:NSDataBase64DecodingIgnoreUnknownCharacters];
            if (!der)
                continue;
            auto ca = SecCertificateCreateWithData(nullptr, (__bridge CFDataRef)der);
            if (ca)
                [list addObject:CFBridgingRelease(ca)];
        }
        anchors = [list copy];
        rules = read("trusted_cert_path")[@"trust-cert-path"];
        require(anchors.count && [rules isKindOfClass:NSArray.class]);
        verified = [NSMutableDictionary dictionary];
    }

    bool allows(const Signer &signer, NSUInteger length) const {
        bool allowed = false;
        for (NSDictionary *rule in rules) {
            if (![rule isKindOfClass:NSDictionary.class] || ![rule[@"mode"] isEqual:@"Release"])
                continue;
            NSString *issuer = rule[@"issuer"], *subject = rule[@"subject"];
            if (![issuer isKindOfClass:NSString.class] || ![subject isKindOfClass:NSString.class])
                continue;
            if (![subject isEqual:@"ALL"] && ![subject isEqualToString:signer.subject])
                continue;
            if ([rule[@"type"] isEqual:@"Block"])
                return false;
            if (![issuer isEqualToString:signer.issuer])
                continue;
            if (![rule[@"max-certs-path"] isKindOfClass:NSNumber.class] ||
                length > [rule[@"max-certs-path"] unsignedIntegerValue])
                continue;
            if ([rule[@"type"] isEqual:@"Platform"] || [rule[@"type"] isEqual:@"Authed"])
                allowed = true;
        }
        return allowed;
    }

    id publicKey(const Signer &signer) {
        if (id existing = verified[signer.certificate])
            return existing;
        NSMutableArray *chain = [NSMutableArray array];
        for (NSData *der in [@[ signer.certificate ] arrayByAddingObjectsFromArray:signer.chain]) {
            auto cert = SecCertificateCreateWithData(nullptr, (__bridge CFDataRef)der);
            require(cert);
            [chain addObject:CFBridgingRelease(cert)];
        }
        id policy = CFBridgingRelease(SecPolicyCreateBasicX509());
        SecTrustRef trust = nullptr;
        require(SecTrustCreateWithCertificates((__bridge CFArrayRef)chain, (__bridge SecPolicyRef)policy,
                                               &trust) == 0);
        bool accepted = SecTrustSetAnchorCertificates(trust, (__bridge CFArrayRef)anchors) == 0 &&
                        SecTrustSetAnchorCertificatesOnly(trust, true) == 0 &&
                        SecTrustSetNetworkFetchAllowed(trust, false) == 0 &&
                        SecTrustEvaluateWithError(trust, nullptr);
        NSArray *path = accepted ? CFBridgingRelease(SecTrustCopyCertificateChain(trust)) : nil;
        CFRelease(trust);
        require(accepted && path.count >= 2 && allows(signer, path.count));
        id key = CFBridgingRelease(SecCertificateCopyKey((__bridge SecCertificateRef)chain.firstObject));
        require(key);
        if (verified.count < 1024)
            verified[signer.certificate] = key;
        return key;
    }

    bool verify(Bytes signature, const Hash &hash) {
        auto signer = parseSignature(signature, hash);
        id key = publicKey(signer);
        return SecKeyVerifySignature((__bridge SecKeyRef)key, signer.algorithm,
                                     (__bridge CFDataRef)dataOf(signer.signedBytes),
                                     (__bridge CFDataRef)dataOf(signer.signature), nullptr);
    }
};

s64 Process::verityCall(Descriptor &d, u32 command, u64 address) {
    if (command == 0x80086601) {
        u32 flags = d.bytes && !d.bytes->verityDigest.empty() ? 0x100000 : 0;
        put(address, &flags, 4);
        return 0;
    }
    if (command != enable && command != enableCode && command != measure)
        return -25;
    if (!d.bytes || !d.file.path.starts_with("/data/app/"))
        return -95;
    auto &inode = *d.bytes;
    if (command == measure) {
        if (inode.verityDigest.empty())
            return -61;
        if (get<u16>(address + 2) < inode.verityDigest.size())
            return -75;
        u16 header[] = {1, static_cast<u16>(inode.verityDigest.size())};
        put(address, header, sizeof header);
        put(address + 4, inode.verityDigest.data(), inode.verityDigest.size());
        return 0;
    }
    if (!inode.verityDigest.empty())
        return -17;
    if (d.flags & 3)
        return -26;
    auto req = get<Request>(address);
    if (req.version != 1 || req.algorithm != 1 || req.blockSize != block || req.saltSize > 32 ||
        req.signatureSize > 65536 || !req.signatureSize)
        return -22;
    if (command == enableCode && (req.dataSize != inode.length || req.flags || req.codeVersion != 1 ||
                                  req.pageInfoSize || req.treeOffset || req.rootHash))
        return -95;

    // The scheduler executes only one guest task at once. Reject active
    // shared writers, then seal this inode including existing descriptors.
    for (auto &[id, t] : kernel->tasks) {
        if (id != t->pid)
            continue;
        for (auto &[_, r] : t->vm->regions)
            if (r.shared && r.file == d.bytes && (r.protection & Write))
                return -26;
    }
    File::Bytes salt(req.saltSize), signature(req.signatureSize);
    if (!transfer(req.salt, salt.data(), salt.size(), false, Read) ||
        !transfer(req.signature, signature.data(), signature.size(), false, Read))
        return -14;
    auto hash = measurement({inode.bytes.data(), inode.length}, salt);
    @autoreleasepool {
        try {
            if (!kernel->codeTrust)
                kernel->codeTrust = std::make_shared<CodeTrust>(volume);
            if (!kernel->codeTrust->verify(signature, hash))
                return -129;
        } catch (const Invalid &) {
            return -129;
        }
    }
    inode.verityDigest.assign(hash.begin(), hash.end());
    inode.seals |= 15;
    ++kernel->verifiedFiles;
    return 0;
}
