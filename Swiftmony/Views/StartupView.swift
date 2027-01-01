import SwiftUI

struct StartupView: View {
    let item: Container
    var networkEnabled = false
    var soundEnabled = true
    @Environment(\.scenePhase) private var phase
    @State private var machine: BootDevice?
    @State private var task: Task<Void, Never>?
    @State private var state = SMState()
    @State private var frame: CGImage?
    @State private var message: String?
    @State private var showLog = false
    @State private var showStatus = false
    @State private var showBlankDisplay = false
    @State private var showKeyboard = false
    @State private var confirmStop = false
    @State private var fullScreen = false
    @State private var showPerformance = false
    @State private var rates = GuestRates()

    private var immersive: Bool {
        fullScreen && task != nil && state.hasContent && !state.saving && !state.restoring
    }

    var body: some View {
        Group {
            if state.saving || state.restoring {
                ProgressView(state.saving ? "正在保存系统数据" : "正在载入系统数据")
            } else if let frame, let machine, task != nil, state.hasContent || showBlankDisplay {
                GuestDisplay(frame: frame, device: machine)
                    .background(.black)
                    .defersSystemGestures(on: immersive ? [.horizontal, .bottom] : [])
                    .overlay {
                        if showPerformance { PerformanceOverlay(rates: rates) }
                    }
                    .overlay(alignment: .trailing) {
                        if immersive { controls }
                    }
                    .safeAreaInset(edge: .bottom, spacing: 0) {
                        if showKeyboard { GuestKeyboard(device: machine) }
                    }
            } else {
                status
            }
        }
        .navigationTitle(item.name)
        .navigationBarTitleDisplayMode(.inline)
        .statusBarHidden(immersive)
        .persistentSystemOverlays(immersive ? .hidden : .automatic)
        .toolbar(immersive ? .hidden : .automatic, for: .navigationBar, .bottomBar)
        .toolbar {
            ToolbarItemGroup(placement: .topBarTrailing) {
                if frame != nil && task != nil {
                    if state.hasContent {
                        Button("全屏", systemImage: "arrow.up.left.and.arrow.down.right") { fullScreen = true }
                        Button("运行状态", systemImage: "gauge.with.dots.needle.50percent") { showStatus = true }
                    } else if showBlankDisplay {
                        Button("运行状态", systemImage: "gauge.with.dots.needle.50percent") { showBlankDisplay = false }
                    } else {
                        Button("查看屏幕", systemImage: "display") { showBlankDisplay = true }
                    }
                }
                Button("启动日志", systemImage: "doc.text") { showLog = true }
            }
            if task != nil {
                ToolbarItemGroup(placement: .bottomBar) {
                    Button("返回", systemImage: "chevron.backward") { machine?.key(158) }
                        .disabled(frame == nil)
                    Spacer()
                    Button("主屏幕", systemImage: "house") { machine?.key(172) }
                        .disabled(frame == nil)
                    Spacer()
                    keyboardButton.disabled(!state.hasContent)
                    Spacer()
                    Button("电源键", systemImage: "power") { machine?.key(116) }
                    Spacer()
                    Button("停止", systemImage: "stop.fill", role: .destructive) { confirmStop = true }
                }
            }
        }
        .confirmationDialog("停止运行“\(item.name)”？", isPresented: $confirmStop, titleVisibility: .visible) {
            Button("停止运行", role: .destructive) { stop() }
        } message: {
            Text(state.account ? "停止前会将系统数据加密保存到此容器。" : "系统账户尚未就绪，本次更改不会保存。")
        }
        .sheet(isPresented: $showLog) {
            NavigationStack {
                LogView(url: item.bootLog, title: "启动日志", live: task != nil)
                    .toolbar { ToolbarItem(placement: .confirmationAction) { Button("完成") { showLog = false } } }
            }
        }
        .sheet(isPresented: $showStatus) {
            NavigationStack {
                status.navigationTitle("运行状态").navigationBarTitleDisplayMode(.inline)
                    .toolbar { ToolbarItem(placement: .confirmationAction) { Button("完成") { showStatus = false } } }
            }
        }
        .onAppear { if machine == nil { start() } }
        .onChange(of: phase) { _, newPhase in machine?.pause(newPhase != .active) }
        .onDisappear { stop() }
        .task(id: task != nil) {
            if task != nil { await machine?.observeBattery() }
        }
        .task(id: task != nil && phase == .active) {
            var previous = state
            var start = ProcessInfo.processInfo.systemUptime
            while !Task.isCancelled && task != nil && phase == .active {
                refresh()
                let now = ProcessInfo.processInfo.systemUptime
                if now - start >= 1 {
                    rates = GuestRates(from: previous, to: state, seconds: now - start)
                    previous = state
                    start = now
                }
                let watching = (state.hasContent || showBlankDisplay) && !showStatus && !showLog
                try? await Task.sleep(for: .milliseconds(watching ? 33 : 250))
            }
        }
    }

    private var keyboardButton: some View {
        Button(showKeyboard ? "收起键盘" : "键盘",
               systemImage: showKeyboard ? "keyboard.chevron.compact.down" : "keyboard") {
            showKeyboard.toggle()
        }
    }

    private var controls: some View {
        Menu {
            Button("退出全屏", systemImage: "arrow.down.right.and.arrow.up.left") { fullScreen = false }
            keyboardButton
            Toggle("性能悬浮窗", systemImage: "waveform.path.ecg", isOn: $showPerformance)
            Button("运行状态", systemImage: "gauge.with.dots.needle.50percent") { showStatus = true }
            Divider()
            Button("返回", systemImage: "chevron.backward") { machine?.key(158) }
            Button("主屏幕", systemImage: "house") { machine?.key(172) }
            Button("提高音量", systemImage: "speaker.plus") { machine?.key(115) }
            Button("降低音量", systemImage: "speaker.minus") { machine?.key(114) }
            Button("电源键", systemImage: "power") { machine?.key(116) }
            Button("停止", systemImage: "stop.fill", role: .destructive) { confirmStop = true }
        } label: {
            Image(systemName: "ellipsis")
                .font(.headline)
                .foregroundStyle(.white)
                .frame(width: 32, height: 32)
                .background(.black.opacity(0.55), in: Circle())
                .frame(width: 48, height: 48)
                .contentShape(Rectangle())
        }
        .accessibilityLabel("设备控制")
    }

    private var status: some View {
        List {
            Section {
                HStack(spacing: 16) {
                    if task != nil && !state.launcher {
                        ProgressView().controlSize(.large)
                    } else {
                        Image(systemName: task == nil ? "stop.circle" : "display")
                            .font(.largeTitle).foregroundStyle(.tint)
                    }
                    VStack(alignment: .leading, spacing: 5) {
                        Text(message ?? progressTitle).font(.headline).textSelection(.enabled)
                        Text("HarmonyOS \(item.version) · \(item.model)")
                            .font(.subheadline).foregroundStyle(.secondary)
                    }
                }
                .padding(.vertical, 8)
                if task == nil {
                    Button(action: start) { Label("重新启动", systemImage: "arrow.clockwise") }
                }
            }
            Section("启动进度") {
                milestone("参数服务监听", ready: state.parameters)
                milestone("Binder 服务管理器注册", ready: state.manager)
                milestone("图形上下文创建", ready: state.graphics)
                milestone("显示合成器连接", ready: state.display)
                milestone("收到首帧", ready: state.frames > 0)
                milestone("应用孵化服务启动", ready: state.appSpawn)
                milestone("应用框架就绪", ready: state.framework)
                milestone("核心应用就绪通知", ready: state.bundles)
                milestone("包管理服务注册", ready: state.bundleManager)
                milestone("系统账户就绪", ready: state.account)
                milestone("窗口管理服务就绪", ready: state.windowManager)
                if state.lockScreen { milestone("锁屏已就绪", ready: state.lockScreen) }
                milestone("桌面报告就绪", ready: state.launcher)
            }
            if networkEnabled {
                Section("虚拟以太网") {
                    LabeledContent("eth0", value: !state.linkUp ? "未连接" : state.addressAssigned ? "已连接" : "正在获取地址")
                    if state.linkUp && state.addressAssigned {
                        let ip = state.ipv4
                        LabeledContent("IPv4 地址", value: "\(ip.0).\(ip.1).\(ip.2).\(ip.3)")
                    }
                    LabeledContent("已接收", value: Int64(clamping: state.rxBytes).bytes)
                    LabeledContent("已发送", value: Int64(clamping: state.txBytes).bytes)
                }
                .monospacedDigit()
            }
            Section {
                LabeledContent("ARM64 执行方式", value: state.jit ? "JIT" : "解释器")
                if task != nil {
                    if state.hasContent { Toggle("性能悬浮窗", isOn: $showPerformance) }
                    LabeledContent("合成帧率", value: rates.frameRate)
                    LabeledContent("指令执行速度", value: rates.speed)
                    LabeledContent("虚拟内存用量", value: rates.memory)
                    if state.addressAssigned {
                        LabeledContent("接收速率", value: rates.download)
                        LabeledContent("发送速率", value: rates.upload)
                    }
                }
                LabeledContent("进程", value: state.processes.formatted())
                LabeledContent("线程", value: state.threads.formatted())
                LabeledContent("Binder 事务", value: state.transactions.formatted())
                if state.packagesOpened > 0 {
                    LabeledContent("已打开的 HAP 文件", value: state.packagesOpened.formatted())
                }
                if state.verifiedFiles > 0 {
                    LabeledContent("已通过签名校验的文件", value: state.verifiedFiles.formatted())
                }
                LabeledContent("已执行指令", value: state.instructions.formatted())
                if state.frames > 0 {
                    LabeledContent("已合成帧数", value: state.frames.formatted())
                }
            } header: {
                Text("本机运行数据")
            } footer: {
                if task != nil {
                    Text("离开此页会停止运行。系统账户就绪后，停止时会加密保存此容器的设置和应用数据。")
                }
            }
            .monospacedDigit()
        }
    }

    private var progressTitle: String {
        if state.launcher { return "桌面已报告就绪" }
        if state.lockScreen { return "锁屏已就绪" }
        if state.windowManager { return "正在等待桌面启动" }
        if state.account { return "正在等待窗口管理服务" }
        if state.bundleManager && state.verifiedFiles > 0 {
            return "正在配置系统账户，已校验 \(state.verifiedFiles) 个文件"
        }
        if state.bundleManager { return "正在等待系统账户就绪" }
        if state.bundles { return "正在处理系统应用（\(state.packagesOpened) 个 HAP）" }
        if state.framework && state.packagesOpened > 0 {
            return "正在读取系统应用（\(state.packagesOpened) 个 HAP）"
        }
        if state.framework { return "正在加载系统应用" }
        if state.appSpawn { return "正在启动应用框架" }
        if state.frames > 0 { return "正在启动应用服务" }
        if state.display { return "正在等待画面" }
        if state.manager { return "正在启动系统服务" }
        if state.parameters { return "正在启动服务管理器" }
        return "正在启动 init"
    }

    private func milestone(_ text: String, ready: Bool) -> some View {
        Label {
            Text(text)
        } icon: {
            Image(systemName: ready ? "checkmark.circle.fill" : "circle")
                .foregroundStyle(ready ? Color.green : Color.secondary)
        }
        .accessibilityValue(ready ? "已完成" : "等待中")
    }

    private func start() {
        let device = BootDevice(networkEnabled: networkEnabled, soundEnabled: soundEnabled)
        machine = device
        frame = nil
        showBlankDisplay = false
        showKeyboard = false
        fullScreen = false
        rates = GuestRates()
        message = nil
        state = SMState()
        device.pause(phase != .active)
        task = Task {
            let result = await device.boot(item)
            refresh()
            message = result
            task = nil
        }
    }

    private func refresh() {
        guard let machine else { return }
        let (status, image) = machine.read(after: state.frames)
        state = status
        if let image { frame = image }
    }

    private func stop() {
        task?.cancel()
        machine?.pause(false)
    }
}

private struct GuestDisplay: View {
    let frame: CGImage
    let device: BootDevice

    var body: some View {
        GeometryReader { proxy in
            let scale = min(proxy.size.width / CGFloat(frame.width), proxy.size.height / CGFloat(frame.height))
            let size = CGSize(width: CGFloat(frame.width) * scale, height: CGFloat(frame.height) * scale)
            Image(decorative: frame, scale: 1)
                .resizable()
                .frame(width: size.width, height: size.height)
                .overlay { TouchSurface(device: device) }
                .accessibilityLabel("鸿蒙系统画面")
                .position(x: proxy.size.width / 2, y: proxy.size.height / 2)
        }
    }
}

// DragGesture folds all fingers into a single drag. UIKit keeps a stable
// UITouch for each contact and reports cancellations during system gestures.
private struct TouchSurface: UIViewRepresentable {
    let device: BootDevice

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
    }

    static func dismantleUIView(_ view: Surface, coordinator: ()) {
        view.releaseTouches()
    }

    final class Surface: UIView {
        weak var device: BootDevice?
        private var slots: [UITouch: UInt8] = [:]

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
