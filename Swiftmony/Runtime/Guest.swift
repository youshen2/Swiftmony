import Foundation

nonisolated struct GuestFile: Identifiable, Hashable, Sendable {
    let path: String
    let mode: UInt32
    let size: Int64
    var id: String { path }
    var name: String { String(path.split(separator: "/").last ?? "") }
    var directory: Bool { mode & 0o170000 == 0o040000 }
    var link: Bool { mode & 0o170000 == 0o120000 }
    var executable: Bool { !link && mode & 0o111 != 0 }
}

nonisolated enum Guest {
    static func files(folder: URL, path: String) throws -> [GuestFile] {
        var result: [GuestFile] = []
        if let error = sm_list(folder.path, path, { name, mode, size in
            if let name { result.append(GuestFile(path: String(cString: name), mode: mode, size: Int64(clamping: size))) }
        }) {
            defer { free(error) }
            throw Failure(String(cString: error))
        }
        return result.sorted { $0.directory != $1.directory ? $0.directory : $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    @concurrent static func execute(_ item: Container, path: String, arguments: String,
                        output: @escaping @Sendable (String) -> Void) async -> String {
        var transcript = ""
        var pending = ""
        let clock = ContinuousClock()
        var last = clock.now
        let error = sm_execute(item.folder.path, item.model, item.serial, path, arguments, { _ in
            !Task.isCancelled
        }, { line in
            guard let line else { return }
            pending += String(cString: line)
            if last.duration(to: clock.now) > .milliseconds(100) {
                transcript += pending
                output(transcript)
                pending = ""
                last = clock.now
            }
        })
        transcript += pending
        if let error {
            transcript += "\n" + String(cString: error)
            free(error)
        }
        do { try transcript.write(to: item.log, atomically: true, encoding: .utf8) }
        catch { transcript += "\n日志写入失败，\(error.localizedDescription)" }
        return transcript
    }
}
