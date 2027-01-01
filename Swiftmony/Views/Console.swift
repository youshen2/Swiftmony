import SwiftUI

struct Console: View {
    enum Mode {
        case shell, program(String)
        var path: String {
            switch self {
            case .shell: "/system/bin/sh"
            case .program(let path): path
            }
        }
        var title: String {
            switch self {
            case .shell: "命令行"
            case .program(let path): String(path.split(separator: "/").last ?? "")
            }
        }
    }
    let item: Container
    let mode: Mode
    @State private var input: String
    @State private var transcript = ""
    @State private var task: Task<Void, Never>?
    @FocusState private var focused: Bool

    init(item: Container, mode: Mode, file: GuestFile? = nil) {
        self.item = item
        self.mode = mode
        switch mode {
        case .shell: _input = State(initialValue: "uname -a")
        case .program: _input = State(initialValue: file?.path ?? "")
        }
    }

    var body: some View {
        List {
            Section {
                Text(mode.path).font(.subheadline.monospaced()).textSelection(.enabled)
                TextField(isShell ? "输入命令" : "启动参数（可选）", text: $input, axis: .vertical)
                    .font(.body.monospaced()).lineLimit(1...5)
                    .autocorrectionDisabled().textInputAutocapitalization(.never)
                    .focused($focused).disabled(task != nil)
                if isShell {
                    Menu("常用命令", systemImage: "text.badge.plus") {
                        ForEach(["uname -a", "ls /system/bin", "ls /system/bin | grep ^init", "cat /system/build.para", "cat /proc/cmdline", "pwd"], id: \.self) { command in
                            Button(command) { input = command }
                        }
                    }
                    .disabled(task != nil)
                }
                if let task {
                    Button(role: .destructive) { task.cancel() } label: { Label("停止执行", systemImage: "stop.fill") }
                } else {
                    Button(action: run) { Label("运行", systemImage: "play.fill") }
                        .disabled(isShell && input.isEmpty)
                }
            } footer: {
                if isShell { Text("每次运行都会启动新的鸿蒙 Shell。工作目录、环境变量和临时文件只在本次执行期间保留。") }
            }
            if task != nil || !transcript.isEmpty {
                Section {
                    if task != nil { ProgressView("执行中") }
                    Text(transcript).font(.footnote.monospaced()).textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                } header: { Text("输出") }
            }
        }
        .navigationTitle(mode.title).navigationBarTitleDisplayMode(.inline)
        .toolbar { if !transcript.isEmpty && task == nil { ShareLink(item: transcript) } }
        .onDisappear { task?.cancel() }
    }

    private var isShell: Bool {
        if case .shell = mode { return true }
        return false
    }

    private func run() {
        focused = false
        transcript = ""
        let arguments = isShell ? "-c '" + input.replacingOccurrences(of: "'", with: "'\\''") + "'" : input
        task = Task {
            let result = await Guest.execute(item, path: mode.path, arguments: arguments) { update in
                Task { @MainActor in
                    if task != nil { transcript = update }
                }
            }
            transcript = result
            task = nil
        }
    }
}

struct Browser: View {
    let item: Container
    let path: String
    @State private var files: [GuestFile]?
    @State private var query = ""
    @State private var failure: String?

    var body: some View {
        Group {
            if let failure {
                ContentUnavailableView("无法读取目录", systemImage: "folder.badge.questionmark", description: Text(failure))
            } else if let files {
                List {
                    Section(path) {
                        ForEach(files.filter { query.isEmpty || $0.name.localizedCaseInsensitiveContains(query) }) { file in
                            NavigationLink {
                                if file.directory {
                                    Browser(item: item, path: file.path)
                                } else if file.executable {
                                    Console(item: item, mode: .program(file.path))
                                } else {
                                    FileInfo(item: item, file: file)
                                }
                            } label: {
                                Label {
                                    HStack {
                                        Text(file.name).lineLimit(2)
                                        Spacer()
                                        if !file.directory && !file.link { Text(file.size.bytes).font(.caption).foregroundStyle(.secondary) }
                                    }
                                } icon: {
                                    Image(systemName: file.directory ? "folder.fill" : file.link ? "link" : file.executable ? "terminal" : "doc")
                                }
                            }
                        }
                    }
                }
                .searchable(text: $query, prompt: "在此目录搜索")
            } else { ProgressView() }
        }
        .navigationTitle(path == "/" ? "系统文件" : String(path.split(separator: "/").last ?? ""))
        .navigationBarTitleDisplayMode(.inline)
        .task(id: path) {
            do { files = try await Task.detached { try Guest.files(folder: item.folder, path: path) }.value }
            catch { failure = error.localizedDescription }
        }
    }
}

private struct FileInfo: View {
    let item: Container
    let file: GuestFile
    var body: some View {
        List {
            Text(file.path).font(.footnote.monospaced()).textSelection(.enabled)
            LabeledContent("大小", value: file.size.bytes)
            LabeledContent("权限", value: String(file.mode & 0o777, radix: 8))
            if file.size < 262144 {
                NavigationLink("用 cat 查看内容") {
                    Console(item: item, mode: .program("/system/bin/cat"), file: file)
                }
            }
        }
        .navigationTitle(file.name).navigationBarTitleDisplayMode(.inline)
    }
}
