import Foundation
import Observation

nonisolated struct Container: Codable, Identifiable, Sendable {
    let id: UUID
    var name: String
    var model: String
    var serial: String
    let version: String
    let created: Date
    let partitions: [Partition]

    static var library: URL { URL.applicationSupportDirectory.appending(path: "Containers") }
    var folder: URL { Self.library.appending(path: id.uuidString) }
    var symbol: String { Firmware.forModel(model)?.symbol ?? "cpu" }
    var size: Int64 { Int64(partitions.reduce(0) { $0 + $1.size }) }
    var log: URL { folder.appending(path: "console.txt") }
    var bootLog: URL { folder.appending(path: "boot.log") }

    static func serialNumber() -> String {
        let alphabet = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"
        return "DRMY" + String((0..<12).map { _ in alphabet.randomElement()! })
    }

    func save(in target: URL? = nil) throws {
        try JSONEncoder().encode(self).write(to: (target ?? folder).appending(path: "container.json"), options: .atomic)
    }
}

nonisolated enum Source: Identifiable, Sendable {
    case local(URL)
    case online(Firmware)

    var id: String {
        switch self {
        case .local(let url): url.lastPathComponent
        case .online(let device): device.id
        }
    }

    var name: String {
        if case .online(let device) = self { return device.name }
        return id
    }
}

nonisolated struct Activity: Sendable {
    let label: String
    let fraction: Double
}

private nonisolated final class FirmwareServer: NSObject, URLSessionTaskDelegate {
    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        completionHandler(nil)
    }

    // Commit only contiguous byte ranges, so a cancelled transfer can resume at EOF.
    static func download(_ firmware: Firmware, progress: @Sendable (Activity) -> Void) async throws -> URL {
        let url = Installer.cache(for: firmware)
        let tag = url.appendingPathExtension("etag")
        let session = URLSession(configuration: .ephemeral, delegate: FirmwareServer(), delegateQueue: nil)
        defer { session.invalidateAndCancel() }
        if !FileManager.default.fileExists(atPath: url.path) { try Data().write(to: url) }
        let file = try FileHandle(forUpdating: url)
        defer { try? file.close() }
        var offset = Int64(try file.seekToEnd())
        var etag = try? String(contentsOf: tag, encoding: .utf8)
        if etag == nil || offset > firmware.size {
            try file.truncate(atOffset: 0)
            offset = 0
        }
        while offset < firmware.size {
            try Task.checkCancellation()
            let end = min(firmware.size, offset + (8 << 20))
            var request = URLRequest(url: firmware.url)
            request.setValue("bytes=\(offset)-\(end - 1)", forHTTPHeaderField: "Range")
            request.setValue("identity", forHTTPHeaderField: "Accept-Encoding")
            if let etag { request.setValue(etag, forHTTPHeaderField: "If-Match") }
            let (part, response) = try await session.download(for: request)
            defer { try? FileManager.default.removeItem(at: part) }
            guard let http = response as? HTTPURLResponse, http.statusCode == 206,
                  http.value(forHTTPHeaderField: "Content-Range") == "bytes \(offset)-\(end - 1)/\(firmware.size)",
                  let received = http.value(forHTTPHeaderField: "ETag"), etag == nil || received == etag
            else { throw Failure("服务器未返回预期的固件分段，请清除缓存后重试或从文件导入。") }
            if etag == nil {
                etag = received
                try received.write(to: tag, atomically: true, encoding: .utf8)
            }
            let chunk = try Data(contentsOf: part, options: .mappedIfSafe)
            guard chunk.count == end - offset else { throw Failure("下载中断，请重试以继续下载。") }
            try file.write(contentsOf: chunk)
            offset = end
            progress(Activity(label: "下载 \(firmware.name)", fraction: Double(offset) / Double(firmware.size)))
        }
        return url
    }
}

nonisolated enum Installer {
    static func cache(for firmware: Firmware) -> URL {
        URL.cachesDirectory.appending(path: String(firmware.route.split(separator: "/").last!) + ".zip")
    }

    static func clear(_ url: URL) throws {
        let fm = FileManager.default
        for file in [url, url.appendingPathExtension("etag")] where fm.fileExists(atPath: file.path) {
            try fm.removeItem(at: file)
        }
    }

    @concurrent static func create(_ source: Source, name: String, progress: @Sendable (Activity) -> Void) async throws -> Container {
        let url: URL
        switch source {
        case .local(let local): url = local
        case .online(let firmware): url = try await FirmwareServer.download(firmware, progress: progress)
        }
        let access = url.startAccessingSecurityScopedResource()
        defer { if access { url.stopAccessingSecurityScopedResource() } }
        let zip = try Package(url: url)
        if case .online(let firmware) = source, zip.device != firmware {
            throw Failure("下载的固件机型与所选机型不同。")
        }
        let id = UUID()
        var folder = Container.library.appending(path: ".\(id.uuidString)")
        let fm = FileManager.default
        try fm.createDirectory(at: folder, withIntermediateDirectories: true)
        var committed = false
        defer { if !committed { try? fm.removeItem(at: folder) } }
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try folder.setResourceValues(values)
        if let free = try folder.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]).volumeAvailableCapacityForImportantUsage,
           free < zip.expandedSize {
            throw Failure("可用空间不足，解包预计需要 \(Int64(zip.expandedSize).bytes)。")
        }
        let parts = try zip.extract(to: folder) { part, fraction in
            progress(Activity(label: "解包与校验 · \(part)", fraction: fraction))
        }
        try Task.checkCancellation()
        let entries = try Guest.files(folder: folder, path: "/system/bin")
        guard entries.contains(where: { $0.name == "init" }) else { throw Failure("系统分区缺少 /system/bin/init。") }
        let container = Container(id: id, name: name.isEmpty ? zip.device?.name ?? zip.models[0] : name,
                                  model: zip.models[0], serial: Container.serialNumber(), version: zip.version,
                                  created: .now, partitions: parts)
        try container.save(in: folder)
        try fm.moveItem(at: folder, to: container.folder)
        committed = true
        if case .online = source { try? clear(url) }
        return container
    }
}

nonisolated extension Int64 {
    var bytes: String { ByteCountFormatter.string(fromByteCount: self, countStyle: .file) }
}

@MainActor @Observable
final class Library {
    var containers: [Container] = []
    var activity: Activity?
    var failure: String?
    private var work: Task<Void, Never>?

    init() {
        do {
            let fm = FileManager.default
            try fm.createDirectory(at: Container.library, withIntermediateDirectories: true)
            for folder in try fm.contentsOfDirectory(at: Container.library, includingPropertiesForKeys: nil) {
                let key = folder.lastPathComponent
                if key.hasPrefix("."), UUID(uuidString: String(key.dropFirst())) != nil {
                    try? fm.removeItem(at: folder)
                    continue
                }
                guard let id = UUID(uuidString: key) else { continue }
                do {
                    let data = try Data(contentsOf: folder.appending(path: "container.json"))
                    let item = try JSONDecoder().decode(Container.self, from: data)
                    if item.id == id { containers.append(item) }
                } catch { failure = "读取容器 \(key) 失败。\n\(error.localizedDescription)" }
            }
            containers.sort { $0.created > $1.created }
        } catch { failure = error.localizedDescription }
    }

    func add(_ source: Source, name: String) {
        guard work == nil else { return }
        activity = Activity(label: "准备固件", fraction: 0)
        work = Task {
            defer { work = nil; activity = nil }
            do {
                let item = try await Installer.create(source, name: name) { update in
                    Task { @MainActor in
                        if self.work != nil { self.activity = update }
                    }
                }
                containers.insert(item, at: 0)
            } catch { if !Task.isCancelled { failure = error.localizedDescription } }
        }
    }

    func cancel() { work?.cancel() }

    func update(_ item: Container) throws {
        try item.save()
        if let index = containers.firstIndex(where: { $0.id == item.id }) { containers[index] = item }
    }

    func remove(_ item: Container) throws {
        let session = try SystemData.open(item)
        defer { try? session.close() }
        try FileManager.default.removeItem(at: item.folder)
        containers.removeAll { $0.id == item.id }
        try SystemData.removeKey(for: item)
    }
}
