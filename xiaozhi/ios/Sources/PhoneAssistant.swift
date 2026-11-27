import AVFoundation
import CryptoKit
import Foundation
import Observation
import OSLog
import UIKit

@Observable
@MainActor
final class PhoneAssistant {
    @MainActor
    private final class Capture {
        let id: UInt32
        let speech: SpeechCapture
        let microphone: OpusMicrophone
        var work: Task<Void, Never>?
        var speakerWindow: UInt32?
        let speakerCredit = AsyncStream<UInt32>.makeStream(bufferingPolicy: .bufferingNewest(1))
        var backgroundTask = UIBackgroundTaskIdentifier.invalid

        init(id: UInt32, allowModelDownload: Bool) throws {
            self.id = id
            microphone = try OpusMicrophone()
            speech = SpeechCapture(allowModelDownload: allowModelDownload)
        }
    }

    let link = BadgeBLE()
    @ObservationIgnored private lazy var usageConsole: PhoneUsageConsole = {
        let console = PhoneUsageConsole()
        console.onChange = { [weak self] in self?.refreshUsage() }
        return console
    }()
    var console: PhoneUsageConsole { usageConsole }
    private let voice = PhoneVoice()
    private let logger = Logger(subsystem: "com.local.xiaozhi.iphone", category: "BadgeVoice")
    private(set) var voices = PhoneVoice.availableVoices()
    private(set) var selectedVoice = UserDefaults.standard.string(forKey: "reply.voice") ?? "" {
        didSet { UserDefaults.standard.set(selectedVoice, forKey: "reply.voice") }
    }
    var replySpeed = PhoneVoice.Speed(rawValue: UserDefaults.standard.string(forKey: "reply.speed") ?? "") ?? .natural {
        didSet { UserDefaults.standard.set(replySpeed.rawValue, forKey: "reply.speed") }
    }
    private(set) var voiceStatus: String?
    private(set) var status = "按住板子的 PWR 键或笑脸说话"
    private(set) var keyStatus = "请填写 DeepSeek API Key"
    private(set) var speechStatus = "正在准备中文语音模型"
    private(set) var usageStatus = "请登录 Key 所属的 DeepSeek 账号"
    private(set) var ready = false
    private(set) var savingKey = false
    private(set) var canSaveToBoard = false
    private(set) var balance: DeepSeek.Balance?
    private(set) var usage: DeepSeekUsage?

    private var key: String?
    private var foreground = false
    private var speechReady = false
    private var speechPreparation: Task<Void, Never>?
    private var active: Capture?
    private var conversation: PhoneConversation?
    private var timer: Task<Void, Never>?
    private var balanceRefresh: Task<Void, Never>?
    private var balanceBackgroundTask = UIBackgroundTaskIdentifier.invalid
    private var usageRefresh: Task<Void, Never>?
    private var boardKeyRequest: UInt32?
    private var boardKeyTimeout: Task<Void, Never>?

    init() {
        loadKey()
        link.onConnection = { [weak self] connected in self?.connectionChanged(connected) }
        link.onHeartbeat = { [weak self] in self?.updateReadiness() }
        link.onScreenChange = { [weak self] on in self?.boardScreenChanged(on) }
        link.onFrame = { [weak self] frame in self?.receive(frame) }
        link.start()
    }

    private func loadKey() {
        do {
            key = try PhoneKeychain.load()
            if let fingerprint {
                keyStatus = "Key 已保存在 iPhone 钥匙串"
                do {
                    conversation = try PhoneConversation.load(fingerprint: fingerprint)
                } catch {
                    conversation = PhoneConversation(fingerprint: fingerprint)
                    logger.error("Could not restore conversation history")
                }
            }
        } catch {
            keyStatus = error.localizedDescription
        }
    }

    var hasKey: Bool { key != nil }
    var hasConversation: Bool { (conversation?.count ?? 0) > 0 }
    var canPreviewVoice: Bool { foreground && active == nil }

    func refreshVoices() {
        voices = PhoneVoice.availableVoices()
        if !selectedVoice.isEmpty && PhoneVoice.resolve(selectedVoice) == nil {
            selectedVoice = ""
            voiceStatus = "原音色当前不可用，已切回系统普通话。"
        }
    }

    func selectVoice(_ identifier: String) {
        guard selectedVoice != identifier else { return }
        guard let selected = PhoneVoice.resolve(identifier) else {
            voiceStatus = "此音色当前不可用，请检查 iPhone 上的语音下载。"
            return
        }
        selectedVoice = identifier
        voiceStatus = nil
        if canPreviewVoice { voice.preview(voice: selected, speed: replySpeed) }
    }

    func previewVoice() {
        guard canPreviewVoice else { return }
        guard let selected = currentReplyVoice() else {
            voiceStatus = "系统普通话音色当前不可用。"
            return
        }
        voice.preview(voice: selected, speed: replySpeed)
    }

    private func currentReplyVoice() -> AVSpeechSynthesisVoice? {
        if let selected = PhoneVoice.resolve(selectedVoice) { return selected }
        refreshVoices()
        return PhoneVoice.resolve(selectedVoice)
    }

    func clearConversation() {
        guard let fingerprint else { return }
        let empty = PhoneConversation(fingerprint: fingerprint)
        do {
            try empty.save()
        } catch {
            status = "未能清除对话记忆，请重试"
            return
        }
        if let active { send(["type": "cancel"], session: active.id) }
        cancelCapture()
        conversation = empty
        status = "已开始新对话"
    }

    func setForeground(_ enabled: Bool) {
        guard foreground != enabled else { return }
        foreground = enabled
        link.setForeground(enabled)
        timer?.cancel()
        timer = nil
        if enabled {
            refreshVoices()
            if !hasKey { loadKey() }
            prepareSpeech()
            updateReadiness()
            if UserDefaults.standard.bool(forKey: "deepseek.consoleEnabled") { console.load() }
            refreshDashboard()
            timer = Task { [weak self] in
                while !Task.isCancelled {
                    try? await Task.sleep(for: .seconds(60))
                    guard let self, !Task.isCancelled else { return }
                    guard self.link.screenOn else { continue }
                    self.syncClock()
                    self.refreshDashboard()
                }
            }
        } else {
            voice.stopPreview()
            usageRefresh?.cancel()
            usageRefresh = nil
            if !link.screenOn { stopBalanceRefresh() }
        }
    }

    func saveKey(_ entered: String) async -> Bool {
        let value = entered.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !savingKey, value.wholeMatch(of: /sk-[A-Za-z0-9_-]{12,152}/) != nil else {
            keyStatus = "请检查 DeepSeek API Key 格式"
            return false
        }
        savingKey = true
        defer { savingKey = false }
        do {
            let validated = try await DeepSeek.balance(key: value)
            try PhoneKeychain.save(value)
            let changed = value != key
            if changed {
                if let active { send(["type": "cancel", "message": "DeepSeek Key 已更新"], session: active.id) }
                cancelCapture()
                usage = nil
                stopBalanceRefresh()
                usageRefresh?.cancel()
                usageRefresh = nil
            }
            key = value
            if changed, let fingerprint {
                conversation = PhoneConversation(fingerprint: fingerprint)
                saveConversation()
            }
            keyStatus = "Key 已保存在 iPhone 钥匙串"
            balance = validated
            updateReadiness()
            publishDashboard()
            refreshUsage()
            return true
        } catch {
            keyStatus = error.localizedDescription
            return false
        }
    }

    func saveKeyToBoard() {
        guard let key, boardKeyRequest == nil, link.connected else { return }
        let request = UInt32.random(in: 1...UInt32.max)
        guard send(["type": "deepseek_key", "request": UInt64(request), "key": key]) else { return }
        boardKeyRequest = request
        canSaveToBoard = false
        keyStatus = "正在保存到板子"
        boardKeyTimeout = Task { [weak self] in
            try? await Task.sleep(for: .seconds(4))
            guard let self, !Task.isCancelled, self.boardKeyRequest == request else { return }
            self.boardKeyRequest = nil
            self.canSaveToBoard = self.link.connected
            self.keyStatus = "板子未确认保存 Key"
        }
    }

    func openUsage() {
        UserDefaults.standard.set(true, forKey: "deepseek.consoleEnabled")
        console.load()
    }

    func refreshDashboard() {
        publishDashboard()
        guard let key, foreground || (link.connected && link.screenOn) else { return }
        if balanceRefresh == nil {
            balanceBackgroundTask = UIApplication.shared.beginBackgroundTask(withName: "Badge balance") { [weak self] in
                MainActor.assumeIsolated { self?.stopBalanceRefresh() }
            }
            balanceRefresh = Task { [weak self] in
                let value = try? await DeepSeek.balance(key: key)
                guard let self, !Task.isCancelled else { return }
                self.balanceRefresh = nil
                self.stopBalanceRefresh()
                guard self.key == key else { return }
                if let value { self.balance = value }
                self.publishDashboard()
            }
        }
        refreshUsage()
    }

    private func stopBalanceRefresh() {
        balanceRefresh?.cancel()
        balanceRefresh = nil
        if balanceBackgroundTask != .invalid {
            UIApplication.shared.endBackgroundTask(balanceBackgroundTask)
            balanceBackgroundTask = .invalid
        }
    }

    func refreshUsage() {
        guard foreground, let key, UserDefaults.standard.bool(forKey: "deepseek.consoleEnabled"),
              usageRefresh == nil, !console.browser.isLoading else { return }
        usageRefresh = Task { [weak self] in
            guard let self else { return }
            let result: Result<DeepSeekUsage, Error>
            do {
                result = .success(try await console.usage(at: .now, key: key))
            } catch {
                result = .failure(error)
            }
            guard !Task.isCancelled, self.key == key else { return }
            usageRefresh = nil
            switch result {
            case .success(let usage) where usage.window.isCurrent:
                self.usage = usage
                usageStatus = "官方账号用量 · \(Date.now.formatted(.dateTime.hour().minute())) 已同步"
            case .success:
                usage = nil
                usageStatus = DeepSeekUsageError.changedDay.localizedDescription
            case .failure(let error):
                usage = nil
                usageStatus = (error as? DeepSeekUsageError ?? .unavailable).localizedDescription
            }
            publishDashboard()
        }
    }

    private func connectionChanged(_ connected: Bool) {
        ready = false
        canSaveToBoard = connected && hasKey
        if connected {
            syncClock()
            prepareSpeech()
            updateReadiness()
            if link.screenOn { refreshDashboard() }
        } else {
            if active != nil { status = "板子已断开，对话结束" }
            cancelCapture()
            if !foreground { stopBalanceRefresh() }
            boardKeyTimeout?.cancel()
            if boardKeyRequest != nil { keyStatus = "蓝牙已断开，请重新保存到板子" }
            boardKeyRequest = nil
        }
    }

    private func boardScreenChanged(_ on: Bool) {
        if on {
            syncClock()
            refreshDashboard()
        } else {
            stopBalanceRefresh()
            usageRefresh?.cancel()
            usageRefresh = nil
        }
    }

    private func syncClock() {
        let now = Date()
        send(["type": "clock_sync", "unix_time": Int(now.timeIntervalSince1970),
              "utc_offset_minutes": TimeZone.autoupdatingCurrent.secondsFromGMT(for: now) / 60])
    }

    private func updateReadiness() {
        send(["type": "phone_ready", "ready": hasKey && speechReady,
              "key_fingerprint": fingerprint ?? ""])
        canSaveToBoard = link.connected && hasKey && boardKeyRequest == nil
    }

    private var fingerprint: String? {
        key.map { SHA256.hash(data: Data($0.utf8)).prefix(16).map { String(format: "%02x", $0) }.joined() }
    }

    private func publishDashboard() {
        guard active == nil, ready, link.screenOn, let fingerprint else { return }
        var dashboard: [String: Any] = ["type": "dashboard", "key_fingerprint": fingerprint]
        if let balance { dashboard["balance"] = balance.label }
        if let usage, usage.window.isCurrent {
            dashboard["usage_source"] = "deepseek_platform"
            dashboard["days"] = usage.days()
            dashboard["today_tokens"] = usage.todayTokens
            if let spend = usage.spend() { dashboard["spend"] = spend }
        }
        send(dashboard)
    }

    func prepareSpeech() {
        guard !speechReady, speechPreparation == nil, foreground || link.connected else { return }
        speechStatus = "正在准备中文语音模型"
        let allowDownload = foreground
        speechPreparation = Task { [weak self] in
            do {
                try await SpeechCapture.prepareModel(allowDownload: allowDownload)
                self?.speechReady = true
                self?.speechStatus = "中文语音就绪"
            } catch {
                self?.speechStatus = "中文语音模型准备失败"
            }
            guard let self else { return }
            self.speechPreparation = nil
            self.updateReadiness()
            if !self.speechReady, !allowDownload, self.foreground { self.prepareSpeech() }
        }
    }

    private func receive(_ frame: BadgeFrame) {
        if frame.kind == .microphone {
            guard let active, active.id == frame.session, active.work == nil else { return }
            do {
                active.speech.append(try active.microphone.decode(frame.payload))
            } catch {
                fail(error.localizedDescription, session: frame.session)
            }
            return
        }
        guard frame.kind == .json, let message = frame.json, let type = message["type"] as? String else { return }
        switch type {
        case "phone_ready_result" where frame.session == 0:
            let wasReady = ready
            ready = message["ready"] as? Bool == true
            if ready && !wasReady { publishDashboard() }
            if message["board_key_matches"] as? Bool == false, hasKey {
                keyStatus = "当前 Key 与板载 Key 不同，更新板载 Key 后可同步用量"
            }
        case "deepseek_key_result" where frame.session == 0:
            guard let request = boardKeyRequest, (message["request"] as? NSNumber)?.uint32Value == request else { return }
            boardKeyRequest = nil
            boardKeyTimeout?.cancel()
            keyStatus = message["ok"] as? Bool == true ? "板载 Key 已保存" : "板子未能保存 Key"
            updateReadiness()
        case "capture" where frame.session != 0 && message["mode"] as? String == "assistant":
            begin(frame.session)
        case "capture_end" where active?.id == frame.session:
            guard let active, active.work == nil else { return }
            active.work = Task { [weak self, weak active] in
                guard let self, let active else { return }
                await self.finish(active)
            }
        case "speaker_ready" where active?.id == frame.session:
            let window = (message["window"] as? NSNumber)?.uint32Value ?? 0
            active?.speakerWindow = (4...20).contains(window) ? window : 0
        case "speaker_credit" where active?.id == frame.session:
            if let limit = (message["limit"] as? NSNumber)?.uint32Value {
                active?.speakerCredit.continuation.yield(limit)
            }
        case "abort" where active?.id == frame.session:
            status = "对话已结束"
            cancelCapture()
        default:
            break
        }
    }

    private func begin(_ session: UInt32) {
        guard active?.id != session else { return }
        voice.stopPreview()
        cancelCapture()
        guard hasKey else {
            fail("请在 iPhone 小智中保存 DeepSeek Key", session: session)
            return
        }
        do {
            let capture = try Capture(id: session, allowModelDownload: foreground)
            active = capture
            capture.backgroundTask = UIApplication.shared.beginBackgroundTask(withName: "Badge voice") { [weak self, weak capture] in
                MainActor.assumeIsolated {
                    guard let self, let capture, self.active === capture else { return }
                    self.logger.notice("Voice execution time expired")
                    self.fail("iPhone 处理超时，请再试一次", session: capture.id)
                }
            }
            logger.info("Voice capture started, foreground: \(self.foreground, privacy: .public)")
            status = "小智聆听中"
        } catch {
            fail(error.localizedDescription, session: session)
        }
    }

    private func finish(_ capture: Capture) async {
        do {
            let text = try await capture.speech.finish()
            try Task.checkCancellation()
            guard active === capture, let key, let conversation else { return }
            guard !text.isEmpty else { throw BridgeError.message("没有听清") }
            logger.info("Speech recognized")
            let question = ChatMessage(role: "user", content: text)
            status = "小智思考中"
            send(["type": "stt", "text": Self.limit(text)], session: capture.id)
            logger.info("Requesting reply with \(conversation.count, privacy: .public) earlier turns")
            let result = try await DeepSeek.complete(conversation.messages(answering: question), key: key)
            try Task.checkCancellation()
            guard active === capture else { return }
            guard let content = result.choices.first?.message.content.trimmingCharacters(in: .whitespacesAndNewlines),
                  !content.isEmpty else {
                throw BridgeError.message("DeepSeek 没有返回内容")
            }
            self.conversation?.append(question: question, reply: ChatMessage(role: "assistant", content: content))
            saveConversation()
            try await play(content, for: capture)
            status = "小智已回复"
            logger.info("Voice reply sent to badge")
        } catch {
            if case VoiceError.speechUnavailable = error {
                speechReady = false
                speechStatus = "中文语音模型准备失败"
                updateReadiness()
            }
            if active === capture, !Task.isCancelled { fail(error.localizedDescription, session: capture.id) }
        }
        if active === capture {
            active = nil
            endBackgroundTask(for: capture)
            if link.screenOn { refreshDashboard() }
        }
    }

    private func saveConversation() {
        do {
            try conversation?.save()
        } catch {
            logger.error("Could not save conversation history")
        }
    }

    private func play(_ reply: String, for capture: Capture) async throws {
        guard let selected = currentReplyVoice() else { throw VoiceError.synthesis }
        var audio = try voice.packets(for: reply, voice: selected, speed: replySpeed).makeAsyncIterator()
        var startup = [Data]()
        for _ in 0..<12 {
            guard let packet = try await audio.next() else { break }
            startup.append(packet)
        }
        guard !startup.isEmpty else { throw VoiceError.synthesis }
        try Task.checkCancellation()
        guard send(["type": "tts", "state": "start", "buffered": true], session: capture.id) else {
            throw BridgeError.message("板子已断开")
        }
        for _ in 0..<80 {
            if capture.speakerWindow != nil { break }
            try await Task.sleep(for: .milliseconds(20))
        }
        guard var creditLimit = capture.speakerWindow else {
            throw BridgeError.message("板子扬声器未就绪")
        }
        let buffered = creditLimit > 0
        status = "小智回复中"
        let firstBatch = min(startup.count, buffered ? Int(creditLimit) : 3)
        guard link.sendSpeaker(startup.prefix(firstBatch), session: capture.id) else {
            throw BridgeError.message("板子已断开")
        }
        // Send the caption after the initial audio to keep large text writes out of its path.
        send(["type": "tts", "state": "sentence_start", "text": Self.limit(reply)], session: capture.id)
        var staged = startup.dropFirst(firstBatch).makeIterator()
        var credits = capture.speakerCredit.stream.makeAsyncIterator()
        let clock = ContinuousClock()
        let lead = Duration.milliseconds(120)
        var nextSend = clock.now + .milliseconds(firstBatch * 60) - lead
        var sent = UInt32(firstBatch)
        while true {
            let payload: Data
            if let packet = staged.next() {
                payload = packet
            } else if let packet = try await audio.next() {
                payload = packet
            } else {
                break
            }
            if buffered {
                while sent >= creditLimit {
                    guard let limit = await credits.next() else { throw CancellationError() }
                    creditLimit = max(creditLimit, limit)
                }
            } else {
                nextSend = max(nextSend, clock.now - lead)
                try await clock.sleep(until: nextSend)
                nextSend += .milliseconds(60)
            }
            try Task.checkCancellation()
            guard link.send(BadgeFrame(kind: .speaker, session: capture.id, payload: payload)) else {
                throw BridgeError.message("板子已断开")
            }
            sent += 1
        }
        guard send(["type": "tts", "state": "stop"], session: capture.id) else {
            throw BridgeError.message("板子已断开")
        }
        try await link.waitForWrites()
    }

    private func fail(_ message: String, session: UInt32) {
        status = message
        send(["type": "cancel", "message": message], session: session)
        cancelCapture()
    }

    private func cancelCapture() {
        guard let active else { return }
        self.active = nil
        active.work?.cancel()
        active.speakerCredit.continuation.finish()
        active.speech.cancel()
        voice.stop()
        endBackgroundTask(for: active)
    }

    private func endBackgroundTask(for capture: Capture) {
        if capture.backgroundTask != .invalid {
            UIApplication.shared.endBackgroundTask(capture.backgroundTask)
            capture.backgroundTask = .invalid
        }
    }

    @discardableResult
    private func send(_ message: [String: Any], session: UInt32 = 0) -> Bool {
        guard let frame = BadgeFrame.control(message, session: session) else { return false }
        return link.send(frame)
    }

    private static func limit(_ text: String) -> String {
        var bytes = 0
        return String(text.prefix { character in
            bytes += String(character).utf8.count
            return bytes <= 1000
        })
    }
}
