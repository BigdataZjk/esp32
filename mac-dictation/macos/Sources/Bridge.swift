import AppKit
@preconcurrency import ApplicationServices
import Foundation
import OSLog

@MainActor
final class Bridge: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private enum Mode: String {
        case assistant, dictation
    }

    private enum Link: String {
        case usb, wifi
    }

    private final class Capture {
        let id: UInt32
        let mode: Mode
        let link: Link
        let microphone: OpusMicrophone
        let speech: SpeechCapture
        let field: FocusedInput?
        let start: TimeInterval
        var firstAudio: TimeInterval?
        var lastAudio: TimeInterval?
        var lastSpeech: TimeInterval?
        var stopRequested = false
        var holdToTalk = false
        var ended = false
        var speakerReady = false
        var silence = SilenceDetector()
        var watchdog: Task<Void, Never>?
        var work: Task<Void, Never>?

        init(id: UInt32, mode: Mode, link: Link, speech: SpeechCapture, field: FocusedInput?,
             start: TimeInterval) throws {
            self.id = id
            self.mode = mode
            self.link = link
            self.speech = speech
            self.field = field
            self.start = start
            microphone = try OpusMicrophone()
        }
    }

    private let usb = USBLink()
    private let wifi = WiFiLink()
    private let dictationLog = Logger(subsystem: "com.local.xiaozhi.macbridge", category: "dictation")
    private let clockLog = Logger(subsystem: "com.local.xiaozhi.macbridge", category: "clock")
    private var statusItem: NSStatusItem!
    private let linkStatus = NSMenuItem(title: "等待连接板子", action: nil, keyEquivalent: "")
    private let accessibilityItem = NSMenuItem(title: "", action: nil, keyEquivalent: "")
    private var warmedSpeech: SpeechCapture?
    private var active: Capture?
    private lazy var credentials = CredentialStore(
        legacyDevice: UserDefaults.standard.string(forKey: "badge.device"))
    private var credentialsLoad: Task<Void, Never>?
    private var maintenanceTimer: Task<Void, Never>?
    private var deviceName: String?
    private var usbPairing: Task<Void, Never>?
    private var pendingPair: (device: String, key: Data)?
    private var nextWiFiAddressCheck: TimeInterval = 0

    func applicationDidFinishLaunching(_ notification: Notification) {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        let menu = NSMenu()
        statusItem.button?.title = "ESP32 听写"
        menu.delegate = self
        accessibilityItem.action = #selector(enableAccessibility)
        accessibilityItem.target = self
        menu.addItem(accessibilityItem)
        updateAccessibilityStatus(AXIsProcessTrusted())
        linkStatus.action = #selector(showWiFiConnection)
        linkStatus.target = self
        menu.addItem(linkStatus)
        updateLinkStatus()
        menu.addItem(.separator())
        menu.addItem(withTitle: "退出\(statusItem.button?.title ?? "")", action: #selector(NSApplication.terminate(_:)),
                     keyEquivalent: "q")
        statusItem.menu = menu

        dictationLog.notice("Mac 辅助功能授权 · \(AXIsProcessTrusted() ? "已授权" : "待授权", privacy: .public)")
        prepareSpeech()
        usb.onConnection = { [weak self] online in self?.connectionChanged(online, link: .usb) }
        usb.onFrame = { [weak self] frame in self?.receive(frame, link: .usb) }
        usb.onHello = { [weak self] message, newConnection in
            self?.receiveUSBHello(message, newConnection: newConnection)
        }
        wifi.onConnection = { [weak self] online in self?.connectionChanged(online, link: .wifi) }
        wifi.onFrame = { [weak self] frame in self?.receive(frame, link: .wifi) }
        usb.start()
        loadSavedCredentials()
        maintenanceTimer = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(60))
                guard let self, !Task.isCancelled else { return }
                if self.usb.connected || self.wifi.connected {
                    self.syncClock(to: self.wifi.connected ? .wifi : .usb)
                }
            }
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        maintenanceTimer?.cancel()
        credentialsLoad?.cancel()
        usbPairing?.cancel()
        discardCapture()
        warmedSpeech?.cancel()
        usb.stop()
        wifi.stop()
    }

    private func loadSavedCredentials() {
        let device = UserDefaults.standard.string(forKey: "badge.device")
        let credentials = self.credentials
        deviceName = device
        credentialsLoad = Task { [weak self] in
            do {
                let saved = try await credentials.load()
                guard let self, !Task.isCancelled else { return }
                if let device, self.deviceName == device, let pairing = saved.wifi[device] {
                    self.wifi.start(device: device, key: pairing)
                    self.updateLinkStatus()
                }
            } catch {
                guard !Task.isCancelled else { return }
                self?.reportConnectionError(error.localizedDescription)
            }
        }
    }


    func menuNeedsUpdate(_ menu: NSMenu) {
        updateAccessibilityStatus(AXIsProcessTrusted())
    }

    private func updateAccessibilityStatus(_ authorized: Bool) {
        accessibilityItem.title = authorized ? "Mac 听写授权 · 已授权" : "Mac 听写授权 · 待授权"
    }

    @objc private func enableAccessibility() {
        let key = kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String
        let authorized = AXIsProcessTrustedWithOptions([key: true] as CFDictionary)
        updateAccessibilityStatus(authorized)
    }


    @objc private func showWiFiConnection() {
        let alert = NSAlert()
        if wifi.connected {
            alert.messageText = "无线听写已连接"
            alert.informativeText = "板子已通过 Wi-Fi 连到这台 Mac。点进要输入的文本框，短按板子的 BOOT 键后即可说话。"
        } else {
            alert.messageText = usb.connected ? "USB 听写已连接" : "无线听写暂未连接"
            let instructions = "在板子的「设置 → Wi-Fi」里选网络，让板子和 Mac 连到同一个可互访的局域网。唤醒板子后，助手会自动查找并连接。"
            if hasWiFiPairing {
                alert.informativeText = instructions
            } else if usb.connected {
                alert.informativeText = "首次无线配对正在通过 USB 建立。\n\n" + instructions
            } else {
                alert.informativeText = "首次使用请用数据线连接板子一次，助手会自动配对。\n\n" + instructions
            }
        }
        alert.addButton(withTitle: "关闭")
        NSApp.activate()
        alert.runModal()
    }


    private func receiveUSBHello(_ message: [String: Any], newConnection: Bool) {
        if newConnection {
            pairUsingUSB(message)
            nextWiFiAddressCheck = 0
        }
        guard let deviceName, message["device"] as? String == deviceName,
              message["wifi_connected"] as? Bool == true, !wifi.connected else { return }
        let now = ProcessInfo.processInfo.systemUptime
        if now >= nextWiFiAddressCheck, usb.send(["type": "wifi_status"]) {
            nextWiFiAddressCheck = now + 3
        }
    }

    private func pairUsingUSB(_ message: [String: Any]) {
        guard let name = message["device"] as? String, name.hasPrefix("Xiaozhi-"),
              name.utf8.count == 20, name.dropFirst(8).allSatisfy(\.isHexDigit) else { return }
        deviceName = name
        if let secret = wifi.pairingKey(for: name) {
            sendWiFiPairing(secret, device: name)
            return
        }
        let credentials = self.credentials
        usbPairing?.cancel()
        usbPairing = Task { [weak self] in
            do {
                let secret = try await credentials.pairingKey(for: name)
                guard let self, !Task.isCancelled else { return }
                self.sendWiFiPairing(secret, device: name)
            } catch {
                guard !Task.isCancelled else { return }
                self?.reportConnectionError(error.localizedDescription)
            }
        }
    }

    private func sendWiFiPairing(_ key: Data, device: String) {
        let hex = key.map { String(format: "%02x", $0) }.joined()
        if usb.send(["type": "wifi_pair", "psk": hex]) {
            pendingPair = (device, key)
        }
    }


    private func prepareSpeech() {
        guard warmedSpeech == nil else { return }
        warmedSpeech = SpeechCapture()
    }

    private func connectionChanged(_ online: Bool, link: Link) {
        updateLinkStatus()
        if online {
            syncClock(to: link)
        } else {
            if link == .usb {
                usbPairing?.cancel()
                pendingPair = nil
            }
            if let active, active.link == link {
                discardCapture(message: active.mode == .dictation ? "设备已断开，听写已结束" : nil)
            }
        }
    }

    private var hasWiFiPairing: Bool {
        guard let deviceName else { return false }
        return wifi.pairingKey(for: deviceName) != nil
    }

    private func updateLinkStatus() {
        if wifi.connected {
            linkStatus.title = "听写连接 · Wi-Fi 已连接"
        } else if usb.connected {
            linkStatus.title = "听写连接 · USB 已连接"
        } else {
            linkStatus.title = "听写连接 · 待连接"
        }
    }

    private func reportConnectionError(_ message: String) {
        dictationLog.error("听写连接失败 · \(message, privacy: .private)")
    }

    private func syncClock(to link: Link) {
        let now = Date()
        send(["type": "clock_sync", "unix_time": Int(now.timeIntervalSince1970),
              "utc_offset_minutes": TimeZone.autoupdatingCurrent.secondsFromGMT(for: now) / 60], link: link)
    }

    private func receive(_ frame: BadgeFrame, link: Link) {
        if frame.kind == .microphone {
            receiveAudio(frame, link: link)
            return
        }
        guard frame.kind == .json, let message = frame.json, let type = message["type"] as? String
        else { return }
        switch type {
        case "clock_sync_result" where frame.session == 0:
            if let time = message["time"] as? String, time.count == 5,
               let offset = message["utc_offset_minutes"] as? Int {
                clockLog.info("板子已校时 · \(time, privacy: .public) · UTC 偏移 \(offset) 分钟 · \(link.rawValue, privacy: .public)")
            }
        case "wifi_paired" where link == .usb:
            guard let pair = pendingPair else { return }
            pendingPair = nil
            if message["ok"] as? Bool == true {
                UserDefaults.standard.set(pair.device, forKey: "badge.device")
                wifi.start(device: pair.device, key: pair.key)
                updateLinkStatus()
            } else {
                reportConnectionError("设备 Wi-Fi 配对保存失败")
            }
        case "wifi_status" where link == .usb && (message["request"] as? NSNumber)?.uint32Value == 0:
            if let deviceName, message["connected"] as? Bool == true, let address = message["ip"] as? String {
                wifi.rememberAddress(address, for: deviceName)
            }
        case "capture":
            if let name = message["mode"] as? String, let mode = Mode(rawValue: name) {
                begin(frame.session, mode: mode, link: link)
            }
        case "capture_hold":
            if let active, active.link == link, active.id == frame.session {
                active.holdToTalk = true
            }
        case "capture_end":
            if let active, active.link == link, active.id == frame.session, !active.ended {
                active.ended = true
                active.watchdog?.cancel()
                active.work = Task { [weak self, weak active] in
                    guard let self, let active else { return }
                    await self.finish(active)
                }
            }
        case "speaker_ready":
            if active?.link == link && active?.id == frame.session { active?.speakerReady = true }
        case "abort":
            if let active, active.link == link, active.id == frame.session {
                discardCapture(message: active.mode == .dictation ? "听写已结束" : nil)
            }
        default:
            break
        }
    }

    private func begin(_ id: UInt32, mode: Mode, link: Link) {
        guard mode == .dictation else {
            captureFailed("请使用 iPhone 小智", mode: mode, link: link, session: id)
            return
        }
        let start = ProcessInfo.processInfo.systemUptime
        discardCapture()
        do {
            let field = mode == .dictation ? try FocusedInput.capture() : nil
            let speech = warmedSpeech ?? SpeechCapture()
            warmedSpeech = nil
            let capture = try Capture(id: id, mode: mode, link: link, speech: speech, field: field,
                                      start: start)
            active = capture
            if mode == .dictation {
                let application = field?.application ?? "未知应用"
                dictationLog.notice("听写开始 · \(link.rawValue, privacy: .public) · \(application, privacy: .public)")
                capture.watchdog = Task { [weak self, weak capture] in
                    while !Task.isCancelled {
                        try? await Task.sleep(for: .milliseconds(200))
                        guard let self, let capture, !Task.isCancelled, self.active === capture,
                              !capture.ended, self.checkDictation(capture) else { return }
                    }
                }
            }
        } catch {
            captureFailed(error.localizedDescription, mode: mode, link: link, session: id)
        }
    }

    private func receiveAudio(_ frame: BadgeFrame, link: Link) {
        guard let active, active.link == link, active.id == frame.session, !active.ended, !active.stopRequested
        else { return }
        do {
            let samples = try active.microphone.decode(frame.payload)
            let now = ProcessInfo.processInfo.systemUptime
            active.lastAudio = now
            if active.firstAudio == nil {
                active.firstAudio = now
                if active.mode == .dictation {
                    let first = Int((now - active.start) * 1000)
                    dictationLog.notice("收到音频首帧 · \(first) ms")
                }
            }
            active.speech.append(samples)
            if active.mode == .dictation {
                let stop = active.silence.ingest(samples)
                if active.silence.quietFrames == 0 { active.lastSpeech = now }
                if stop && !active.holdToTalk { stopDictation(active) }
            }
        } catch {
            discardCapture(notify: true, message: error.localizedDescription)
        }
    }

    private func checkDictation(_ capture: Capture) -> Bool {
        let now = ProcessInfo.processInfo.systemUptime
        if let lastAudio = capture.lastAudio {
            if now - lastAudio >= 1.5 {
                let message = capture.stopRequested ? "设备未确认听写结束" : "设备音频中断，听写已结束"
                discardCapture(notify: true, message: message)
                return false
            }
            if !capture.stopRequested, !capture.holdToTalk, !capture.silence.heardSpeech,
               now - capture.start >= 4 {
                stopDictation(capture)
            }
        } else if now - capture.start >= 2.5 {
            discardCapture(notify: true, message: "设备未传来音频，听写已结束")
            return false
        }
        return true
    }

    private func stopDictation(_ capture: Capture) {
        capture.stopRequested = true
        dictationLog.notice("听写收音已停止")
        if !send(["type": "stop_capture"], link: capture.link, session: capture.id), active === capture {
            discardCapture(notify: true, message: "设备连接中断，听写已结束")
        }
    }

    private func finish(_ capture: Capture) async {
        let finalizationStart = ProcessInfo.processInfo.systemUptime
        do {
            let text = try await capture.speech.finish()
            try Task.checkCancellation()
            guard active === capture else { return }
            prepareSpeech()
            if text.isEmpty {
                let message = capture.mode == .dictation && !capture.silence.heardSpeech
                    ? "未检测到语音，听写已结束" : "没有听清"
                throw BridgeError.message(message)
            }

            if let field = capture.field {
                let receipt = try await field.insert(text)
                try Task.checkCancellation()
                guard active === capture else { return }
                let end = ProcessInfo.processInfo.systemUptime
                let first = capture.firstAudio.map { Int(($0 - capture.start) * 1000) } ?? 0
                let stopped = capture.lastSpeech ?? finalizationStart
                let latency = Int((end - stopped) * 1000)
                let status = receipt == .confirmed ? "听写已输入" : "听写文字已发送"
                dictationLog.notice("\(status, privacy: .public) · 首帧 \(first) ms · 停顿到反馈 \(latency) ms")
                send(["type": "done", "message": status], link: capture.link, session: capture.id)
            } else {
            }
        } catch {
            if active === capture, !Task.isCancelled {
                captureFailed(error.localizedDescription, mode: capture.mode, link: capture.link,
                              session: capture.id)
            }
        }
        if active === capture {
            active = nil
            prepareSpeech()
        }
    }

    private func captureFailed(_ message: String, mode: Mode, link: Link, session: UInt32) {
        showCaptureStatus(message, mode: mode)
        send(["type": "cancel", "message": message], link: link, session: session)
    }

    private func showCaptureStatus(_ message: String, mode: Mode) {
        if mode == .dictation { dictationLog.notice("听写结束 · \(message, privacy: .public)") }
    }


    private func discardCapture(notify: Bool = false, message: String? = nil) {
        guard let active else { return }
        self.active = nil
        active.watchdog?.cancel()
        active.work?.cancel()
        active.speech.cancel()
        if let message { showCaptureStatus(message, mode: active.mode) }
        if notify {
            var control = ["type": "cancel"]
            control["message"] = message
            send(control, link: active.link, session: active.id)
        }
        prepareSpeech()
    }

    @discardableResult
    private func send(_ json: [String: Any], link: Link, session: UInt32 = 0) -> Bool {
        guard let frame = BadgeFrame.control(json, session: session) else { return false }
        return send(frame, link: link)
    }

    @discardableResult
    private func send(_ frame: BadgeFrame, link: Link) -> Bool {
        link == .usb ? usb.send(frame) : wifi.send(frame)
    }

    private static func limit(_ text: String) -> String {
        var bytes = 0
        return String(text.prefix { character in
            bytes += String(character).utf8.count
            return bytes <= 1000
        })
    }
}
