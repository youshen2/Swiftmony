#include "SystemData.hpp"
#include "../Kernel/Process.hpp"
#include "../Devices/Display.hpp"
#include <AppleArchive/AppleArchive.h>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

namespace {
// Only the kernel can supply this path. Guest filenames are archive fields,
// never paths below the app's storage directory.
constexpr u64 version = 0x534D440000000001ull;
constexpr AEAProfile profile = AEA_PROFILE__HKDF_SHA256_AESCTR_HMAC__SYMMETRIC__NONE;

struct Archive {
    AAByteStream file = nullptr, stream = nullptr;
    AEAContext context = nullptr;
    bool loading;

    explicit Archive(bool loading) : loading(loading) {}
    ~Archive() {
        if (stream)
            AAByteStreamClose(stream);
        if (file)
            AAByteStreamClose(file);
        if (context)
            AEAContextDestroy(context);
    }
    void require(bool ok) const {
        if (!ok)
            throw std::runtime_error(loading ? "无法读取或验证容器的系统数据。"
                                             : "系统数据保存失败，请检查可用空间。");
    }
    void start(int fd, const uint8_t *key) {
        file = AAFileStreamOpenWithFD(fd, 1);
        if (!file)
            close(fd);
        require(file);
        context = loading ? AEAContextCreateWithEncryptedStream(file) : AEAContextCreateWithProfile(profile);
        require(context && AEAContextGetProfile(context) == profile);
        require(!AEAContextSetSymmetricKey(context, key, 32));
        if (!loading)
            require(!AEAContextSetCompressionAlgorithm(context, AA_COMPRESSION_ALGORITHM_LZ4));
        stream = loading ? AEADecryptionInputStreamOpen(file, context, 0, 2)
                         : AEAEncryptionOutputStreamOpen(file, context, 0, 2);
        require(stream);
    }
    void bytes(void *data, size_t n) {
        auto p = static_cast<u8 *>(data);
        while (n) {
            auto size = std::min<size_t>(n, 1 << 20);
            auto copied = loading ? AAByteStreamRead(stream, p, size) : AAByteStreamWrite(stream, p, size);
            require(copied > 0);
            p += copied;
            n -= copied;
        }
    }
    template <class T> void value(T &item) {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&item, sizeof item);
    }
    template <class T> void blob(T &item) {
        u32 size = u32(item.size());
        value(size);
        require(size <= (4u << 20));
        if (loading)
            item.resize(size);
        bytes(item.data(), size);
    }
    void contents(Process &root) {
        auto &scratch = *root.scratch;
        auto &kernel = *root.kernel;
        auto marker = version;
        value(marker);
        require(marker == version);
        value(kernel.mainKey);
        value(kernel.authKey);
        auto saved = [](const auto &node) {
            auto &[name, entry] = node;
            return (name == "/data" || name.starts_with("/data/")) && !S_ISSOCK(entry->mode);
        };
        u32 count = loading ? 0 : u32(std::count_if(scratch.nodes.begin(), scratch.nodes.end(), saved));
        value(count);
        require(count <= 262144);
        auto it = scratch.nodes.begin();
        std::map<u64, std::string> links;
        for (u32 i = 0; i < count; ++i) {
            std::string path;
            if (!loading) {
                while (!saved(*it))
                    ++it;
                path = (it++)->first;
            }
            blob(path);
            require(path == "/data" || path.starts_with("/data/"));
            auto &node = scratch.nodes[path];
            // A reserved mode refers to an earlier regular file. Archives
            // with only single-name inodes keep the original wire layout.
            if (!loading && node->links > 1) {
                auto [first, added] = links.emplace(node->id, path);
                if (!added) {
                    u32 reference = UINT32_MAX;
                    value(reference);
                    blob(first->second);
                    continue;
                }
            }
            if (loading)
                node = scratch.makeNode(0);
            auto &e = *node;
            value(e.mode);
            if (loading && e.mode == UINT32_MAX) {
                std::string first;
                blob(first);
                auto original = scratch.inode(first);
                require(first.starts_with("/data/") && first < path && original && S_ISREG(original->mode));
                node = original;
                ++node->links;
                continue;
            }
            value(e.uid);
            value(e.gid);
            value(e.accessed);
            value(e.modified);
            value(e.changed);
            value(e.project);
            u8 flags = (e.inheritProject ? 1 : 0) | (e.data ? 2 : 0);
            value(flags);
            e.inheritProject = flags & 1;
            if (flags & 2) {
                u64 size = loading ? 0 : e.data->length;
                value(size);
                if (loading) {
                    e.data = std::make_shared<Storage>(scratch.dataFree, true);
                    require(size <= *scratch.dataFree && e.data->resize(size));
                }
                value(e.data->seals);
                value(e.data->access);
                blob(e.data->verityDigest);
                bytes(e.data->bytes.data(), size);
                if (loading && !e.data->verityDigest.empty())
                    ++kernel.verifiedFiles;
            }
            u32 n = u32(e.attributes.size());
            value(n);
            if (loading) {
                for (u32 j = 0; j < n; ++j) {
                    std::string name;
                    blob(name);
                    blob(e.attributes[name]);
                }
            } else if (n) {
                for (auto &[name, data] : e.attributes) {
                    auto label = name;
                    blob(label);
                    blob(data);
                }
            }
        }
        u8 trailing;
        if (loading)
            require(AAByteStreamRead(stream, &trailing, 1) == 0);
        require(!AAByteStreamClose(std::exchange(stream, nullptr)));
        require(!AAByteStreamClose(std::exchange(file, nullptr)));
    }
};

struct DataOperation {
    SMDevice &device;
    DataOperation(Process &root, bool loading) : device(*root.kernel->device) {
        std::lock_guard guard(device.lock);
        device.state.restoring = loading;
        device.state.saving = !loading;
    }
    ~DataOperation() {
        std::lock_guard guard(device.lock);
        device.state.restoring = device.state.saving = false;
    }
};
} // namespace

void SystemData::restore(Process &root) {
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return;
        throw std::runtime_error("无法打开容器的系统数据。");
    }
    DataOperation progress(root, true);
    Archive archive(true);
    archive.start(fd, key);
    archive.contents(root);
    installed = true;
    root.log("[存储] 已加载容器的 /data。\n");
}

void SystemData::save(Process &root) {
    DataOperation progress(root, false);
    std::string partial = path + ".part";
    int fd = open(partial.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::runtime_error("无法创建系统数据文件。");
    try {
        Archive archive(false);
        archive.start(fd, key);
        archive.contents(root);
        if (rename(partial.c_str(), path.c_str()))
            throw std::runtime_error("无法更新容器的系统数据。");
    } catch (...) {
        unlink(partial.c_str());
        throw;
    }
    installed = true;
    root.log("[存储] 已保存容器的 /data。\n");
}
