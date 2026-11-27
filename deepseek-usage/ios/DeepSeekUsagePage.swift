import Foundation
import WebKit

@MainActor
enum DeepSeekUsagePage {
    static let portal = URL(string: "https://platform.deepseek.com/usage")!

    static func usage(in browser: WKWebView, at time: Date, key: String) async throws -> DeepSeekUsage {
        guard browser.url?.scheme == "https", browser.url?.host == Self.portal.host else {
            throw DeepSeekUsageError.unavailable
        }
        let result = try await browser.callAsyncJavaScript(
            """
            if (location.origin !== "https://platform.deepseek.com") return null;
            function stored(name) {
                try { return JSON.parse(localStorage.getItem(name)); }
                catch { return null; }
            }
            const token = stored("userToken")?.value;
            if (typeof token !== "string" || !token) return null;
            const userID = stored("__appKit_userInfo")?.value?.id;
            const choice = userID == null ? null : stored("deepseek.platform.usage.boardPreference.v1." +
                                                          encodeURIComponent(userID));
            const chosen = choice?.version === 1 ? choice.tzSec : null;
            const offset = Number.isInteger(chosen) && chosen % 900 === 0 && chosen >= -43200 && chosen <= 50400
                ? chosen : -60 * new Date(timestamp * 1000).getTimezoneOffset();
            const tz = Math.floor(offset / 3600) * 3600;
            const today = Math.floor((timestamp + offset) / 86400) * 86400 - tz;
            const todayQuery = `start=${today}&end=${today + 86400}&tz=${tz}`;
            const weekQuery = `start=${today - 6 * 86400}&end=${today + 86400}&tz=${tz}`;
            const headers = {"Authorization": `Bearer ${token}`, "Accept": "application/json"};
            const replies = await Promise.all([
                "/api/v0/users/get_api_keys",
                "/api/v0/usage/by_api_key/amount?" + weekQuery,
                "/api/v0/usage/by_api_key/amount?" + todayQuery,
                "/api/v0/usage/by_api_key/cost?" + todayQuery
            ].map(async path => {
                const response = await fetch(path, {
                    headers, cache: "no-store", redirect: "error", signal: AbortSignal.timeout(12000)
                });
                return {status: response.status, body: response.ok ? await response.text() : null};
            }));
            return token === stored("userToken")?.value ? JSON.stringify({offset, replies}) : null;
            """,
            arguments: ["timestamp": time.timeIntervalSince1970], in: nil, contentWorld: WKContentWorld.world(name: "XiaozhiUsage")
        )
        guard let raw = result as? String else { throw DeepSeekUsageError.signIn }
        struct Reply: Decodable {
            let status: Int
            let body: String?
        }
        struct Response: Decodable {
            let offset: Int
            let replies: [Reply]
        }
        let response = try JSONDecoder().decode(Response.self, from: Data(raw.utf8))
        if response.replies.contains(where: { $0.status == 401 }) { throw DeepSeekUsageError.signIn }
        let bodies = response.replies.compactMap(\.body)
        guard response.replies.count == 4, response.replies.allSatisfy({ $0.status == 200 }), bodies.count == 4,
              (-43200...50400).contains(response.offset) else {
            throw DeepSeekUsageError.unavailable
        }
        let window = DeepSeekUsage.Window(now: time, offset: response.offset)
        do {
            return try DeepSeekUsage.decode(keys: Data(bodies[0].utf8), week: Data(bodies[1].utf8),
                                           today: Data(bodies[2].utf8), costs: Data(bodies[3].utf8),
                                           key: key, window: window)
        } catch is DecodingError {
            throw DeepSeekUsageError.invalidData
        }
    }
}
