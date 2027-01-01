import SwiftUI

// Sample the guest compositor independently of SwiftUI's refresh cadence.
// Use host uptime so pausing a container starts a fresh measurement window.
struct GuestRates {
    var frameRate = "—"
    var speed = "—"
    var memory = "—"
    var download = "—"
    var upload = "—"

    init() {}

    init(from start: SMState, to end: SMState, seconds: Double) {
        let fps = Double(end.frames - start.frames) / seconds
        let mips = Double(end.instructions - start.instructions) / seconds / 1_000_000
        frameRate = "\(fps.formatted(.number.precision(.fractionLength(1)))) FPS"
        speed = "\(Int(mips.rounded())) MIPS"
        memory = (Int64(end.usedKiB) * 1024).bytes
        download = Int64(Double(end.rxBytes - start.rxBytes) / seconds).bytes + "/s"
        upload = Int64(Double(end.txBytes - start.txBytes) / seconds).bytes + "/s"
    }
}

struct PerformanceOverlay: View {
    let rates: GuestRates
    @State private var corner = Alignment.topLeading
    @GestureState private var offset = CGSize.zero

    var body: some View {
        GeometryReader { box in
            VStack(alignment: .leading, spacing: 2) {
                Text(rates.frameRate).font(.subheadline.bold()).foregroundStyle(.mint)
                Text(rates.speed)
                Text(rates.memory)
            }
            .font(.caption2.weight(.medium))
            .monospacedDigit()
            .foregroundStyle(.white)
            .padding(.vertical, 6)
            .padding(.horizontal, 10)
            .background(.black.opacity(0.72), in: RoundedRectangle(cornerRadius: 12))
            .accessibilityElement(children: .combine)
            .offset(offset)
            .gesture(DragGesture(coordinateSpace: .named("guest"))
                .updating($offset) { value, current, _ in current = value.translation }
                .onEnded { value in
                    let end = value.predictedEndLocation
                    corner = Alignment(horizontal: end.x < box.size.width / 2 ? .leading : .trailing,
                                       vertical: end.y < box.size.height / 2 ? .top : .bottom)
                })
            .padding(8)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: corner)
        }
        .coordinateSpace(.named("guest"))
    }
}

#Preview {
    var state = SMState()
    state.frames = 24
    state.instructions = 178_000_000
    state.usedKiB = 1_024_000
    return PerformanceOverlay(rates: GuestRates(from: SMState(), to: state, seconds: 1))
}
