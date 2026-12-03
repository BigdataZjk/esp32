import Foundation
import Security

actor CredentialStore {
    struct Values: Codable, Equatable, Sendable {
        var deepseek: String?
        var wifi = [String: Data]()
    }

    private let service: String
    private let legacyDevice: String?
    private let account = "credentials"
    private let fileURL: URL
    private var loaded: Result<Values, Error>?

    init(service: String = "com.local.xiaozhi.macbridge", legacyDevice: String?) {
        self.service = service
        self.legacyDevice = legacyDevice
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSHomeDirectory()).appendingPathComponent("Library/Application Support")
        self.fileURL = base
            .appendingPathComponent("XiaozhiMac", isDirectory: true)
            .appendingPathComponent("credentials.json")
    }

    func load() throws -> Values {
        if let loaded { return try loaded.get() }
        let result = Result { try readOrMigrate() }
        loaded = result
        return try result.get()
    }

    func setDeepSeek(_ key: String?) throws {
        if case .failure = loaded { loaded = nil }
        var values = try load()
        values.deepseek = key
        try save(values)
    }

    func pairingKey(for device: String) throws -> Data {
        var values = try load()
        if let saved = values.wifi[device], saved.count == 32 { return saved }
        var generated = Data(count: 32)
        let status = generated.withUnsafeMutableBytes {
            SecRandomCopyBytes(kSecRandomDefault, $0.count, $0.baseAddress!)
        }
        guard status == errSecSuccess else { throw BridgeError.message("无法创建 Wi-Fi 配对凭据") }
        values.wifi[device] = generated
        try save(values)
        return generated
    }

    private func readOrMigrate() throws -> Values {
        if FileManager.default.fileExists(atPath: fileURL.path) {
            let data = try Data(contentsOf: fileURL)
            return try JSONDecoder().decode(Values.self, from: data)
        }
        // Silently migrate from legacy Keychain only if accessible without prompting.
        if let data = withoutKeychainPrompts({ try? read(account) }),
           let values = try? JSONDecoder().decode(Values.self, from: data) {
            try? save(values)
            return values
        }
        var values = Values()
        if let keyData = withoutKeychainPrompts({ try? read("deepseek") }),
           let key = String(data: keyData, encoding: .utf8) {
            values.deepseek = key
        }
        if let legacyDevice,
           let key = withoutKeychainPrompts({ try? read("wifi.\(legacyDevice)") }),
           key.count == 32 {
            values.wifi[legacyDevice] = key
        }
        if values != Values() {
            try? save(values)
        }
        return values
    }

    private func read(_ account: String) throws -> Data? {
        var request = query(account)
        request[kSecReturnData as String] = true
        request[kSecMatchLimit as String] = kSecMatchLimitOne
        var item: CFTypeRef?
        let status = SecItemCopyMatching(request as CFDictionary, &item)
        if status == errSecItemNotFound { return nil }
        guard status == errSecSuccess, let data = item as? Data else {
            throw BridgeError.message("钥匙串读取失败（\(status)）")
        }
        return data
    }

    private func save(_ values: Values) throws {
        let data = try JSONEncoder().encode(values)
        let directory = fileURL.deletingLastPathComponent()
        try FileManager.default.createDirectory(
            at: directory, withIntermediateDirectories: true,
            attributes: [.posixPermissions: 0o700])
        try data.write(to: fileURL, options: .atomic)
        try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: fileURL.path)
        loaded = .success(values)
    }

    // The old items use the file-based Keychain, which ignores LAContext's interaction setting.
    private func withoutKeychainPrompts<T>(_ operation: () -> T?) -> T? {
        var allowed = DarwinBoolean(true)
        guard SecKeychainGetUserInteractionAllowed(&allowed) == errSecSuccess,
              SecKeychainSetUserInteractionAllowed(false) == errSecSuccess
        else { return nil }
        defer { SecKeychainSetUserInteractionAllowed(allowed.boolValue) }
        return operation()
    }

    private func query(_ account: String) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: service,
         kSecAttrAccount as String: account]
    }
}
