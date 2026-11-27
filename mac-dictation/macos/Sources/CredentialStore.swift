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
    private var loaded: Result<Values, Error>?

    init(service: String = "com.local.xiaozhi.macbridge", legacyDevice: String?) {
        self.service = service
        self.legacyDevice = legacyDevice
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
        if key == nil { removeLegacy("deepseek") }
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
        if let data = try read(account) {
            return try JSONDecoder().decode(Values.self, from: data)
        }
        var values = Values()
        values.deepseek = try read("deepseek").flatMap { String(data: $0, encoding: .utf8) }
        if let legacyDevice,
           let key = withoutKeychainPrompts({ try? read("wifi.\(legacyDevice)") }),
           key.count == 32 {
            values.wifi[legacyDevice] = key
        }
        if values != Values() {
            try save(values)
            guard let data = try read(account), try JSONDecoder().decode(Values.self, from: data) == values
            else { throw BridgeError.message("钥匙串迁移校验失败") }
            if values.deepseek != nil { removeLegacy("deepseek") }
            if let legacyDevice, values.wifi[legacyDevice] != nil { removeLegacy("wifi.\(legacyDevice)") }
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
        var item = query(account)
        let update = [kSecValueData as String: data]
        var status = SecItemUpdate(item as CFDictionary, update as CFDictionary)
        if status == errSecItemNotFound {
            item[kSecValueData as String] = data
            item[kSecAttrLabel as String] = "小智 Mac 助手凭据"
            status = SecItemAdd(item as CFDictionary, nil)
            if status == errSecDuplicateItem {
                throw BridgeError.message("钥匙串凭据已由另一个小智实例创建，请重新打开应用")
            }
        }
        guard status == errSecSuccess else { throw BridgeError.message("钥匙串保存失败（\(status)）") }
        loaded = .success(values)
    }

    private func removeLegacy(_ account: String) {
        _ = withoutKeychainPrompts { SecItemDelete(query(account) as CFDictionary) }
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
