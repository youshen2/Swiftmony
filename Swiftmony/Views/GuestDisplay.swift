import GameController
import SwiftUI

struct GuestDisplay: View {
    let frame: CGImage
    let device: BootDevice
    let active: Bool

    var body: some View {
        GeometryReader { proxy in
            let scale = min(proxy.size.width / CGFloat(frame.width), proxy.size.height / CGFloat(frame.height))
            let size = CGSize(width: CGFloat(frame.width) * scale, height: CGFloat(frame.height) * scale)
            Image(decorative: frame, scale: 1)
                .resizable()
                .frame(width: size.width, height: size.height)
                .overlay { TouchSurface(device: device, active: active) }
                .accessibilityLabel("鸿蒙系统画面")
                .position(x: proxy.size.width / 2, y: proxy.size.height / 2)
        }
        .onAppear { device.keyboard(GCKeyboard.coalesced != nil, source: .accessory) }
        .onReceive(NotificationCenter.default.publisher(for: .GCKeyboardDidConnect)) { _ in
            device.keyboard(true, source: .accessory)
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCKeyboardDidDisconnect)) { _ in
            device.keyboard(false, source: .accessory)
        }
        .onDisappear { device.keyboard(false, source: .accessory) }
    }
}

// DragGesture folds all fingers into a single drag. UIKit keeps a stable
// UITouch for each contact and reports cancellations during system gestures.
private struct TouchSurface: UIViewRepresentable {
    let device: BootDevice
    let active: Bool

    func makeUIView(context: Context) -> Surface {
        let view = Surface()
        view.isMultipleTouchEnabled = true
        view.device = device
        return view
    }

    func updateUIView(_ view: Surface, context: Context) {
        if view.device !== device {
            view.releaseTouches()
            view.device = device
        }
        view.active = active
    }

    static func dismantleUIView(_ view: Surface, coordinator: ()) {
        view.active = false
        view.releaseTouches()
    }

    final class Surface: UIView {
        weak var device: BootDevice?
        private var slots: [UITouch: UInt8] = [:]

        var active = false {
            didSet {
                guard active != oldValue else { return }
                if active {
                    if window != nil { becomeFirstResponder() }
                } else {
                    device?.releaseKeys()
                    resignFirstResponder()
                }
            }
        }

        override var canBecomeFirstResponder: Bool { active }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            if active && window != nil { becomeFirstResponder() }
        }

        // Leave system shortcuts and presses without a keyboard usage to UIKit.
        private func forward(_ presses: Set<UIPress>, down: Bool) -> Set<UIPress> {
            guard active, let device else { return presses }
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
            for touch in touches {
                guard let slot = (0..<UInt8(SMMaxTouches)).first(where: { !slots.values.contains($0) })
                else { break }
                slots[touch] = slot
            }
            touchesMoved(touches, with: event)
        }

        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            for touch in touches {
                guard let slot = slots[touch] else { continue }
                let point = touch.location(in: self)
                device?.touch(CGPoint(x: point.x / max(1, bounds.width), y: point.y / max(1, bounds.height)),
                              down: true, slot: slot)
            }
        }

        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
            for touch in touches {
                if let slot = slots.removeValue(forKey: touch) { device?.touch(.zero, down: false, slot: slot) }
            }
        }

        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
            touchesEnded(touches, with: event)
        }

        func releaseTouches() {
            for slot in slots.values { device?.touch(.zero, down: false, slot: slot) }
            slots.removeAll()
        }
    }
}
