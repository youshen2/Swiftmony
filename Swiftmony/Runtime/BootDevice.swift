import Foundation
import CoreGraphics
import Combine
import class UIKit.UIDevice
import AVFAudio

// C++ owns the framebuffer lock and the input queue. The boot task retains this
// object until the last guest thread has stopped, even if the view is dismissed.
nonisolated final class BootDevice: @unchecked Sendable {
    private let device = sm_device_create()!
    private let condition = NSCondition()
    private var paused = false

    init(networkEnabled: Bool, soundEnabled: Bool) {
        sm_device_network(device, networkEnabled)
        if soundEnabled {
            try? AVAudioSession.sharedInstance().setCategory(.ambient)
            sm_device_audio(device, true)
        }
    }

    deinit { sm_device_destroy(device) }

    func touch(_ point: CGPoint, down: Bool, slot: UInt8 = 0) {
        sm_device_contact(device, slot, Float(point.x), Float(point.y), down)
    }

    func mouse(_ connected: Bool) { sm_device_mouse(device, connected) }

    func mouseButton(_ index: Int, down: Bool) {
        sm_device_key(device, UInt16(0x110 + index), down)
    }

    func mouseMotion(_ dx: CGFloat, _ dy: CGFloat) {
        sm_device_motion(device, Int32(dx.rounded()), Int32(dy.rounded()))
    }

    func scroll(_ delta: CGPoint) {
        // UIKit reports points. A conventional wheel step is about 10 points.
        sm_device_scroll(device, Int32((-delta.x * 12).rounded()), Int32((delta.y * 12).rounded()))
    }

    enum KeyboardSource { case screen, accessory }
    @MainActor private var keyboards: Set<KeyboardSource> = []
    @MainActor private var heldKeys: Set<UInt16> = []

    @MainActor func keyboard(_ connected: Bool, source: KeyboardSource = .screen) {
        let wasEmpty = keyboards.isEmpty
        if connected {
            keyboards.insert(source)
        } else {
            if source == .accessory { releaseKeys() }
            keyboards.remove(source)
        }
        if wasEmpty != keyboards.isEmpty { sm_device_keyboard(device, !keyboards.isEmpty) }
    }

    @MainActor func physicalKey(_ usage: Int, down: Bool) -> Bool {
        let code = sm_keyboard_code(UInt16(clamping: usage))
        guard code != 0 else { return false }
        if down {
            guard heldKeys.insert(code).inserted else { return true }
        } else if heldKeys.remove(code) == nil {
            return false
        }
        sm_device_key(device, code, down)
        return true
    }

    @MainActor func releaseKeys() {
        for code in heldKeys { sm_device_key(device, code, false) }
        heldKeys.removeAll()
    }

    @MainActor func type(_ text: String) {
        for byte in text.utf8 {
            var shift = false
            let code = sm_keyboard_character(byte, &shift)
            if code != 0 { key(code, modifiers: shift ? [42] : []) }
        }
    }

    @MainActor func key(_ code: UInt16, modifiers: [UInt16] = []) {
        guard !heldKeys.contains(code) else { return }
        let temporary = modifiers.filter { !heldKeys.contains($0) }
        for modifier in temporary { sm_device_key(device, modifier, true) }
        sm_device_key(device, code, true)
        sm_device_key(device, code, false)
        for modifier in temporary.reversed() { sm_device_key(device, modifier, false) }
    }

    // UIDevice monitoring is shared by every window in this process.
    @MainActor private static var batteryObservers = 0
    @MainActor private static var monitoringWasEnabled = false

    @MainActor func observeBattery() async {
        let phone = UIDevice.current
        if Self.batteryObservers == 0 {
            Self.monitoringWasEnabled = phone.isBatteryMonitoringEnabled
            phone.isBatteryMonitoringEnabled = true
        }
        Self.batteryObservers += 1
        defer {
            Self.batteryObservers -= 1
            if Self.batteryObservers == 0 {
                phone.isBatteryMonitoringEnabled = Self.monitoringWasEnabled
            }
        }
        let center = NotificationCenter.default
        let changes = center.publisher(for: UIDevice.batteryLevelDidChangeNotification)
            .merge(with: center.publisher(for: UIDevice.batteryStateDidChangeNotification))
            .map { _ in () }.prepend(())
        for await _ in changes.values {
            let level = phone.batteryLevel
            let state = phone.batteryState
            guard level >= 0, state != .unknown else { continue }
            sm_device_battery(device, UInt8((level * 100).rounded()), state == .charging, state != .unplugged)
        }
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
