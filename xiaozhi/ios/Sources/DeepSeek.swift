import Foundation

struct ChatMessage: Codable, Sendable {
    let role: String
    let content: String
}

enum DeepSeek {
    static let assistant = ChatMessage(role: "system", content: """
        你是小智。像面对面聊天一样，用用户所用的语言简洁回答，默认用简体中文。\
        通常用两三句完整的话，用逗号和句号把意思说清楚。需要分点时，用口语自然串起。\
        除非用户要求输出特定格式，否则使用纯文本，避免标题、项目符号、Markdown 和频繁换行。
        """)

    struct Completion: Decodable {
        struct Choice: Decodable {
            let message: ChatMessage
        }

        let choices: [Choice]
    }

    struct Balance: Decodable {
        let currency: String
        let total_balance: String

        var label: String { (currency == "CNY" ? "¥" : "$") + total_balance }
    }

    private struct BalanceResponse: Decodable {
        let balance_infos: [Balance]
    }

    static func complete(_ messages: [ChatMessage], key: String) async throws -> Completion {
        let turns = messages.map { ["role": $0.role, "content": $0.content] }
        let body: [String: Any] = [
            "model": "deepseek-flash",
            "messages": turns,
            "thinking": ["type": "disabled"],
            "stream": false,
            "max_tokens": 320
        ]
        return try await request("chat/completions", key: key,
                                 body: JSONSerialization.data(withJSONObject: body))
    }

    static func balance(key: String) async throws -> Balance {
        let response: BalanceResponse = try await request("user/balance", key: key)
        guard let balance = response.balance_infos.first(where: { $0.currency == "CNY" })
            ?? response.balance_infos.first(where: { $0.currency == "USD" }),
            balance.total_balance.wholeMatch(of: /-?[0-9]+(\.[0-9]+)?/) != nil
        else { throw BridgeError.message("DeepSeek 没有返回余额") }
        return balance
    }

    private static func request<Response: Decodable>(_ path: String, key: String,
                                                       body: Data? = nil) async throws -> Response {
        var request = URLRequest(url: URL(string: "https://api.deepseek.com/\(path)")!,
                                 timeoutInterval: 30)
        request.setValue("Bearer \(key)", forHTTPHeaderField: "Authorization")
        if let body {
            request.httpMethod = "POST"
            request.httpBody = body
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        }

        let (data, response) = try await URLSession.shared.data(for: request)
        switch (response as? HTTPURLResponse)?.statusCode {
        case 200:
            return try JSONDecoder().decode(Response.self, from: data)
        case 401:
            throw BridgeError.message("DeepSeek Key 无效")
        case 402:
            throw BridgeError.message("DeepSeek 余额不足")
        case let status?:
            throw BridgeError.message("DeepSeek 请求失败（\(status)）")
        case nil:
            throw BridgeError.message("DeepSeek 无响应")
        }
    }
}
