import SwiftUI

struct ContainerDetail: View {
    let id: UUID
    @Environment(Library.self) private var library
    @Environment(\.dismiss) private var dismiss
    @State private var deleting = false
    @State private var editing: Container?
    @State private var networkEnabled = false
    @State private var soundEnabled = true

    var body: some View {
        if let item = library.containers.first(where: { $0.id == id }) {
            List {
                Section {
                    DeviceRow(symbol: item.symbol, title: item.model, subtitle: "HarmonyOS \(item.version)", size: item.size)
                    Button { editing = item } label: { Label("编辑设备信息", systemImage: "pencil") }
                }
                Section {
                    NavigationLink {
                        StartupView(item: item, networkEnabled: networkEnabled, soundEnabled: soundEnabled)
                    } label: {
                        Label("启动系统", systemImage: "power")
                    }
                    Toggle(isOn: $soundEnabled) {
                        Label("播放系统声音", systemImage: "speaker.wave.2")
                    }
                    Toggle(isOn: $networkEnabled) {
                        Label("允许系统联网", systemImage: "network")
                    }
                    NavigationLink { LogView(url: item.bootLog, title: "启动日志") } label: {
                        Label("启动日志", systemImage: "doc.text.magnifyingglass")
                    }
                } header: { Text("HarmonyOS") } footer: {
                    Text(networkEnabled
                         ? "鸿蒙系统和应用可访问公网，可能发送虚拟设备标识和诊断数据。如果系统 DNS 只返回测试网段地址，将通过 Cloudflare 的加密 DNS 查询域名。"
                         : "首次设置可能需要联网。扫描系统应用需要较长时间，运行期间请保持应用在前台。")
                }
                Section("程序与文件") {
                    NavigationLink {
                        Console(item: item, mode: .shell)
                    } label: {
                        Label("命令行", systemImage: "terminal")
                    }
                    NavigationLink {
                        Browser(item: item, path: "/system/bin")
                    } label: { Label("系统程序", systemImage: "square.grid.2x2") }
                    NavigationLink {
                        Browser(item: item, path: "/")
                    } label: { Label("浏览文件", systemImage: "folder") }
                    NavigationLink {
                        LogView(url: item.log, title: "程序日志")
                    } label: { Label("程序日志", systemImage: "doc.text") }
                }
                Section("已校验分区") {
                    ForEach(item.partitions) { part in
                        DisclosureGroup {
                            Text(part.digest.map { String(format: "%02x", $0) }.joined())
                                .font(.caption.monospaced()).textSelection(.enabled)
                        } label: { LabeledContent(part.name, value: Int64(part.size).bytes) }
                    }
                }
                Section {
                    Button("删除容器", role: .destructive) { deleting = true }
                }
            }
            .navigationTitle(item.name)
            .sheet(item: $editing) { EditContainer(item: $0) }
            .confirmationDialog("删除“\(item.name)”？", isPresented: $deleting, titleVisibility: .visible) {
                Button("删除容器", role: .destructive) {
                    do { try library.remove(item); dismiss() }
                    catch { library.failure = error.localizedDescription }
                }
            } message: { Text("该容器的分区镜像、系统数据、存储密钥和运行日志将被永久删除。") }
        }
    }
}

private struct EditContainer: View {
    @State var item: Container
    @Environment(Library.self) private var library
    @Environment(\.dismiss) private var dismiss
    @State private var failure: String?

    var body: some View {
        NavigationStack {
            Form {
                TextField("名称", text: $item.name)
                Section("设备标识") {
                    TextField("机型", text: $item.model)
                    TextField("序列号", text: $item.serial)
                    Button("生成新序列号") { item.serial = Container.serialNumber() }
                }
                .textInputAutocapitalization(.characters)
                .autocorrectionDisabled()
                if let failure { Text(failure).foregroundStyle(.red) }
            }
            .navigationTitle("设备信息").navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("取消") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("保存") {
                        item.name = item.name.trimmingCharacters(in: .whitespacesAndNewlines)
                        do { try library.update(item); dismiss() }
                        catch { failure = error.localizedDescription }
                    }
                    .disabled(item.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ||
                              item.model.range(of: "^[A-Za-z0-9._-]{1,40}$", options: .regularExpression) == nil ||
                              item.serial.range(of: "^[A-Z0-9]{6,32}$", options: .regularExpression) == nil)
                }
            }
        }
    }
}

struct LogView: View {
    let url: URL
    let title: String
    var live = false
    @State private var text = ""
    @State private var truncated = false

    var body: some View {
        Group {
            if text.isEmpty {
                ContentUnavailableView("暂无日志", systemImage: "doc.text", description: Text("启动系统或执行程序后，可在这里查看日志。"))
            } else {
                ScrollView {
                    VStack(alignment: .leading, spacing: 12) {
                        if truncated {
                            Text("正在显示最近的记录，可通过分享按钮导出日志文件。")
                                .font(.footnote).foregroundStyle(.secondary)
                        }
                        Text(text).textSelection(.enabled).font(.caption.monospaced())
                            .frame(maxWidth: .infinity, alignment: .leading)
                    }
                    .padding()
                }
                .defaultScrollAnchor(.bottom)
                .toolbar { ShareLink(item: url) }
            }
        }
        .navigationTitle(title).navigationBarTitleDisplayMode(.inline)
        .task {
            repeat {
                if let file = try? FileHandle(forReadingFrom: url) {
                    defer { try? file.close() }
                    let end = (try? file.seekToEnd()) ?? 0
                    truncated = end > 32_768
                    try? file.seek(toOffset: truncated ? end - 32_768 : 0)
                    if let data = try? file.readToEnd() {
                        let start = truncated ? data.firstIndex(of: 10).map { $0 + 1 } ?? 0 : 0
                        text = String(decoding: data.dropFirst(start), as: UTF8.self)
                    }
                }
                if !live { break }
                try? await Task.sleep(for: .seconds(1))
            } while !Task.isCancelled
        }
    }
}
