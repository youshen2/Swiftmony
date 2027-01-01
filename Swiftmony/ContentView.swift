import SwiftUI
import UniformTypeIdentifiers

struct ContentView: View {
    @Environment(Library.self) private var library
    @State private var source: Source?
    @State private var picking = false
    @State private var information = false

    var body: some View {
        NavigationStack {
            List {
                if let activity = library.activity {
                    Section {
                        VStack(alignment: .leading, spacing: 10) {
                            HStack {
                                Text(activity.label).font(.headline)
                                Spacer()
                                Button("取消", role: .cancel) { library.cancel() }
                            }
                            ProgressView(value: activity.fraction)
                            Text(activity.fraction, format: .percent.precision(.fractionLength(1)))
                                .monospacedDigit().font(.caption).foregroundStyle(.secondary)
                        }
                        .padding(.vertical, 6)
                    } footer: {
                        Text("请保持应用在前台。取消下载后，可从同一机型继续。")
                    }
                }
                if !library.containers.isEmpty {
                    Section("我的容器") {
                        ForEach(library.containers) { item in
                            NavigationLink(value: item.id) {
                                DeviceRow(symbol: item.symbol, title: item.name,
                                          subtitle: "HarmonyOS \(item.version)", size: item.size)
                            }
                        }
                    }
                }
                if library.activity == nil {
                    if library.containers.isEmpty {
                        Section {
                            VStack(alignment: .leading, spacing: 12) {
                                Image(systemName: "square.stack.3d.up.fill")
                                    .font(.system(size: 44)).symbolRenderingMode(.hierarchical)
                                    .foregroundStyle(.indigo)
                                Text("创建鸿蒙容器").font(.title2.bold())
                                Text("导入完整的系统更新包，或选择机型下载固件。在本机启动系统服务、运行 ARM64 程序和浏览文件。")
                                    .font(.subheadline).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                                importButton.buttonStyle(.borderedProminent).controlSize(.large)
                                    .padding(.top, 2)
                            }
                            .padding(.vertical, 10)
                        }
                    } else {
                        Section { importButton }
                    }
                    Section {
                        ForEach(Firmware.catalog) { firmware in
                            Button { source = .online(firmware) } label: {
                                DeviceRow(symbol: firmware.symbol, title: firmware.name,
                                          subtitle: "HarmonyOS \(firmware.version)", size: firmware.size, download: true)
                            }
                            .buttonStyle(.plain)
                        }
                    } header: {
                        Text("在线固件")
                    } footer: {
                        Text("固件来自华为更新服务器。系统启动功能仍在开发，兼容性因固件而异。")
                    }
                }
            }
            .navigationTitle("Swiftmony")
            .toolbar {
                Button("关于", systemImage: "info.circle") { information = true }
            }
            .navigationDestination(for: UUID.self) { id in ContainerDetail(id: id) }
            .fileImporter(isPresented: $picking, allowedContentTypes: [.zip]) { result in
                do { source = .local(try result.get()) }
                catch { library.failure = error.localizedDescription }
            }
            .sheet(item: $source) { source in CreateContainer(source: source) }
            .sheet(isPresented: $information) { AboutView() }
            .alert("未能完成操作", isPresented: Binding(get: { library.failure != nil }, set: { if !$0 { library.failure = nil } })) {
                Button("好") { library.failure = nil }
            } message: { Text(library.failure ?? "") }
        }
    }

    private var importButton: some View {
        Button { picking = true } label: {
            Label("从文件导入", systemImage: "folder").frame(maxWidth: .infinity)
        }
    }
}

struct DeviceRow: View {
    let symbol: String
    let title: String
    let subtitle: String
    let size: Int64
    var download = false

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: symbol).font(.title2.weight(.medium)).frame(width: 34).foregroundStyle(.indigo)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text(title).font(.headline)
                Text(subtitle).font(.caption).foregroundStyle(.secondary)
            }
            Spacer(minLength: 4)
            Text(size.bytes).font(.caption).foregroundStyle(.secondary)
            if download { Image(systemName: "arrow.down.circle").font(.title3).foregroundStyle(.tint) }
        }
        .padding(.vertical, 6)
        .contentShape(Rectangle())
    }
}

#Preview {
    ContentView().environment(Library())
}
