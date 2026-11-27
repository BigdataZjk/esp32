import Foundation
import Security

@MainActor
enum PhoneKeychain {
    private static let accessibility = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
    private static let query: [String: Any] = [
        kSecClass as String: kSecClassGenericPassword,
        kSecAttrService as String: "com.local.xiaozhi.iphone",
        kSecAttrAccount as String: "DeepSeek"
    ]

    static func load() throws -> String? {
        var options = query
        options[kSecReturnData as String] = true
        options[kSecReturnAttributes as String] = true
        var result: CFTypeRef?
        let status = SecItemCopyMatching(options as CFDictionary, &result)
        if status == errSecItemNotFound { return nil }
        if status == errSecInteractionNotAllowed {
            throw BridgeError.message("请解锁 iPhone 一次以读取原有 Key")
        }
        guard status == errSecSuccess, let item = result as? [String: Any],
              let data = item[kSecValueData as String] as? Data,
              let key = String(data: data, encoding: .utf8) else {
            throw BridgeError.message("无法读取 iPhone 钥匙串")
        }
        if item[kSecAttrAccessible as String] as? String != accessibility as String {
            let attributes = [kSecAttrAccessible as String: accessibility]
            guard SecItemUpdate(query as CFDictionary, attributes as CFDictionary) == errSecSuccess else {
                throw BridgeError.message("未能更新 Key 的锁屏访问权限")
            }
        }
        return key
    }

    static func save(_ key: String) throws {
        let attributes: [String: Any] = [
            kSecValueData as String: Data(key.utf8),
            kSecAttrAccessible as String: accessibility
        ]
        var status = SecItemUpdate(query as CFDictionary, attributes as CFDictionary)
        if status == errSecItemNotFound {
            let item = query.merging(attributes) { _, value in value }
            status = SecItemAdd(item as CFDictionary, nil)
        }
        guard status == errSecSuccess else { throw BridgeError.message("无法保存到 iPhone 钥匙串") }
    }
}
