import AVFoundation
import SwiftUI
import WebKit

@main
@MainActor
struct XiaozhiPhoneApp: App {
    @Environment(\.scenePhase) private var scenePhase
    @State private var assistant = PhoneAssistant()

    var body: some Scene {
        WindowGroup {
            PhoneSettings(assistant: assistant)
                .onChange(of: scenePhase, initial: true) { _, phase in
                    if phase == .active { assistant.setForeground(true) }
                    if phase == .background { assistant.setForeground(false) }
                }
                .onReceive(NotificationCenter.default
                    .publisher(for: AVSpeechSynthesizer.availableVoicesDidChangeNotification)
                    .receive(on: RunLoop.main)) { _ in
                    assistant.refreshVoices()
                }
        }
    }
}

private struct PhoneSettings: View {
    @Bindable var assistant: PhoneAssistant
    @State private var key = ""
    @State private var editKey = false
    @State private var boardConfirmation = false
    @State private var conversationConfirmation = false
    @State private var showUsage = false

    var body: some View {
        NavigationStack {
            List {
                Section("板子") {
                    Label(assistant.link.status, systemImage: "dot.radiowaves.left.and.right")
                    if let device = assistant.link.device {
                        LabeledContent("设备", value: device)
                        if let battery = assistant.link.battery {
                            LabeledContent("电量", value: "\(battery)%")
                        }
                        Button("连接其他板子") { assistant.link.scanAgain() }
                    } else if assistant.link.hasPairedBadge {
                        Button("连接其他板子") { assistant.link.scanAgain() }
                    } else if !assistant.link.connecting {
                        Text("首次使用时，在板子上打开「设置 → 蓝牙 → 配对 iPhone」。")
                            .font(.footnote).foregroundStyle(.secondary)
                        ForEach(assistant.link.nearby) { badge in
                            Button(badge.name) { assistant.link.connect(badge) }
                        }
                        Button("重新扫描") { assistant.link.scanAgain() }
                    }
                }

                Section {
                    LabeledContent("语音识别", value: assistant.speechStatus)
                    if assistant.speechStatus == "中文语音模型准备失败" {
                        Button("重新准备语音模型") { assistant.prepareSpeech() }
                    }
                    Picker("回复音色", selection: Binding(
                        get: { assistant.selectedVoice }, set: assistant.selectVoice
                    )) {
                        Text("系统普通话").tag("")
                        ForEach(assistant.voices, id: \.identifier) { voice in
                            Text(voiceLabel(voice)).tag(voice.identifier)
                        }
                    }
                    Button("试听所选音色", systemImage: "speaker.wave.2") { assistant.previewVoice() }
                        .disabled(!assistant.canPreviewVoice)
                    if let voiceStatus = assistant.voiceStatus {
                        Text(voiceStatus).font(.footnote).foregroundStyle(.secondary)
                    }
                    Picker("语速", selection: $assistant.replySpeed) {
                        ForEach(PhoneVoice.Speed.allCases, id: \.self) { speed in
                            Text(speed.rawValue).tag(speed)
                        }
                    }
                    if assistant.hasConversation {
                        Button("开始新对话") { conversationConfirmation = true }
                    }
                    Text(conversationStatus)
                        .foregroundStyle(.secondary)
                } header: {
                    Text("小智对话")
                } footer: {
                    Text("空闲时选中音色即可在 iPhone 试听。已开始的播报会用原音色读完。\n连接板子后可切换到其他 App 或锁屏。手机可使用蜂窝数据或 Wi-Fi。")
                }

                Section("DeepSeek") {
                    if !assistant.hasKey || editKey {
                        SecureField("DeepSeek API Key", text: $key)
                            .autocorrectionDisabled()
                            .textInputAutocapitalization(.never)
                        Button(assistant.savingKey ? "正在验证…" : "保存 Key") {
                            Task {
                                if await assistant.saveKey(key) {
                                    key = ""
                                    editKey = false
                                }
                            }
                        }
                        .disabled(key.isEmpty || assistant.savingKey)
                    } else {
                        Button("更换 API Key") { editKey = true }
                    }
                    Text(assistant.keyStatus).font(.footnote).foregroundStyle(.secondary)
                    if assistant.canSaveToBoard {
                        Button("保存 Key 到板子") { boardConfirmation = true }
                    }
                    LabeledContent("余额", value: assistant.balance?.label ?? "—")
                    Button("登录官方平台同步用量") {
                        assistant.openUsage()
                        showUsage = true
                    }
                    Text(assistant.usageStatus).font(.footnote).foregroundStyle(.secondary)
                }
            }
            .navigationTitle("小智")
            .confirmationDialog("开始新对话？", isPresented: $conversationConfirmation, titleVisibility: .visible) {
                Button("清除对话记忆", role: .destructive) { assistant.clearConversation() }
                Button("取消", role: .cancel) {}
            }
            .confirmationDialog("保存 Key 到板子", isPresented: $boardConfirmation, titleVisibility: .visible) {
                Button("保存到板子") { assistant.saveKeyToBoard() }
                Button("取消", role: .cancel) {}
            } message: {
                Text("板子联网后可独立查询余额。Key 会写入板子的 Flash。")
            }
            .sheet(isPresented: $showUsage) {
                NavigationStack {
                    VStack(spacing: 0) {
                        Text(assistant.usageStatus).font(.footnote).padding(8)
                        UsageWebView(browser: assistant.console.browser)
                    }
                    .navigationTitle("DeepSeek 官方用量")
                    .navigationBarTitleDisplayMode(.inline)
                    .toolbar {
                        ToolbarItem(placement: .topBarLeading) {
                            Button("完成") { showUsage = false }
                        }
                        ToolbarItem(placement: .topBarTrailing) {
                            Button("同步") { assistant.refreshUsage() }
                        }
                    }
                }
            }
        }
    }

    private var conversationStatus: String {
        if !assistant.link.connected { return "请连接板子" }
        if !assistant.hasKey { return "请保存 DeepSeek Key" }
        if !assistant.link.supportsBackgroundVoice { return "更新板子固件后可在锁屏时对话" }
        return assistant.ready ? assistant.status : "正在等待板子确认对话就绪"
    }

    private func voiceLabel(_ voice: AVSpeechSynthesisVoice) -> String {
        let quality = switch voice.quality {
        case .enhanced: " · 增强"
        case .premium: " · 高级"
        default: ""
        }
        return "\(voice.name) · \(voice.language)\(quality)"
    }
}

private struct UsageWebView: UIViewRepresentable {
    let browser: WKWebView

    func makeUIView(context: Context) -> WKWebView { browser }
    func updateUIView(_ uiView: WKWebView, context: Context) {}
}
