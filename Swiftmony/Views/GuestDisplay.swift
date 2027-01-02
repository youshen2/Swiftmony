import GameController
import SwiftUI

// Shared on the main actor. Only the display layer changes for a new frame.
final class GuestFrame {
    var image: CGImage
    var number: UInt64

    init(_ image: CGImage, number: UInt64) {
        self.image = image
        self.number = number
    }
}

struct GuestDisplay: View {
    let screen: GuestFrame
    let device: BootDevice
    @Binding var showKeyboard: Bool
    let active: Bool
    @State private var accessory = GCKeyboard.coalesced != nil

    private var focus: TouchSurface.Focus {
        guard active else { return .none }
        if showKeyboard { return .software }
        return accessory ? .hardware : .none
    }

    var body: some View {
        GeometryReader { proxy in
            let frame = screen.image
            let scale = min(proxy.size.width / CGFloat(frame.width), proxy.size.height / CGFloat(frame.height))
            let size = CGSize(width: CGFloat(frame.width) * scale, height: CGFloat(frame.height) * scale)
            TouchSurface(screen: screen, device: device, focus: focus, active: active)
                .frame(width: size.width, height: size.height)
                .accessibilityLabel("鸿蒙系统画面")
                .position(x: proxy.size.width / 2, y: proxy.size.height / 2)
        }
        .onChange(of: showKeyboard, initial: true) { _, visible in
            device.keyboard(visible)
        }
        .onChange(of: accessory, initial: true) { _, connected in
            device.keyboard(connected, source: .accessory)
        }
        .onReceive(NotificationCenter.default.publisher(for: UIResponder.keyboardWillHideNotification)) { _ in
            if active { showKeyboard = false }
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCKeyboardDidConnect)) { _ in
            accessory = true
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCKeyboardDidDisconnect)) { _ in
            accessory = false
        }
        .onDisappear {
            device.keyboard(false)
            device.keyboard(false, source: .accessory)
        }
    }
}

// DragGesture folds all fingers into a single drag. UIKit keeps a stable
// UITouch for each contact and reports cancellations during system gestures.
private struct TouchSurface: UIViewRepresentable {
    let screen: GuestFrame
    let device: BootDevice
    enum Focus { case none, hardware, software }
    let focus: Focus
    let active: Bool

    func makeUIView(context: Context) -> Surface {
        let view = Surface()
        view.isMultipleTouchEnabled = true
        view.device = device
        view.isOpaque = true
        view.addSubview(view.keyboard)
        view.observePointer()
        return view
    }

    func updateUIView(_ view: Surface, context: Context) {
        if view.device !== device {
            view.releaseInput()
            view.device = device
        }
        if view.screen !== screen {
            view.screen = screen
            view.present()
        }
        view.active = active
        view.focus = focus
    }

    static func dismantleUIView(_ view: Surface, coordinator: ()) {
        view.active = false
        view.focus = .none
        view.releaseInput()
    }

    // Only the text responder requests an iOS keyboard. An attached keyboard
    // can keep sending hardware presses after the user hides the software one.
    final class TextResponder: UIView, UIKeyInput {
        override var canBecomeFirstResponder: Bool { true }
        private var device: BootDevice? { (superview as? Surface)?.device }

        // HarmonyOS owns the text and selection. Keep backspace available even
        // when the current field was populated before the keyboard opened.
        var hasText: Bool { true }
        var keyboardType: UIKeyboardType = .asciiCapable
        var autocapitalizationType: UITextAutocapitalizationType = .none
        var autocorrectionType: UITextAutocorrectionType = .no
        var smartQuotesType: UITextSmartQuotesType = .no
        var smartDashesType: UITextSmartDashesType = .no
        var smartInsertDeleteType: UITextSmartInsertDeleteType = .no

        func insertText(_ text: String) { device?.type(text) }
        func deleteBackward() { device?.type("\u{8}") }
    }

    final class Surface: UIView {
        weak var device: BootDevice?
        var screen: GuestFrame?
        private var link: CADisplayLink?
        var active = false {
            didSet { if active != oldValue { updateLink() } }
        }

        private func updateLink() {
            guard active && window != nil else {
                link?.invalidate()
                link = nil
                return
            }
            guard link == nil else { return }
            let link = CADisplayLink(target: self, selector: #selector(present))
            link.preferredFrameRateRange = CAFrameRateRange(minimum: 30, maximum: 60, preferred: 60)
            link.add(to: .main, forMode: .common)
            self.link = link
        }

        @objc func present() {
            guard let screen, let device else { return }
            let (state, image) = device.read(after: screen.number)
            if let image {
                screen.image = image
                screen.number = state.frames
            }
            if layer.contents as AnyObject? !== screen.image {
                layer.contents = screen.image
            }
        }

        let keyboard = TextResponder()
        private var slots: [UITouch: UInt8] = [:]
        private var mouseConnected = false
        private var pointer: CGPoint?
        private var buttons = 0

        var focus = Focus.none {
            didSet {
                if focus != oldValue { updateFocus() }
            }
        }

        override var canBecomeFirstResponder: Bool { focus == .hardware }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            updateLink()
            updateFocus()
        }

        private func updateFocus() {
            device?.releaseKeys()
            guard window != nil else { return }
            switch focus {
            case .software: keyboard.becomeFirstResponder()
            case .hardware: becomeFirstResponder()
            case .none:
                keyboard.resignFirstResponder()
                resignFirstResponder()
            }
        }

        // Leave system shortcuts and presses without a keyboard usage to UIKit.
        private func forward(_ presses: Set<UIPress>, down: Bool) -> Set<UIPress> {
            guard focus != .none, let device else { return presses }
            return presses.filter { press in
                guard let key = press.key else { return true }
                return !device.physicalKey(key.keyCode.rawValue, down: down)
            }
        }

        override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
            let remaining = forward(presses, down: true)
            if !remaining.isEmpty { super.pressesBegan(remaining, with: event) }
        }

        override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
            let remaining = forward(presses, down: false)
            if !remaining.isEmpty { super.pressesEnded(remaining, with: event) }
        }

        override func pressesCancelled(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
            let remaining = forward(presses, down: false)
            if !remaining.isEmpty { super.pressesCancelled(remaining, with: event) }
        }

        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            for touch in touches where touch.type != .indirectPointer {
                guard let slot = (0..<UInt8(SMMaxTouches)).first(where: { !slots.values.contains($0) })
                else { break }
                slots[touch] = slot
            }
            touchesMoved(touches, with: event)
        }

        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            for touch in touches {
                let point = touch.location(in: self)
                if touch.type == .indirectPointer {
                    movePointer(to: point)
                    updateButtons(event?.buttonMask.rawValue ?? 1)
                    continue
                }
                guard let slot = slots[touch] else { continue }
                device?.touch(CGPoint(x: point.x / max(1, bounds.width), y: point.y / max(1, bounds.height)),
                              down: true, slot: slot)
            }
        }

        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
            for touch in touches {
                if touch.type == .indirectPointer { updateButtons(0) }
                if let slot = slots.removeValue(forKey: touch) { device?.touch(.zero, down: false, slot: slot) }
            }
        }

        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
            touchesEnded(touches, with: event)
        }

        func observePointer() {
            let hover = UIHoverGestureRecognizer(target: self, action: #selector(hovered))
            hover.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.indirectPointer.rawValue)]
            addGestureRecognizer(hover)
            let wheel = UIPanGestureRecognizer(target: self, action: #selector(scrolled))
            wheel.allowedTouchTypes = []
            wheel.allowedScrollTypesMask = .all
            addGestureRecognizer(wheel)
            NotificationCenter.default.addObserver(self, selector: #selector(disconnectMouse),
                                                   name: .GCMouseDidDisconnect, object: nil)
        }

        @objc private func hovered(_ gesture: UIHoverGestureRecognizer) {
            switch gesture.state {
            case .began, .changed: movePointer(to: gesture.location(in: self))
            default: pointer = nil
            }
        }

        @objc private func scrolled(_ gesture: UIPanGestureRecognizer) {
            connectMouse()
            device?.scroll(gesture.translation(in: self))
            gesture.setTranslation(.zero, in: self)
        }

        private func connectMouse() {
            if !mouseConnected {
                mouseConnected = true
                device?.mouse(true)
            }
        }

        private func movePointer(to position: CGPoint) {
            connectMouse()
            if let previous = pointer {
                device?.mouseMotion(position.x - previous.x, position.y - previous.y)
            }
            pointer = position
        }

        private func updateButtons(_ mask: Int) {
            for index in 0..<5 where (mask ^ buttons) & (1 << index) != 0 {
                device?.mouseButton(index, down: mask & (1 << index) != 0)
            }
            buttons = mask
        }

        @objc private func disconnectMouse() {
            guard mouseConnected else { return }
            updateButtons(0)
            pointer = nil
            mouseConnected = false
            device?.mouse(false)
        }

        func releaseInput() {
            disconnectMouse()
            for slot in slots.values { device?.touch(.zero, down: false, slot: slot) }
            slots.removeAll()
        }
    }
}
