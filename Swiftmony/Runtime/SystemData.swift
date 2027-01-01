import Foundation
import Security

// The guest cannot see the archive key. It belongs to a single installation
// and is used only by Apple Encrypted Archive on the host.
nonisolated enum SystemData {
    static let filename = "system-data.aea"

    private static func identity(_ item: Container) -> [String: Any] {
        [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: "moye.Swiftmony.SystemData",
            kSecAttrAccount as String: item.id.uuidString
        ]
    }

    static func open(_ item: Container) throws -> FileHandle {
        let path = item.folder.appending(path: "session.lock").path
        let fd = Darwin.open(path, O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0o600)
        guard fd >= 0 else { throw StorageFailure.open }
        let lock = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
        guard flock(fd, LOCK_EX | LOCK_NB) == 0 else { throw StorageFailure.busy }
        return lock
    }

    static func key(for item: Container) throws -> Data {
        var query = identity(item)
        query[kSecReturnData as String] = true
        var value: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &value)
        if status == errSecSuccess, let bytes = value as? Data, bytes.count == 32 { return bytes }
        guard status == errSecItemNotFound else { throw StorageFailure.key(status) }
        if FileManager.default.fileExists(atPath: item.folder.appending(path: filename).path) {
            throw StorageFailure.missingKey
        }
        var key = Data(count: 32)
        let random = key.withUnsafeMutableBytes { SecRandomCopyBytes(kSecRandomDefault, $0.count, $0.baseAddress!) }
        guard random == errSecSuccess else { throw StorageFailure.key(random) }
        var entry = identity(item)
        entry[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
        entry[kSecValueData as String] = key
        let inserted = SecItemAdd(entry as CFDictionary, nil)
        guard inserted == errSecSuccess else { throw StorageFailure.key(inserted) }
        return key
    }

    static func removeKey(for item: Container) throws {
        let status = SecItemDelete(identity(item) as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else { throw StorageFailure.key(status) }
    }

    private enum StorageFailure: LocalizedError {
        case open, busy, missingKey, key(OSStatus)
        var errorDescription: String? {
            switch self {
            case .open: "无法打开容器目录。"
            case .busy: "此容器正在运行或保存数据，请稍后再试。"
            case .missingKey: "这台设备上找不到该容器的存储密钥，已保留原始系统数据。"
            case .key(errSecMissingEntitlement): "当前应用签名无法访问钥匙串，请使用 Xcode 签名后重新运行。"
            case .key(let status): "无法访问此容器的存储密钥（\(status)）。请解锁设备后重试。"
            }
        }
    }
}
