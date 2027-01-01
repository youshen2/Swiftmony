import Foundation
import CoreGraphics

// C++ owns the framebuffer lock and the input queue. The boot task retains this
// object until the last guest thread has stopped, even if the view is dismissed.
nonisolated final class BootDevice: @unchecked Sendable {
    private let device = sm_device_create()!
    private let condition = NSCondition()
    private var paused = false

    init(networkEnabled: Bool) {
        sm_device_network(device, networkEnabled)
    }

    deinit { sm_device_destroy(device) }

    func touch(_ point: CGPoint, down: Bool) {
        sm_device_touch(device, Float(point.x), Float(point.y), down)
    }

    func key(_ code: UInt16) {
        sm_device_key(device, code, true)
        sm_device_key(device, code, false)
    }

    func pause(_ value: Bool) {
        condition.lock()
        paused = value
        if !value { condition.broadcast() }
        condition.unlock()
    }

    private func shouldContinue() -> Bool {
        condition.lock()
        defer { condition.unlock() }
        while paused && !Task.isCancelled {
            _ = condition.wait(until: Date(timeIntervalSinceNow: 0.2))
        }
        return !Task.isCancelled
    }

    func read(after previous: UInt64) -> (SMState, CGImage?) {
        var frame: CGImage?
        let status = sm_device_read(device, previous) { pixels, width, height in
            guard let pixels else { return }
            let bytes = Data(bytes: pixels, count: Int(width * height * 4))
            guard let provider = CGDataProvider(data: bytes as CFData) else { return }
            frame = CGImage(width: Int(width), height: Int(height), bitsPerComponent: 8, bitsPerPixel: 32,
                            bytesPerRow: Int(width) * 4, space: CGColorSpaceCreateDeviceRGB(),
                            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                            provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        }
        return (status, frame)
    }

    @concurrent func boot(_ item: Container) async -> String {
        do {
            let session = try SystemData.open(item)
            defer { try? session.close() }
            var key = try SystemData.key(for: item)
            defer { key.resetBytes(in: key.startIndex..<key.endIndex) }
            let journal = try BootJournal(item.bootLog)
            let error = key.withUnsafeBytes { bytes in
                sm_boot(device, item.folder.path, item.model, item.serial,
                        bytes.bindMemory(to: UInt8.self).baseAddress, { _ in
                    self.shouldContinue()
                }, { text in
                    if let text { journal.append(String(cString: text)) }
                })
            }
            let result = error.map { String(cString: $0) } ?? (Task.isCancelled ? "已停止" : "系统已退出")
            if let error { free(error) }
            journal.append("\n" + result + "\n")
            try journal.flush()
            return result
        } catch {
            return error.localizedDescription
        }
    }
}

// Keep the live log available for sharing without retaining the boot stream in SwiftUI.
private nonisolated final class BootJournal {
    private let file: FileHandle
    private var data = Data()
    private let clock = ContinuousClock()
    private var lastWrite: ContinuousClock.Instant
    private var size = 0
    private var error: Error?

    init(_ url: URL) throws {
        try Data().write(to: url, options: .atomic)
        file = try FileHandle(forWritingTo: url)
        lastWrite = clock.now
    }

    deinit { try? file.close() }

    func append(_ text: String) {
        guard error == nil else { return }
        data.append(contentsOf: text.utf8)
        if data.count > 32_768 || lastWrite.duration(to: clock.now) > .milliseconds(400) {
            do { try flush() } catch { self.error = error }
        }
    }

    func flush() throws {
        if let error { throw error }
        if size > 8 * 1024 * 1024 {
            try file.truncate(atOffset: 0)
            try file.seek(toOffset: 0)
            size = 0
        }
        try file.write(contentsOf: data)
        size += data.count
        data.removeAll(keepingCapacity: true)
        lastWrite = clock.now
    }
}
