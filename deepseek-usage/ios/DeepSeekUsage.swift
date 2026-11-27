import Foundation

enum DeepSeekUsageError: LocalizedError {
    case signIn, accountMismatch, unavailable, invalidData, changedDay

    var errorDescription: String? {
        switch self {
        case .signIn: "请登录 DeepSeek 开放平台"
        case .accountMismatch: "在登录账号中无法确认当前 API Key"
        case .unavailable: "DeepSeek 官方用量暂不可用"
        case .invalidData: "无法核对 DeepSeek 官方用量"
        case .changedDay: "正在更新新一天的用量"
        }
    }
}

struct DeepSeekUsage {
    private static let maxTokenCount: Int64 = 9_007_199_254_740_991

    struct Window: Equatable {
        static let daySeconds: Int64 = 86_400
        let start: Int64
        let end: Int64
        let offset: Int

        init(now: Date, offset: Int) {
            self.offset = offset
            var calendar = Calendar(identifier: .gregorian)
            calendar.timeZone = TimeZone(secondsFromGMT: offset)!
            let today = Int64(calendar.startOfDay(for: now).timeIntervalSince1970)
            start = today - 6 * Self.daySeconds
            end = today + Self.daySeconds
        }

        var dayStart: Int64 { end - Self.daySeconds }
        var requestOffset: Int64 { Int64((offset % 3600 + 3600) % 3600) }
        var requestEnd: Int64 { end + requestOffset }
        var isCurrent: Bool { self == Self(now: .now, offset: offset) }

        func index(for timestamp: Int64, since first: Int64, bucket: Int64) throws -> Int {
            guard timestamp >= first, timestamp < requestEnd, (timestamp - first) % bucket == 0 else {
                throw DeepSeekUsageError.invalidData
            }
            return Int((timestamp - first) / Self.daySeconds)
        }

        func label(for index: Int) -> String {
            var calendar = Calendar(identifier: .gregorian)
            calendar.timeZone = TimeZone(secondsFromGMT: offset)!
            let date = Date(timeIntervalSince1970: Double(start + Int64(index) * Self.daySeconds))
            let parts = calendar.dateComponents([.month, .day], from: date)
            return String(format: "%02d/%02d", parts.month!, parts.day!)
        }
    }

    private struct Envelope<Payload: Decodable>: Decodable {
        struct Body: Decodable {
            let biz_code: Int
            let biz_data: Payload?
        }

        let code: Int
        let data: Body?

        func payload() throws -> Payload {
            if [40002, 40003].contains(code) || data.map({ [40002, 40003].contains($0.biz_code) }) == true {
                throw DeepSeekUsageError.signIn
            }
            guard code == 0, data?.biz_code == 0, let result = data?.biz_data else {
                throw DeepSeekUsageError.invalidData
            }
            return result
        }
    }

    private struct Keys: Decodable {
        struct Entry: Decodable {
            let sensitive_id: String?
        }

        let api_keys: [Entry]
    }

    private struct Series<Bucket: Decodable>: Decodable {
        let buckets: [Bucket]
    }

    private struct TokenBucket: Decodable {
        struct Counters: Decodable {
            let cacheHit: Int64
            let cacheMiss: Int64
            let response: Int64

            enum CodingKeys: String, CodingKey {
                case cacheHit = "PROMPT_CACHE_HIT_TOKEN"
                case cacheMiss = "PROMPT_CACHE_MISS_TOKEN"
                case response = "RESPONSE_TOKEN"
            }
        }

        let time: Int64
        let usage: Counters

        func total() throws -> Int64 {
            let parts = [usage.cacheHit, usage.cacheMiss, usage.response]
            guard parts.allSatisfy({ (0...maxTokenCount).contains($0) }) else {
                throw DeepSeekUsageError.invalidData
            }
            return parts.reduce(0, +)
        }
    }

    private struct Amounts: Decodable {
        let start: Int64
        let end: Int64
        let bucket: Int64
        let series: [Series<TokenBucket>]
    }

    private enum Currency: String, Decodable {
        case CNY, USD
    }

    private struct CostBucket: Decodable {
        let time: Int64
        let cost: Decimal

        init(from decoder: Decoder) throws {
            let container = try decoder.container(keyedBy: CodingKeys.self)
            time = try container.decode(Int64.self, forKey: .time)
            if let text = try? container.decode(String.self, forKey: .cost) {
                guard text.wholeMatch(of: /[+-]?[0-9]+(\.[0-9]+)?([eE][+-]?[0-9]+)?/) != nil,
                      let value = Decimal(string: text, locale: Locale(identifier: "en_US_POSIX")) else {
                    throw DeepSeekUsageError.invalidData
                }
                cost = value
            } else {
                cost = try container.decode(Decimal.self, forKey: .cost)
            }
            guard cost.isFinite else { throw DeepSeekUsageError.invalidData }
        }

        private enum CodingKeys: CodingKey {
            case time, cost
        }
    }

    private struct Costs: Decodable {
        struct Wallet: Decodable {
            let currency: Currency
            let series: [Series<CostBucket>]
            let function_series: [Series<CostBucket>]
        }

        let start: Int64
        let end: Int64
        let bucket: Int64
        let data: [Wallet]
    }

    let window: Window
    let tokens: [Int64]
    let todayTokens: Int64
    private let todayCosts: [Currency: Decimal]

    static func decode(keys: Data, week: Data, today: Data, costs: Data, key: String, window: Window) throws -> Self {
        let decoder = JSONDecoder()
        let keys = try decoder.decode(Envelope<Keys>.self, from: keys).payload()
        let matches = keys.api_keys.compactMap(\.sensitive_id).filter { Self.matches($0, key: key) }
        guard matches.count == 1 else {
            throw DeepSeekUsageError.accountMismatch
        }
        let week = try decoder.decode(Envelope<Amounts>.self, from: week).payload()
        let today = try decoder.decode(Envelope<Amounts>.self, from: today).payload()
        let costs = try decoder.decode(Envelope<Costs>.self, from: costs).payload()
        let todayStart = window.dayStart + window.requestOffset
        guard costs.start == todayStart, costs.end == window.requestEnd, costs.bucket == 3600 else {
            throw DeepSeekUsageError.invalidData
        }
        let tokens = try readTokens(week, window: window, dayCount: 7)
        let todayTokens = try readTokens(today, window: window, dayCount: 1)[0]

        var todayCosts: [Currency: Decimal] = [:]
        for wallet in costs.data {
            guard todayCosts[wallet.currency] == nil else { throw DeepSeekUsageError.invalidData }
            var total = Decimal.zero
            for series in wallet.series + wallet.function_series {
                for bucket in series.buckets {
                    _ = try window.index(for: bucket.time, since: todayStart, bucket: costs.bucket)
                    var cost = bucket.cost
                    var sum = Decimal.zero
                    guard NSDecimalAdd(&sum, &total, &cost, .plain) == .noError else {
                        throw DeepSeekUsageError.invalidData
                    }
                    total = sum
                }
            }
            todayCosts[wallet.currency] = total
        }
        return Self(window: window, tokens: tokens, todayTokens: todayTokens, todayCosts: todayCosts)
    }

    private static func readTokens(_ amounts: Amounts, window: Window, dayCount: Int) throws -> [Int64] {
        let start = window.requestEnd - Int64(dayCount) * Window.daySeconds
        let bucket: Int64 = dayCount == 1 ? 3600 : Window.daySeconds
        guard amounts.start == start, amounts.end == window.requestEnd, amounts.bucket == bucket else {
            throw DeepSeekUsageError.invalidData
        }
        var tokens = [Int64](repeating: 0, count: dayCount)
        for series in amounts.series {
            for entry in series.buckets {
                let index = try window.index(for: entry.time, since: start, bucket: bucket)
                let sum = tokens[index] + (try entry.total())
                guard sum <= maxTokenCount else { throw DeepSeekUsageError.invalidData }
                tokens[index] = sum
            }
        }
        return tokens
    }

    func days() -> [[String: Any]] {
        tokens.enumerated().map { ["date": window.label(for: $0.offset), "tokens": $0.element] }
    }

    func spend() -> [String: Any]? {
        let labels = [Currency.USD, .CNY].compactMap { currency in
            todayCosts[currency].map { Self.costLabel($0, currency: currency) }
        }
        guard !labels.isEmpty else { return nil }
        var result: [String: Any] = ["text": labels.joined(separator: " / ")]
        if let cny = todayCosts[.CNY] {
            var scaled = min(max(cny, 0), 100) * 100
            var steps = Decimal.zero
            NSDecimalRound(&steps, &scaled, 0, .down)
            result["progress"] = NSDecimalNumber(decimal: steps).intValue
            result["level"] = cny < 50 ? 0 : cny <= 100 ? 1 : 2
        }
        return result
    }

    private static func costLabel(_ amount: Decimal, currency: Currency) -> String {
        let absolute = abs(amount)
        var rounded = Decimal.zero
        let cent = Decimal(1) / 100
        if absolute > 0 && absolute < cent {
            rounded = cent
        } else {
            var value = absolute
            NSDecimalRound(&rounded, &value, 2, amount < 0 ? .plain : .down)
        }
        let number = rounded.formatted(.number.locale(Locale(identifier: "en_US"))
            .grouping(.automatic).precision(.fractionLength(2)))
        let prefix = amount < 0 ? "-" : amount > 0 && amount < rounded ? "<" : ""
        return currency == .CNY ? "\(prefix)\(number)元" : "\(prefix)$\(number)"
    }

    private static func matches(_ masked: String, key: String) -> Bool {
        let masked = masked.trimmingCharacters(in: .whitespacesAndNewlines)
        if masked == key { return true }
        guard let match = masked.wholeMatch(of: /(sk-[A-Za-z0-9_-]*)[*….•]+([A-Za-z0-9_-]*)/),
              match.1.count + match.2.count >= 7,
              match.1.count + match.2.count < key.count else { return false }
        return key.hasPrefix(match.1) && key.hasSuffix(match.2)
    }
}
