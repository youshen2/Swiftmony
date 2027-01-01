import SwiftUI

struct CreateContainer: View {
    let source: Source
    @Environment(\.dismiss) private var dismiss
    @Environment(Library.self) private var library
    @State private var name = ""
    @State private var cached: Int64 = 0
    @State private var error: String?

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    TextField("容器名称", text: $name)
                } footer: {
                    Text("留空时使用固件机型命名。每个容器都有独立的系统镜像和设备信息。")
                }
                Section("固件") {
                    switch source {
                    case .online(let device):
                        DeviceRow(symbol: device.symbol, title: device.name, subtitle: device.version, size: device.size)
                        LabeledContent("来源", value: device.url.host() ?? "")
                        if cached > 0 {
                            LabeledContent("已缓存", value: cached.bytes)
                            Button("清除下载缓存", role: .destructive) {
                                do { try Installer.clear(Installer.cache(for: device)); cached = 0 }
                                catch { self.error = error.localizedDescription }
                            }
                        }
                    case .local(let url):
                        Label(url.lastPathComponent, systemImage: "doc.zipper")
                    }
                    if let space = try? URL.applicationSupportDirectory.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]).volumeAvailableCapacityForImportantUsage {
                        LabeledContent("本机可用", value: space.bytes)
                    }
                }
                Section {
                    Button {
                        library.add(source, name: name.trimmingCharacters(in: .whitespacesAndNewlines))
                        dismiss()
                    } label: {
                        Text(action).frame(maxWidth: .infinity).fontWeight(.semibold)
                    }
                } footer: {
                    Text("请使用可信的全量更新包。解压时会核对分区摘要，需额外预留系统镜像空间。")
                }
                if let error { Text(error).foregroundStyle(.red) }
            }
            .navigationTitle("新建容器").navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("取消") { dismiss() } }
            }
            .onAppear {
                if case .online(let firmware) = source {
                    name = firmware.name
                    cached = Int64((try? Installer.cache(for: firmware).resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0)
                }
            }
        }
    }

    private var action: String {
        if case .online = source { return cached > 0 ? "继续下载并创建" : "下载并创建" }
        return "导入并创建"
    }
}

struct AboutView: View {
    @Environment(\.dismiss) private var dismiss
    var body: some View {
        NavigationStack {
            List {
                Section("运行环境") {
                    Label("ARM64 用户态运行时", systemImage: "cpu")
                    Text("Swiftmony 在本机执行鸿蒙程序，提供进程调度、Binder 通信与虚拟显示设备。系统允许时自动使用 JIT 加速。固件镜像以只读方式挂载。")
                }
                Section("开源项目") {
                    Link("Swiftmony · AGPL-3.0", destination: URL(string: "https://github.com/youshen2/Swiftmony")!)
                    Link("Droidmony · AGPL-3.0", destination: URL(string: "https://github.com/NarYuki/Droidmony")!)
                    Link("arm64emu-user · Apache-2.0", destination: URL(string: "https://github.com/sylirre/arm64emu-user")!)
                    Link("OpenHarmony", destination: URL(string: "https://github.com/openharmony")!)
                }
                Section("许可与声明") {
                    ForEach(["Projects", "Droidmony-AGPL", "arm64emu-user", "arm64emu-user-NOTICE", "Drivers"], id: \.self) { name in
                        if let url = Bundle.main.url(forResource: name, withExtension: "txt") {
                            NavigationLink(name) {
                                ScrollView {
                                    Text((try? String(contentsOf: url, encoding: .utf8)) ?? "")
                                        .font(.footnote).textSelection(.enabled).padding()
                                }
                                .navigationTitle(name)
                            }
                        }
                    }
                }
            }
            .navigationTitle("关于 Swiftmony")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar { Button("完成") { dismiss() } }
        }
    }
}
