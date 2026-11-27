import Foundation

struct PhoneConversation: Codable {
    private struct Turn: Codable {
        let question: ChatMessage
        let reply: ChatMessage

        var size: Int { question.content.utf8.count + reply.content.utf8.count }
    }

    static let assistant = ChatMessage(role: "system", content: """
        你是小智，一个用语音交流的助理。结合最近的对话理解追问、省略和代词，直接接着用户的话回答。\
        用户转话题时按当前问题回答。用户问前面说过什么时，只引用实际聊过的内容。\
        用用户的语言，默认简体中文。先说重点，通常两三句完整的口语短句，用标点自然停顿。\
        需要展开时再详细说。除非用户指定格式，避免标题、Markdown、项目符号和套话。
        """)

    private static let location = URL.applicationSupportDirectory
        .appending(path: "Conversation", directoryHint: .isDirectory)
        .appending(path: "recent.json", directoryHint: .notDirectory)
    private static let turnLimit = 20
    private static let sizeLimit = 24_000

    private let fingerprint: String
    private var turns: [Turn] = []

    init(fingerprint: String) {
        self.fingerprint = fingerprint
    }

    var count: Int { turns.count }

    func messages(answering question: ChatMessage) -> [ChatMessage] {
        [Self.assistant] + turns.flatMap { [$0.question, $0.reply] } + [question]
    }

    mutating func append(question: ChatMessage, reply: ChatMessage) {
        turns.append(Turn(question: question, reply: reply))
        trim()
    }

    static func load(fingerprint: String, from location: URL = Self.location) throws -> Self {
        let data: Data
        do {
            data = try Data(contentsOf: location)
        } catch let error as CocoaError where error.code == .fileReadNoSuchFile {
            return Self(fingerprint: fingerprint)
        }
        var result = try JSONDecoder().decode(Self.self, from: data)
        guard result.fingerprint == fingerprint else { return Self(fingerprint: fingerprint) }
        result.trim()
        return result
    }

    func save(to location: URL = Self.location) throws {
        var folder = location.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        var attributes = URLResourceValues()
        attributes.isExcludedFromBackup = true
        try folder.setResourceValues(attributes)
        try JSONEncoder().encode(self).write(to: location, options: [
            .atomic, .completeFileProtectionUntilFirstUserAuthentication
        ])
    }

    private mutating func trim() {
        if turns.count > Self.turnLimit { turns.removeFirst(turns.count - Self.turnLimit) }
        var bytes = turns.reduce(0) { $0 + $1.size }
        while bytes > Self.sizeLimit {
            bytes -= turns.removeFirst().size
        }
    }
}
