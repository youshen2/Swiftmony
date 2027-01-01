import SwiftUI

struct GuestKeyboard: View {
    let device: BootDevice
    @Environment(\.verticalSizeClass) private var height
    @State private var modifiers = Set<UInt16>()
    @State private var symbols = false

    private var shifted: Bool { modifiers.contains(42) }
    private var keyHeight: CGFloat { height == .compact ? 26 : 38 }

    var body: some View {
        VStack(spacing: 4) {
            ScrollView(.horizontal) {
                HStack(spacing: 5) {
                    key("Esc", 1)
                    key("Tab", 15)
                    modifier("Ctrl", 29)
                    modifier("Alt", 56)
                    modifier("Win", 125)
                    key("←", 105)
                    key("↑", 103)
                    key("↓", 108)
                    key("→", 106)
                    key("Home", 102)
                    key("End", 107)
                    key("Del", 111)
                    key("音量−", 114)
                    key("音量+", 115)
                    key("静音", 113)
                }
                .font(.subheadline)
                .fixedSize(horizontal: true, vertical: false)
            }
            .scrollIndicators(.hidden)
            if symbols {
                row(shifted ? "!@#$%^&*()" : "1234567890", codes: Array(2...11))
                row(shifted ? "~_+{}|:\"<>" : "`-=[]\\;',.", codes: [41, 12, 13, 26, 27, 43, 39, 40, 51, 52])
            } else {
                row(shifted ? "QWERTYUIOP" : "qwertyuiop", codes: Array(16...25))
                row(shifted ? "ASDFGHJKL" : "asdfghjkl", codes: Array(30...38))
            }
            HStack(spacing: 4) {
                modifier("⇧", 42).accessibilityLabel("Shift")
                if symbols {
                    key(shifted ? "?" : "/", 53)
                    key("←", 105)
                    key("↑", 103)
                    key("↓", 108)
                    key("→", 106)
                } else {
                    letters(shifted ? "ZXCVBNM" : "zxcvbnm", codes: Array(44...50))
                }
                key("⌫", 14).accessibilityLabel("退格")
            }
            HStack(spacing: 4) {
                Button(symbols ? "ABC" : "123") { symbols.toggle() }
                key(shifted ? "<" : ",", 51)
                key("空格", 57).frame(minWidth: 100)
                key(shifted ? ">" : ".", 52)
                key("换行", 28).frame(minWidth: 56)
            }
        }
        .buttonStyle(KeyboardStyle(height: keyHeight))
        .frame(maxWidth: 650)
        .padding(.horizontal, 6)
        .padding(.vertical, 4)
        .frame(maxWidth: .infinity)
        .background(.regularMaterial)
        .onAppear { device.keyboard(true) }
        .onDisappear { device.keyboard(false) }
    }

    private func row(_ text: String, codes: [UInt16]) -> some View {
        HStack(spacing: 4) { letters(text, codes: codes) }
    }

    private func letters(_ text: String, codes: [UInt16]) -> some View {
        ForEach(Array(zip(codes, text)), id: \.0) { code, letter in
            key(String(letter), code)
        }
    }

    private func key(_ title: String, _ code: UInt16) -> some View {
        Button(title) {
            device.key(code, modifiers: modifiers.sorted())
            modifiers.removeAll()
        }
    }

    private func modifier(_ title: String, _ code: UInt16) -> some View {
        Button(title) {
            if modifiers.remove(code) == nil { modifiers.insert(code) }
        }
        .foregroundStyle(modifiers.contains(code) ? Color.accentColor : .primary)
        .accessibilityAddTraits(modifiers.contains(code) ? .isSelected : [])
    }
}

private struct KeyboardStyle: ButtonStyle {
    let height: CGFloat

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .lineLimit(1)
            .minimumScaleFactor(0.65)
            .padding(.horizontal, 5)
            .frame(minWidth: 26, maxWidth: .infinity, minHeight: height)
            .background(.background, in: RoundedRectangle(cornerRadius: 7))
            .opacity(configuration.isPressed ? 0.45 : 1)
            .contentShape(Rectangle())
    }
}
