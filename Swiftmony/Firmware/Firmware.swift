// SPDX-License-Identifier: AGPL-3.0-only
// HOTA layout and models from Droidmony, shared/src/jvmMain/kotlin/Firmware.kt.
import CryptoKit
import Foundation
import zlib

nonisolated struct Failure: LocalizedError {
    var errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

nonisolated struct Firmware: Identifiable, Sendable, Hashable {
    let name: String
    let models: [String]
    let version: String
    let size: Int64
    let route: String
    let symbol: String
    var id: String { models[0] }
    var url: URL {
        URL(string: "https://update.dbankcdn.com/download/data/pub_13/HWHOTA_hota_900_9/\(route)/full/update_full_base.zip")!
    }

    static let catalog = [
        Firmware(name: "Pura 70 Pro+", models: ["HBN-AL00", "HBN-AL10", "HBN-AL80"], version: "7.0.0.130 SP6",
                 size: 7_117_321_302, route: "58/v3/i9vidU6KR1WWqSBqAhrgtw", symbol: "iphone"),
        Firmware(name: "Pura 80 Ultra", models: ["LMU-AL10"], version: "7.0.0.111 SP22",
                 size: 13_576_847_979, route: "c7/v3/CLpHnGPFQzaHnfFwwd-n7g", symbol: "iphone"),
        Firmware(name: "Mate X7", models: ["DEL-AL10"], version: "7.0.0.130 SP6",
                 size: 15_612_782_605, route: "45/v3/np2msPOIRNaYir9iaWJM6A", symbol: "rectangle.split.2x1"),
        Firmware(name: "MatePad Air", models: ["WKI-W10", "WKI-W10G"], version: "7.0.0.130 SP12",
                 size: 9_829_385_556, route: "22/v3/rhUs9CwYR0GsTP1D4ryFIg", symbol: "ipad.landscape"),
        Firmware(name: "MateBook Pro", models: ["HAD-W24"], version: "7.0.0.105 SP10",
                 size: 11_960_779_168, route: "b3/v3/1T3Rl5lJSrmu4ysms3HOZw", symbol: "laptopcomputer")
    ]

    static func forModel(_ model: String) -> Firmware? { catalog.first { $0.models.contains(model) } }
}

private nonisolated extension Data {
    func number<T: FixedWidthInteger>(_ at: Int, _: T.Type) throws -> Int {
        guard at >= 0, at <= count - MemoryLayout<T>.size,
              let value = Int(exactly: withUnsafeBytes({ T(littleEndian: $0.loadUnaligned(fromByteOffset: at, as: T.self)) }))
        else { throw Failure("固件目录损坏或长度超出范围。") }
        return value
    }
    func u16(_ at: Int) throws -> Int { try number(at, UInt16.self) }
    func u32(_ at: Int) throws -> Int { try number(at, UInt32.self) }
    func u64(_ at: Int) throws -> Int { try number(at, UInt64.self) }
}

// Only read the central directory and the two entries used by Huawei full packages.
private nonisolated struct Archive {
    struct Member { let offset, compressed, size, method: Int }
    let file: FileHandle
    let length: Int

    init(_ url: URL) throws {
        file = try FileHandle(forReadingFrom: url)
        length = try Int(file.seekToEnd())
    }

    func read(_ at: Int, _ count: Int) throws -> Data {
        guard at >= 0, count <= length - at else { throw Failure("固件包不完整。") }
        try file.seek(toOffset: UInt64(at))
        guard let bytes = try file.read(upToCount: count), bytes.count == count else { throw Failure("固件包读取中断。") }
        return bytes
    }

    func index() throws -> [String: Member] {
        let tail = try read(max(0, length - 70_000), min(length, 70_000))
        guard let end = try stride(from: tail.count - 22, through: 0, by: -1).first(where: {
            try tail.u32($0) == 0x06054b50 && $0 + 22 + tail.u16($0 + 20) == tail.count
        }) else { throw Failure("请选择完整的 HarmonyOS 更新 ZIP。") }
        var count = try tail.u16(end + 10)
        var size = try tail.u32(end + 12)
        var offset = try tail.u32(end + 16)
        if count == 0xffff || size == 0xffffffff || offset == 0xffffffff {
            guard try tail.u32(end - 20) == 0x07064b50 else { throw Failure("缺少 ZIP64 定位记录。") }
            let record = try read(tail.u64(end - 12), 56)
            guard try record.u32(0) == 0x06064b50 else { throw Failure("ZIP64 目录损坏。") }
            count = try record.u64(32)
            size = try record.u64(40)
            offset = try record.u64(48)
        }
        guard size <= 1 << 20, count <= 1000 else { throw Failure("固件目录过大。") }
        let data = try read(offset, size)
        var members = [String: Member]()
        var p = 0
        for _ in 0..<count {
            guard try data.u32(p) == 0x02014b50 else { throw Failure("ZIP 目录损坏。") }
            let nameEnd = try p + 46 + data.u16(p + 28)
            let extraEnd = try nameEnd + data.u16(p + 30)
            let next = try extraEnd + data.u16(p + 32)
            guard next <= size else { throw Failure("ZIP 目录被截断。") }
            defer { p = next }
            let name = String(decoding: data[(p + 46)..<nameEnd], as: UTF8.self)
            guard ["update.bin", "package_info", "packageinfo.mbn"].contains(name) else { continue }
            var packed = try data.u32(p + 20), plain = try data.u32(p + 24), local = try data.u32(p + 42)
            var x = nameEnd
            while x + 4 <= extraEnd {
                let end = try x + 4 + data.u16(x + 2)
                guard end <= extraEnd else { throw Failure("ZIP 扩展字段损坏。") }
                if try data.u16(x) == 1 {
                    var q = x + 4
                    func value() throws -> Int {
                        guard q + 8 <= end else { throw Failure("ZIP64 条目损坏。") }
                        defer { q += 8 }
                        return try data.u64(q)
                    }
                    if plain == 0xffffffff { plain = try value() }
                    if packed == 0xffffffff { packed = try value() }
                    if local == 0xffffffff { local = try value() }
                }
                x = end
            }
            let header = try read(local, 30)
            let start = try local + 30 + header.u16(26) + header.u16(28)
            let method = try data.u16(p + 10)
            guard try header.u32(0) == 0x04034b50, packed <= offset - start,
                  method == 8 || method == 0, plain <= 64 << 30 else { throw Failure("不支持此 ZIP 条目。") }
            members[name] = Member(offset: start, compressed: packed, size: plain, method: method)
        }
        return members
    }

    func stream(_ member: Member, consume: (Data, Int) throws -> Void) throws {
        var z = z_stream()
        guard inflateInit2_(&z, -MAX_WBITS, ZLIB_VERSION, Int32(MemoryLayout<z_stream>.size)) == Z_OK
        else { throw Failure("无法初始化解压器。") }
        defer { inflateEnd(&z) }
        var used = 0, produced = 0
        var output = Data(count: 1 << 20)
        var status = Z_OK
        while used < member.compressed {
            try Task.checkCancellation()
            let chunk = try read(member.offset + used, min(512 << 10, member.compressed - used))
            used += chunk.count
            if member.method == 0 {
                try consume(chunk, used)
                produced += chunk.count
                continue
            }
            try chunk.withUnsafeBytes { input in
                z.next_in = UnsafeMutablePointer(mutating: input.bindMemory(to: UInt8.self).baseAddress)
                z.avail_in = uInt(input.count)
                repeat {
                    let count = output.withUnsafeMutableBytes { buffer in
                        z.next_out = buffer.bindMemory(to: UInt8.self).baseAddress
                        z.avail_out = uInt(buffer.count)
                        status = inflate(&z, Z_NO_FLUSH)
                        return buffer.count - Int(z.avail_out)
                    }
                    if status == Z_BUF_ERROR && z.avail_in == 0 { break }
                    guard status == Z_OK || status == Z_STREAM_END, count <= member.size - produced
                    else { throw Failure("固件压缩数据损坏。") }
                    produced += count
                    if count > 0 { try consume(output.prefix(count), used) }
                    if status == Z_STREAM_END { break }
                } while z.avail_in > 0 || z.avail_out == 0
            }
            if status == Z_STREAM_END { break }
        }
        guard produced == member.size, member.method == 0 || status == Z_STREAM_END else { throw Failure("固件数据不完整。") }
    }
}

nonisolated struct Partition: Codable, Identifiable, Sendable {
    let name: String
    let size: Int
    let digest: Data
    var id: String { name }

    static func table(_ header: Data, total: Int) throws -> [(Partition, Int)] {
        var p = 0
        while p + 4 <= header.count {
            let type = try header.u16(p), length = try header.u16(p + 2)
            p += 4
            if type != 5 { p += length; continue }
            guard length % 87 == 0, length <= header.count - p else { break }
            var items: [(Partition, Int)] = []
            var remaining = total
            var required: Set = ["system", "vendor", "sys_prod", "chip_prod"]
            for i in stride(from: p + length - 87, through: p, by: -87) {
                let name = String(decoding: header[i..<(i + 32)].prefix(while: { $0 != 0 }).drop(while: { $0 == 47 }), as: UTF8.self)
                let bytes = try header.u64(i + 47)
                guard bytes <= remaining else { throw Failure("固件分区长度异常。") }
                remaining -= bytes
                guard required.remove(name) != nil || name == "cust" else { continue }
                items.append((Partition(name: name, size: bytes, digest: header.subdata(in: (i + 55)..<(i + 87))), remaining))
            }
            guard remaining >= p + length, required.isEmpty else { break }
            return items.reversed()
        }
        throw Failure("缺少完整系统分区，请使用全量更新包。")
    }
}

nonisolated struct Package {
    private let archive: Archive
    private let update: Archive.Member
    let models: [String]
    let version: String
    var device: Firmware? { models.compactMap(Firmware.forModel).first }
    var expandedSize: Int { update.size }

    init(url: URL) throws {
        let zip = try Archive(url)
        let entries = try zip.index()
        guard let info = entries["package_info"] ?? entries["packageinfo.mbn"], info.size < 65536,
              let bin = entries["update.bin"] else { throw Failure("缺少 package_info 或 update.bin。") }
        var data = Data()
        try zip.stream(info) { bytes, _ in data.append(bytes) }
        let lines = String(decoding: data, as: UTF8.self).split(whereSeparator: \.isNewline)
        func field(_ name: String) -> String {
            String(lines.first { $0.hasPrefix(name + "=") }?.dropFirst(name.count + 1) ?? "")
        }
        models = field("deviceModel").split(separator: ";").map(String.init)
        guard !models.isEmpty else { throw Failure("固件没有标明适用机型。") }
        let code = field("versionCode")
        var version = code
        if code.count == 8, code.allSatisfy(\.isNumber) {
            let parts = [code.dropFirst().prefix(2), code.dropFirst(3).prefix(1), code.dropFirst(4).prefix(1), code.suffix(3)]
            version = parts.compactMap { Int($0).map(String.init) }.joined(separator: ".")
        }
        if let known = models.compactMap(Firmware.forModel).first, known.version.hasPrefix(version + " ") {
            version = known.version
        }
        self.version = version
        archive = zip
        update = bin
    }

    func extract(to directory: URL, progress: (String, Double) -> Void) throws -> [Partition] {
        var header = Data(), index = 0, position = 0
        var plan = [(Partition, Int)]()
        var file: FileHandle?
        defer { try? file?.close() }
        var hash = SHA256()
        var lastReport = -1
        try archive.stream(update) { bytes, used in
            var chunk = bytes
            if plan.isEmpty {
                header.append(bytes)
                guard header.count >= min(131072, update.size) else { return }
                plan = try Partition.table(header, total: update.size)
                chunk = header
                header = Data()
            }
            let end = position + chunk.count
            while index < plan.count {
                let (part, start) = plan[index]
                if start >= end { break }
                if file == nil {
                    let url = directory.appending(path: part.name + ".img")
                    try Data().write(to: url, options: .withoutOverwriting)
                    file = try FileHandle(forWritingTo: url)
                    hash = SHA256()
                }
                let slice = chunk[max(0, start - position)..<min(chunk.count, start + part.size - position)]
                hash.update(data: slice)
                try file?.write(contentsOf: slice)
                if end < start + part.size { break }
                try file?.close()
                file = nil
                guard Data(hash.finalize()) == part.digest else { throw Failure("\(part.name) 分区 SHA-256 校验失败。") }
                index += 1
            }
            position = end
            if used >> 23 != lastReport {
                lastReport = used >> 23
                progress(index < plan.count ? plan[index].0.name : "校验完成", Double(used) / Double(update.compressed))
            }
        }
        guard !plan.isEmpty, index == plan.count else { throw Failure("分区数据不完整。") }
        return plan.map(\.0)
    }
}
