#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "mac_bridge.h"

#include "application.h"
#include "badge_connectivity.h"
#include "badge_phone.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"

#include <driver/usb_serial_jtag.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/time.h>
#include <utility>

namespace {
constexpr char kTag[] = "MacBridge";
constexpr uint8_t kWireMagic[] = {'X', 'Z', 1};
constexpr int64_t kPeerTimeoutUs = 3500000;
constexpr int64_t kPhoneConnectTimeoutUs = 12000000;
constexpr int64_t kMacConnectTimeoutUs = 2200000;
constexpr int64_t kMacWifiResumeTimeoutUs = 20000000;
constexpr int64_t kAudioWriteTimeoutUs = 1800000;
constexpr int64_t kCaptureTimeoutUs = 50000000;
constexpr size_t kPendingAudioBytes = 192 * 1024;
constexpr int64_t kPlaybackStartTimeoutUs = 5000000;
constexpr int64_t kPlaybackPacketTimeoutUs = 2000000;
constexpr int64_t kPlaybackDrainTimeoutUs = 3000000;
constexpr uint32_t kSpeakerWindow = 16;
constexpr uint32_t kSpeakerPrime = 7;
constexpr uint32_t kSpeakerCreditStep = 3;
static_assert(kSpeakerPrime < kSpeakerWindow && kSpeakerWindow <= MAX_DECODE_PACKETS_IN_QUEUE);
constexpr uint64_t kActivePollUs = 10000;
constexpr uint64_t kStandbyPollUs = 50000;
constexpr int64_t kSuspendDelayUs = 30 * 1000000LL;
constexpr uint64_t kDeepSuspendDelayUs = 2ULL * 3600 * 1000000;

const char* Field(const cJSON* root, const char* key) {
    const auto* value = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(value) ? value->valuestring : "";
}

uint32_t RequestId(const cJSON* root) {
    const auto* request = cJSON_GetObjectItemCaseSensitive(root, "request");
    if (!cJSON_IsNumber(request) || request->valuedouble < 1 || request->valuedouble > UINT32_MAX ||
        std::floor(request->valuedouble) != request->valuedouble) {
        return 0;
    }
    return static_cast<uint32_t>(request->valuedouble);
}
}  // namespace

MacBridge::MacBridge(std::function<void(const DeepSeekBalance::Update&)> dashboard_update,
                     std::function<void(const char*, int)> notice,
                     std::function<void(DictationState)> dictation_changed,
                     std::function<void(const AudioStreamPacket::MicrophonePeaks&)> microphone_peaks,
                     std::function<void(bool)> suspend_hardware,
                     BadgeConnectivity& connectivity)
    : dashboard_update_(std::move(dashboard_update)), notice_(std::move(notice)),
      dictation_changed_(std::move(dictation_changed)), microphone_peaks_(std::move(microphone_peaks)),
      suspend_hardware_(std::move(suspend_hardware)),
      connectivity_(connectivity), wifi_(connectivity), balance_(connectivity) {}

MacBridge::~MacBridge() {
    if (deep_suspend_timer_) {
        esp_timer_stop(deep_suspend_timer_);
        esp_timer_delete(deep_suspend_timer_);
    }
    if (timer_) {
        esp_timer_stop(timer_);
        esp_timer_delete(timer_);
    }
    if (driver_installed_) {
        usb_serial_jtag_driver_uninstall();
    }
    if (pending_audio_) {
        vMessageBufferDeleteWithCaps(pending_audio_);
    }
}

bool MacBridge::Start() {
    usb_serial_jtag_driver_config_t config = {.tx_buffer_size = 4096, .rx_buffer_size = 4096};
    driver_installed_ = usb_serial_jtag_driver_install(&config) == ESP_OK;
    const bool wifi_ready = wifi_.Start();
    if (!driver_installed_ && !wifi_ready) {
        ShowNotice("连接初始化失败");
        return false;
    }
    setenv("TZ", "CST-8", 1);
    tzset();
    if (!balance_.Start()) {
        ShowNotice("板载余额服务未启动");
    }
    audio_ready_ = Application::GetInstance().GetAudioService().PrepareVoiceCapture();
    const esp_timer_create_args_t args = {
        .callback = [](void*) { Application::GetInstance().NotifyProtocolPending(); },
        .dispatch_method = ESP_TIMER_TASK,
        .name = "mac_bridge",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&args, &timer_));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer_, standby_ ? kStandbyPollUs : kActivePollUs));
    const esp_timer_create_args_t deep_args = {
        .callback = [](void* arg) {
            auto* self = static_cast<MacBridge*>(arg);
            Application::GetInstance().Schedule([self] {
                if (self->suspended_ && !usb_serial_jtag_is_connected()) {
                    self->connectivity_.SetDeepSuspended(true);
                    ESP_LOGI(kTag, "Deep suspend entered (radios off after 2h idle)");
                }
            });
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "mac_deep_suspend",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&deep_args, &deep_suspend_timer_));
    return true;
}

uint32_t MacBridge::Begin(Mode mode) {
    if (!audio_ready_) {
        ShowNotice("音频初始化失败");
        return 0;
    }
    if (phase_ != Phase::Idle) {
        Finish(nullptr, true);
    }
    mode_ = mode;
    capture_started_us_ = esp_timer_get_time();
    dictation_button_down_ = mode == Mode::Dictation;
    dictation_hold_ = false;
    dictation_hold_sent_ = false;
    last_first_frame_ms_ = -1;
    if (++session_ == 0) {
        ++session_;
    }
    phase_ = Phase::Starting;
    deadline_us_ = capture_started_us_ + 3000000;
    UpdateStandby();
    if (suspended_) {
        SetSuspended(false);
    }
    if (mode == Mode::Dictation) {
        dictation_changed_(DictationState::Connecting);
        if (!connectivity_.WifiConnected()) {
            connectivity_.RequestWifiReconnect();
        }
    }
    Application::GetInstance().StartListening();
    return session_;
}

void MacBridge::SetScreenOn(bool on) {
    if (screen_on_ == on) {
        return;
    }
    screen_on_ = on;
    if (on && suspended_) {
        SetSuspended(false);
    }
    if (on) {
        connectivity_.RequestWifiReconnect();
    }
    Application::GetInstance().SetStatusClockEnabled(on);
    balance_.SetScreenOn(on);
    UpdateStandby();
    if (GetPeer(Link::Phone).host) {
        SendControl(Link::Phone,
                    on ? R"({"type":"screen","on":true})" : R"({"type":"screen","on":false})", 0);
        BadgePhone::Poll();
    }
}

void MacBridge::UpdateStandby() {
    const bool standby = !screen_on_ && phase_ == Phase::Idle;
    if (standby_ == standby) {
        return;
    }
    standby_ = standby;
    suspend_at_us_ = standby ? esp_timer_get_time() + kSuspendDelayUs : 0;
    connectivity_.SetStandby(standby);
    if (timer_ && !suspended_) {
        esp_timer_restart(timer_, standby ? kStandbyPollUs : kActivePollUs);
    }
}

void MacBridge::SetSuspended(bool suspended) {
    suspended_ = suspended;
    if (suspended) {
        esp_timer_stop(timer_);
        for (Link link : {Link::USB, Link::WiFi}) {
            Disconnect(link);
        }
        wifi_.SetSuspended(true);
        connectivity_.SetSuspended(true);
        if (driver_installed_ && !usb_serial_jtag_is_connected()) {
            usb_serial_jtag_driver_uninstall();
            driver_installed_ = false;
        }
        if (deep_suspend_timer_) {
            esp_timer_stop(deep_suspend_timer_);
            esp_timer_start_once(deep_suspend_timer_, kDeepSuspendDelayUs);
        }
        suspend_hardware_(true);
    } else {
        if (deep_suspend_timer_) {
            esp_timer_stop(deep_suspend_timer_);
        }
        connectivity_.SetDeepSuspended(false);
        suspend_hardware_(false);
        if (!driver_installed_) {
            usb_serial_jtag_driver_config_t config = {.tx_buffer_size = 4096, .rx_buffer_size = 4096};
            driver_installed_ = usb_serial_jtag_driver_install(&config) == ESP_OK;
        }
        if (driver_installed_) {
            for (int batch = 0; batch < 2; ++batch) {
                usb_serial_jtag_read_bytes(decoded_.data(), decoded_.size(), 0);
            }
        }
        connectivity_.SetSuspended(false);
        wifi_.SetSuspended(false);
        esp_timer_start_periodic(timer_, kActivePollUs);
    }
    ESP_LOGI(kTag, "Screen-off suspend %s", suspended ? "entered" : "exited");
}

void MacBridge::ReleaseAssistant(uint32_t session) {
    if (session != 0 && session == session_ && mode_ == Mode::Assistant &&
        (phase_ == Phase::Recording || phase_ == Phase::Starting)) {
        // Let the encoder deliver the last 60 ms Opus frame after release.
        release_us_ = esp_timer_get_time() + 120000;
    }
}

void MacBridge::ReleaseDictation(uint32_t session) {
    if (session != 0 && session == session_ && mode_ == Mode::Dictation) {
        dictation_button_down_ = false;
        const bool was_held =
            dictation_hold_ || (esp_timer_get_time() - capture_started_us_ >= 300000);
        if (was_held && (phase_ == Phase::Recording || phase_ == Phase::Starting)) {
            dictation_hold_ = true;
            release_us_ = esp_timer_get_time() + 120000;
        }
    }
}

void MacBridge::InterruptAssistantPlayback() {
    if (mode_ == Mode::Assistant && (phase_ == Phase::PreparingPlayback ||
                                    phase_ == Phase::Playing || phase_ == Phase::Draining)) {
        Finish(nullptr, true);
    }
}

bool MacBridge::OpenAudioChannel() {
    channel_open_ = phase_ == Phase::Starting;
    if (channel_open_ && on_audio_channel_opened_) {
        on_audio_channel_opened_();
    }
    return channel_open_;
}

void MacBridge::CloseAudioChannel(bool send_goodbye) { Finish(nullptr, send_goodbye); }

void MacBridge::SendStartListening(ListeningMode) {
    if (phase_ != Phase::Starting) {
        return;
    }
    phase_ = Phase::Recording;
    const auto now = esp_timer_get_time();
    if (mode_ == Mode::Assistant) {
        deadline_us_ = now + kPhoneConnectTimeoutUs;
    } else {
        const auto status = connectivity_.GetStatus();
        waiting_for_wifi_ = status.wifi_enabled && status.wifi_available &&
                            !connectivity_.WifiConnected();
        deadline_us_ = now + (waiting_for_wifi_ ? kMacWifiResumeTimeoutUs : kMacConnectTimeoutUs);
    }
    FlushCapture(now);
    if (!capture_sent_) {
        if (mode_ == Mode::Assistant) {
            ShowNotice("正在恢复 iPhone 小智连接");
        } else if (waiting_for_wifi_) {
            ShowNotice("正在恢复 Wi-Fi");
        }
    }
}

void MacBridge::SendStopListening() {
    if (phase_ != Phase::Recording) {
        return;
    }
    phase_ = Phase::Waiting;
    release_us_ = 0;
    if (mode_ == Mode::Dictation && capture_sent_) {
        dictation_changed_(DictationState::Idle);
        ShowNotice("正在转文字");
    } else if (mode_ == Mode::Assistant) {
        Board::GetInstance().GetDisplay()->SetStatus("思考中");
    }
    const auto now = esp_timer_get_time();
    if (capture_sent_) {
        deadline_us_ = now + kAudioWriteTimeoutUs;
    }
    FlushCapture(now);
}

void MacBridge::SendAbortSpeaking(AbortReason) { Finish(nullptr, true); }

bool MacBridge::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (phase_ != Phase::Recording) {
        return true;
    }
    if (last_first_frame_ms_ < 0) {
        last_first_frame_ms_ = (esp_timer_get_time() - capture_started_us_) / 1000;
    }
    if (mode_ == Mode::Dictation && capture_sent_) {
        microphone_peaks_(packet->microphone_peaks);
    }
    if (capture_sent_ && !pending_frame_size_ &&
        (!pending_audio_ || xMessageBufferIsEmpty(pending_audio_)) &&
        Write(active_link_, Kind::Microphone, session_, packet->payload)) {
        last_audio_send_us_ = esp_timer_get_time();
        return true;
    }
    if (!pending_audio_) {
        pending_audio_ = xMessageBufferCreateWithCaps(kPendingAudioBytes, MALLOC_CAP_SPIRAM);
    }
    if (pending_audio_ && packet->payload.size() <= kMaxMicrophonePacket &&
        xMessageBufferSend(pending_audio_, packet->payload.data(), packet->payload.size(), 0) ==
            packet->payload.size()) {
        return true;
    }
    ++dropped_packets_;
    Finish("音频暂存已满，本次收音已结束", true);
    return false;
}

bool MacBridge::StartPeerCapture() {
    const bool assistant = mode_ == Mode::Assistant;
    const char* message = assistant ? R"({"type":"capture","mode":"assistant"})"
                                    : R"({"type":"capture","mode":"dictation"})";
    const auto start_on = [&](Link link) {
        if (!GetPeer(link).host || !SendControl(link, message, session_)) {
            return false;
        }
        active_link_ = link;
        return true;
    };
    if (assistant ? (!phone_ready_ || !start_on(Link::Phone))
                  : (!start_on(Link::WiFi) && !start_on(Link::USB))) {
        return false;
    }
    capture_sent_ = true;
    waiting_for_wifi_ = false;
    if (!assistant && phase_ == Phase::Recording) {
        dictation_changed_(DictationState::Listening);
    }
    ESP_LOGI(kTag, "%s capture connected over %s in %lld ms",
             assistant ? "Assistant" : "Dictation",
             active_link_ == Link::Phone ? "BLE" : active_link_ == Link::WiFi ? "Wi-Fi" : "USB",
             (esp_timer_get_time() - capture_started_us_) / 1000);
    return true;
}

void MacBridge::FlushCapture(int64_t now) {
    if ((phase_ != Phase::Recording && phase_ != Phase::Waiting) || capture_end_sent_) {
        return;
    }
    if (!capture_sent_) {
        if (!StartPeerCapture()) {
            if (waiting_for_wifi_ && connectivity_.WifiConnected()) {
                waiting_for_wifi_ = false;
                deadline_us_ = std::min(deadline_us_, now + kMacConnectTimeoutUs);
            }
            return;
        }
        last_audio_send_us_ = now;
        deadline_us_ = phase_ == Phase::Recording ? capture_started_us_ + kCaptureTimeoutUs
                                                  : now + kAudioWriteTimeoutUs;
    }
    for (int batch = 0; batch < 4; ++batch) {
        if (!pending_frame_size_ && pending_audio_) {
            pending_frame_size_ = xMessageBufferReceive(pending_audio_, pending_frame_.data(),
                                                        pending_frame_.size(), 0);
        }
        if (!pending_frame_size_) {
            if (phase_ == Phase::Waiting && SendControl(R"({"type":"capture_end"})", session_)) {
                capture_end_sent_ = true;
                deadline_us_ = now + 90000000;
            }
            return;
        }
        if (!Write(active_link_, Kind::Microphone, session_,
                   {pending_frame_.data(), pending_frame_size_})) {
            if (now - last_audio_send_us_ >= kAudioWriteTimeoutUs) {
                Finish("音频连接中断", true);
            }
            return;
        }
        pending_frame_size_ = 0;
        last_audio_send_us_ = now;
        if (phase_ == Phase::Waiting) {
            deadline_us_ = now + kAudioWriteTimeoutUs;
        }
    }
}

const char* MacBridge::CaptureConnectionNotice() {
    const auto status = connectivity_.GetStatus();
    if (mode_ == Mode::Assistant) {
        if (!status.ble_enabled) {
            return "请在板子设置中打开蓝牙";
        }
        return GetPeer(Link::Phone).host ? "iPhone 小智未就绪，请检查语音或 Key"
                                       : "iPhone 小智蓝牙未连接";
    }
    return status.wifi_enabled && !status.wifi_connected ? "板子尚未连上 Wi-Fi"
                                                         : "Mac 听写未连接";
}

bool MacBridge::SendText(const std::string& text) { return SendControl(text.c_str(), session_); }

bool MacBridge::SendControl(const char* json, uint32_t session) {
    return SendControl(active_link_, json, session);
}

bool MacBridge::SendControl(Link link, const char* json, uint32_t session) {
    return Write(link, Kind::Json, session, {reinterpret_cast<const uint8_t*>(json), std::strlen(json)});
}

bool MacBridge::Write(Link link, Kind kind, uint32_t session, std::span<const uint8_t> payload) {
    if (payload.size() > kMaxPayload) {
        return false;
    }
    const uint8_t header[] = {
        kWireMagic[0], kWireMagic[1], kWireMagic[2], static_cast<uint8_t>(kind),
        static_cast<uint8_t>(session), static_cast<uint8_t>(session >> 8),
        static_cast<uint8_t>(session >> 16), static_cast<uint8_t>(session >> 24),
    };
    // COBS makes zero an unambiguous frame boundary, including after reconnect or ROM output.
    size_t code_at = 1;
    size_t tail = 2;
    uint8_t code = 1;
    encoded_tx_[0] = 0;
    for (size_t i = 0; i < sizeof(header) + payload.size(); ++i) {
        const uint8_t byte = i < sizeof(header) ? header[i] : payload[i - sizeof(header)];
        if (byte == 0) {
            encoded_tx_[code_at] = code;
            code_at = tail++;
            code = 1;
        } else {
            encoded_tx_[tail++] = byte;
            if (++code == 255) {
                encoded_tx_[code_at] = code;
                code_at = tail++;
                code = 1;
            }
        }
    }
    encoded_tx_[code_at] = code;
    encoded_tx_[tail++] = 0;
    if (link == Link::WiFi) {
        return wifi_.Send({encoded_tx_.data(), tail});
    }
    if (link == Link::Phone) {
        return BadgePhone::Send({encoded_tx_.data(), tail});
    }
    return driver_installed_ && usb_serial_jtag_write_bytes(encoded_tx_.data(), tail, 0) ==
                                    static_cast<int>(tail);
}

void MacBridge::ReceiveByte(Link link, uint8_t byte) {
    auto& peer = GetPeer(link);
    if (byte != 0) {
        if (peer.received == peer.encoded_rx.size()) {
            peer.discard_frame = true;
        }
        if (!peer.discard_frame) {
            peer.encoded_rx[peer.received++] = byte;
        }
        return;
    }
    if (!peer.discard_frame && peer.received > 0) {
        size_t output = 0;
        for (size_t input = 0; input < peer.received;) {
            const size_t code = peer.encoded_rx[input++];
            const size_t run = code - 1;
            const bool separator = code != 255 && input + run < peer.received;
            if (run > peer.received - input || run + separator > decoded_.size() - output) {
                output = 0;
                break;
            }
            std::memcpy(decoded_.data() + output, peer.encoded_rx.data() + input, run);
            input += run;
            output += run;
            if (separator) {
                decoded_[output++] = 0;
            }
        }
        ReceiveFrame(link, {decoded_.data(), output});
    }
    peer.received = 0;
    peer.discard_frame = false;
}

void MacBridge::ReceiveFrame(Link link, std::span<const uint8_t> frame) {
    if (frame.size() < kHeaderSize || !std::equal(std::begin(kWireMagic), std::end(kWireMagic),
                                                 frame.begin())) {
        return;
    }
    uint32_t session = 0;
    for (size_t i = 0; i < sizeof(session); ++i) {
        session |= static_cast<uint32_t>(frame[4 + i]) << (8 * i);
    }
    const auto body = frame.subspan(kHeaderSize);
    const auto kind = static_cast<Kind>(frame[3]);
    if (kind == Kind::Json && !body.empty()) {
        CJsonUniquePtr root(cJSON_ParseWithLength(reinterpret_cast<const char*>(body.data()),
                                                 body.size()));
        if (cJSON_IsObject(root.get())) {
            ReceiveControl(link, session, root.get());
        }
    } else if (kind == Kind::Speaker && link == active_link_ && session == session_ &&
               phase_ == Phase::Playing && GetPeer(link).host && !body.empty() &&
               body.size() <= 1275 && on_incoming_audio_) {
        deadline_us_ = esp_timer_get_time() + kPlaybackPacketTimeoutUs;
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = server_sample_rate_;
        packet->frame_duration = server_frame_duration_;
        packet->payload.assign(body.begin(), body.end());
        if (speaker_buffered_) {
            auto& audio = Application::GetInstance().GetAudioService();
            if (speaker_frames_ > 0 && audio.IsPlaybackIdle()) {
                ++speaker_underruns_;
            }
            if (speaker_frames_ >= speaker_credit_ || !audio.PushPacketToDecodeQueue(std::move(packet))) {
                ESP_LOGW(kTag, "Speaker window exceeded at frame %lu", static_cast<unsigned long>(speaker_frames_));
                Finish("音频传输中断", true);
                return;
            }
            ++speaker_frames_;
        } else {
            on_incoming_audio_(std::move(packet));
        }
    }
}

void MacBridge::ReceiveControl(Link link, uint32_t session, const cJSON* root) {
    const std::string_view type = Field(root, "type");
    if (session == 0) {
        if (type == "ping") {
            ReplyToPing(link, root);
        } else if (type == "phone_ready" && link == Link::Phone && GetPeer(link).host) {
            phone_ready_ = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ready"));
            char reply[88];
            std::snprintf(reply, sizeof(reply),
                          R"({"type":"phone_ready_result","ready":%s,"board_key_matches":%s})",
                          phone_ready_ ? "true" : "false",
                          balance_.MatchesKey(Field(root, "key_fingerprint")) ? "true" : "false");
            SendControl(link, reply, 0);
        } else if (type == "dashboard" && screen_on_ && link == Link::Phone && GetPeer(link).host) {
            balance_.AcceptDashboard(root, true);
        } else if (type == "clock_sync" && GetPeer(link).host) {
            SyncClock(link, root);
        } else if (type == "deepseek_key" && GetPeer(link).host) {
            const auto request = RequestId(root);
            const auto* key = cJSON_GetObjectItemCaseSensitive(root, "key");
            if (request && cJSON_IsString(key)) {
                const bool saved = balance_.SetKey(key->valuestring);
                char reply[96];
                std::snprintf(reply, sizeof(reply),
                              R"({"type":"deepseek_key_result","request":%lu,"ok":%s})",
                              static_cast<unsigned long>(request), saved ? "true" : "false");
                SendControl(link, reply, 0);
            }
        } else if (link == Link::USB && GetPeer(link).host) {
            if (type == "wifi_pair") {
                const std::string_view hex = Field(root, "psk");
                std::array<uint8_t, MacWifiLink::kKeySize> key;
                if (hex.size() != key.size() * 2) {
                    return;
                }
                for (size_t i = 0; i < key.size(); ++i) {
                    const char* first = hex.data() + i * 2;
                    const auto value = std::from_chars(first, first + 2, key[i], 16);
                    if (value.ec != std::errc{} || value.ptr != first + 2) {
                        return;
                    }
                }
                SendControl(link, wifi_.SetPairingKey(key) ? R"({"type":"wifi_paired","ok":true})"
                                                           : R"({"type":"wifi_paired","ok":false})", 0);
            } else if (type == "wifi_ca") {
                ReceiveWifiCa(root);
            } else if (type == "wifi_setup" || type == "wifi_profile") {
                const bool profile_only = type == "wifi_profile";
                const bool accepted = ReceiveWifiSetup(root, profile_only);
                char reply[96];
                std::snprintf(reply, sizeof(reply), R"({"type":"%s","ok":%s})",
                              profile_only ? "wifi_profile_result" : "wifi_setup_result",
                              accepted ? "true" : "false");
                SendControl(link, reply, 0);
            } else if (type == "wifi_scan" || type == "wifi_networks" || type == "wifi_status") {
                ReplyWifiInfo(type, root);
            }
        }
        return;
    }
    if (!capture_sent_ || !GetPeer(link).host || link != active_link_ ||
        session != session_ || phase_ == Phase::Idle) {
        return;
    }
    if (type == "cancel") {
        Finish(Field(root, "message"));
    } else if (type == "stop_capture" && mode_ == Mode::Dictation && phase_ == Phase::Recording) {
        if (!dictation_hold_ && !dictation_button_down_) {
            Application::GetInstance().StopListening();
        }
    } else if (type == "done" && phase_ == Phase::Waiting) {
        Finish(Field(root, "message"));
    } else if (type == "stt" && mode_ == Mode::Assistant && phase_ == Phase::Waiting) {
        on_incoming_json_(root);
    } else if (type == "tts" && mode_ == Mode::Assistant) {
        const std::string_view state = Field(root, "state");
        if (state == "start" && phase_ == Phase::Waiting) {
            speaker_buffered_ = link == Link::Phone &&
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "buffered"));
            phase_ = Phase::PreparingPlayback;
            deadline_us_ = esp_timer_get_time() + kPlaybackStartTimeoutUs;
            Application::GetInstance().SetDeviceState(kDeviceStateSpeaking);
        } else if (state == "sentence_start" && phase_ == Phase::Playing) {
            Board::GetInstance().GetDisplay()->SetChatMessage("assistant", Field(root, "text"));
        } else if (state == "stop" && phase_ == Phase::Playing) {
            DrainPlayback(esp_timer_get_time());
        }
    }
}

void MacBridge::ReceiveWifiCa(const cJSON* root) {
    const auto* offset = cJSON_GetObjectItemCaseSensitive(root, "offset");
    const std::string_view chunk = Field(root, "text");
    if (cJSON_IsNumber(offset) && offset->valuedouble == 0) {
        wifi_ca_.clear();
    }
    if (!cJSON_IsNumber(offset) || offset->valuedouble != wifi_ca_.size() || chunk.empty() ||
        wifi_ca_.size() + chunk.size() > BadgeConnectivity::kMaxEnterpriseCaBytes) {
        wifi_ca_.clear();
        return;
    }
    wifi_ca_.append(chunk);
}

bool MacBridge::ReceiveWifiSetup(const cJSON* root, bool profile_only) {
    auto ca = std::exchange(wifi_ca_, {});
    const auto* password = cJSON_GetObjectItemCaseSensitive(root, "password");
    if (!profile_only && !cJSON_IsString(password)) {
        return false;
    }
    const char* ssid = Field(root, "ssid");
    const std::string_view auth = Field(root, "auth");
    if (auth.empty() || auth == "personal") {
        return !profile_only && connectivity_.ConfigureWifi(ssid, password->valuestring, RequestId(root));
    }

    using Method = BadgeConnectivity::EnterpriseMethod;
    Method method;
    if (auth == "peap") {
        method = Method::Peap;
    } else if (auth == "ttls_pap") {
        method = Method::TtlsPap;
    } else if (auth == "ttls_mschapv2") {
        method = Method::TtlsMschapv2;
    } else {
        return false;
    }
    const auto* ca_bytes = cJSON_GetObjectItemCaseSensitive(root, "ca_bytes");
    const auto* clock = cJSON_GetObjectItemCaseSensitive(root, "unix_time");
    if (!cJSON_IsNumber(ca_bytes) || ca_bytes->valuedouble != ca.size() || !cJSON_IsNumber(clock) ||
        clock->valuedouble < 1704067200 || clock->valuedouble >= 4102444800) {
        return false;
    }
    BadgeConnectivity::EnterpriseCredentials credentials = {
        method, Field(root, "username"), Field(root, "identity"), Field(root, "server"),
        std::move(ca), static_cast<int64_t>(clock->valuedouble)};
    if (profile_only) {
        return connectivity_.SaveEnterpriseProfile(ssid, credentials) &&
               connectivity_.HasEnterpriseProfile(ssid);
    }
    return connectivity_.ConfigureEnterpriseWifi(ssid, password->valuestring, std::move(credentials),
                                                  RequestId(root));
}

void MacBridge::ReplyWifiInfo(std::string_view type, const cJSON* request) {
    auto reply = CJsonUniquePtr(cJSON_CreateObject());
    if (!reply) {
        return;
    }
    cJSON_AddNumberToObject(reply.get(), "request", RequestId(request));
    if (type == "wifi_scan") {
        const auto revision = connectivity_.ScanWifi();
        cJSON_AddStringToObject(reply.get(), "type", "wifi_scan_started");
        cJSON_AddBoolToObject(reply.get(), "ok", revision.has_value());
        cJSON_AddNumberToObject(reply.get(), "revision", revision.value_or(0));
    } else if (type == "wifi_networks") {
        constexpr size_t kPageSize = 6;
        const auto* offset = cJSON_GetObjectItemCaseSensitive(request, "offset");
        if (!cJSON_IsNumber(offset) || offset->valuedouble < 0 || offset->valuedouble > 32 ||
            std::floor(offset->valuedouble) != offset->valuedouble) {
            return;
        }
        uint32_t revision = 0;
        const auto networks = connectivity_.GetWifiNetworks(&revision);
        const size_t start = static_cast<size_t>(offset->valuedouble);
        const size_t end = std::min(start + kPageSize, networks.size());
        cJSON_AddStringToObject(reply.get(), "type", "wifi_networks");
        cJSON_AddNumberToObject(reply.get(), "revision", revision);
        cJSON_AddNumberToObject(reply.get(), "offset", start);
        cJSON_AddBoolToObject(reply.get(), "more", end < networks.size());
        auto* list = cJSON_AddArrayToObject(reply.get(), "networks");
        if (!list) {
            return;
        }
        for (size_t i = start; i < end; ++i) {
            const auto& network = networks[i];
            auto* item = cJSON_CreateObject();
            if (!item) {
                return;
            }
            cJSON_AddItemToArray(list, item);
            // SSIDs can contain bytes that are not valid UTF-8.
            char hex[65] = {};
            constexpr char digits[] = "0123456789abcdef";
            for (size_t j = 0; j < std::min(sizeof(hex) / 2, network.ssid.size()); ++j) {
                const auto byte = static_cast<uint8_t>(network.ssid[j]);
                hex[j * 2] = digits[byte >> 4];
                hex[j * 2 + 1] = digits[byte & 15];
            }
            cJSON_AddStringToObject(item, "ssid_hex", hex);
            cJSON_AddStringToObject(item, "security", !network.supported ? "unsupported" :
                                     network.enterprise ? "enterprise" :
                                     network.secured ? "personal" : "open");
            cJSON_AddNumberToObject(item, "rssi", network.rssi);
        }
    } else {
        const auto status = connectivity_.GetStatus();
        const auto& setup = status.wifi_setup;
        const bool has_setup = setup.request && setup.request == RequestId(request);
        cJSON_AddStringToObject(reply.get(), "type", "wifi_status");
        cJSON_AddNumberToObject(reply.get(), "setup", setup.request);
        cJSON_AddBoolToObject(reply.get(), "connected", has_setup ? setup.connected : status.wifi_connected);
        cJSON_AddBoolToObject(reply.get(), "connecting", has_setup ? setup.connecting : status.wifi_connecting);
        cJSON_AddStringToObject(reply.get(), "ssid", (has_setup ? setup.network : status.network).c_str());
        cJSON_AddStringToObject(reply.get(), "ip", (has_setup ? setup.address : status.address).c_str());
        cJSON_AddNumberToObject(reply.get(), "reason", has_setup ? setup.reason : 0);
        cJSON_AddStringToObject(reply.get(), "error", (has_setup ? setup.error : status.wifi_error).c_str());
        if (has_setup && setup.tls_stage) {
            cJSON_AddStringToObject(reply.get(), "tls_stage", setup.tls_stage);
            cJSON_AddNumberToObject(reply.get(), "tls_alert", setup.tls_alert);
        }
        if (has_setup && (setup.tls_rsa_last_state >= 0 || setup.tls_rsa_client_alert ||
                          setup.tls_rsa_peer_alert)) {
            cJSON_AddNumberToObject(reply.get(), "tls_rsa_peer_alert", setup.tls_rsa_peer_alert);
            cJSON_AddNumberToObject(reply.get(), "tls_rsa_client_alert", setup.tls_rsa_client_alert);
            cJSON_AddNumberToObject(reply.get(), "tls_rsa_last_state", setup.tls_rsa_last_state);
            cJSON_AddNumberToObject(reply.get(), "tls_rsa_server_version", setup.tls_rsa_server_version);
        }
    }
    if (auto json = CJsonStringUniquePtr(cJSON_PrintUnformatted(reply.get()))) {
        SendControl(Link::USB, json.get(), 0);
    }
}

void MacBridge::SyncClock(Link link, const cJSON* root) {
    const auto* timestamp = cJSON_GetObjectItemCaseSensitive(root, "unix_time");
    const auto* offset = cJSON_GetObjectItemCaseSensitive(root, "utc_offset_minutes");
    if (!cJSON_IsNumber(timestamp) || !cJSON_IsNumber(offset) ||
        timestamp->valuedouble < 1735689600 || timestamp->valuedouble >= 4102444800 ||
        offset->valuedouble < -720 || offset->valuedouble > 840 ||
        std::floor(timestamp->valuedouble) != timestamp->valuedouble ||
        std::floor(offset->valuedouble) != offset->valuedouble) {
        return;
    }

    const int minutes = static_cast<int>(offset->valuedouble);
    const int absolute = std::abs(minutes);
    char zone[16];
    std::snprintf(zone, sizeof(zone), "UTC%c%d:%02d", minutes > 0 ? '-' : '+',
                  absolute / 60, absolute % 60);
    const char* current_zone = std::getenv("TZ");
    if (!current_zone || std::strcmp(current_zone, zone) != 0) {
        if (setenv("TZ", zone, 1) != 0) {
            return;
        }
        tzset();
    }
    const timeval now = {static_cast<time_t>(timestamp->valuedouble), 0};
    if (settimeofday(&now, nullptr) != 0) {
        return;
    }
    struct tm local = {};
    char time[6];
    if (!localtime_r(&now.tv_sec, &local) || !std::strftime(time, sizeof(time), "%H:%M", &local)) {
        return;
    }
    char reply[88];
    std::snprintf(reply, sizeof(reply), R"({"type":"clock_sync_result","time":"%s","utc_offset_minutes":%d})",
                  time, minutes);
    SendControl(link, reply, 0);
}

void MacBridge::ReplyToPing(Link link, const cJSON* root) {
    const auto* client = cJSON_GetObjectItemCaseSensitive(root, "client");
    if (!cJSON_IsNumber(client) || client->valuedouble <= 0 || client->valuedouble > UINT32_MAX ||
        std::floor(client->valuedouble) != client->valuedouble) {
        return;
    }
    auto& peer = GetPeer(link);
    const uint32_t id = static_cast<uint32_t>(client->valuedouble);
    if (peer.host && peer.host != id) {
        if (link == Link::USB) {
            wifi_ca_.clear();
        } else if (link == Link::Phone) {
            phone_ready_ = false;
        }
        if (capture_sent_ && active_link_ == link) {
            Finish();
        }
    }
    peer.host = id;
    peer.last_ping_us = esp_timer_get_time();
    if (link == Link::Phone) {
        char hello[300];
        std::snprintf(hello, sizeof(hello),
                      R"({"type":"hello","client":%lu,"board":"%s","device":"%s","uptime_ms":%lld,"audio_ready":%s,"battery_percent":%d,"background_voice":true,"screen_on":%s})",
                      static_cast<unsigned long>(id), BOARD_NAME, connectivity_.DeviceName(),
                      peer.last_ping_us / 1000, audio_ready_ ? "true" : "false",
                      connectivity_.BatteryLevel(), screen_on_ ? "true" : "false");
        SendControl(link, hello, 0);
        return;
    }
    constexpr uint32_t ram = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const auto connectivity = connectivity_.GetStatus();
    char hello[950];
    std::snprintf(hello, sizeof(hello),
                  R"({"type":"hello","client":%lu,"board":"%s","device":"%s","version":"%s","uptime_ms":%lld,"reset_reason":%d,"internal_free":%u,"internal_min":%u,"internal_largest":%u,"psram_free":%u,"state":%d,"screen_on":%s,"audio_ready":%s,"wifi_connected":%s,"wifi_connecting":%s,"wifi_channel":%u,"wifi_connect_ms":%d,"mac_wifi_ready":%s,"ble_available":%s,"ble_connected":%s,"phone_ready":%s,"dropped_audio":%lu,"first_frame_ms":%ld,"battery_percent":%d})",
                  static_cast<unsigned long>(id), BOARD_NAME, wifi_.DeviceName(),
                  esp_app_get_description()->version, peer.last_ping_us / 1000, esp_reset_reason(),
                  heap_caps_get_free_size(ram),
                  heap_caps_get_minimum_free_size(ram), heap_caps_get_largest_free_block(ram),
                  heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                  Application::GetInstance().GetDeviceState(), screen_on_ ? "true" : "false",
                  audio_ready_ ? "true" : "false", connectivity.wifi_connected ? "true" : "false",
                  connectivity.wifi_connecting ? "true" : "false", connectivity.wifi_channel,
                  connectivity.wifi_connect_ms, GetPeer(Link::WiFi).host ? "true" : "false",
                  connectivity.ble_available ? "true" : "false",
                  connectivity.ble_connected ? "true" : "false", phone_ready_ ? "true" : "false",
                  static_cast<unsigned long>(dropped_packets_),
                  static_cast<long>(last_first_frame_ms_), connectivity_.BatteryLevel());
    SendControl(link, hello, 0);
}

void MacBridge::ProcessPending() {
    if (suspended_) {
        return;
    }
    if (standby_ && esp_timer_get_time() >= suspend_at_us_) {
        SetSuspended(true);
        return;
    }
    const auto revision = wifi_.Revision();
    if (wifi_revision_ != revision) {
        wifi_revision_ = revision;
        Disconnect(Link::WiFi);
    }
    const auto phone_revision = BadgePhone::Revision();
    if (phone_revision_ != phone_revision) {
        phone_revision_ = phone_revision;
        Disconnect(Link::Phone);
    }
    const bool was_preparing_playback = phase_ == Phase::PreparingPlayback;
    for (Link link : {Link::USB, Link::WiFi, Link::Phone}) {
        if (link == Link::USB && !driver_installed_) {
            continue;
        }
        uint8_t buf[256];
        for (int batch = 0; batch < 16; ++batch) {
            int bytes = 0;
            switch (link) {
                case Link::USB: bytes = usb_serial_jtag_read_bytes(buf, sizeof(buf), 0); break;
                case Link::WiFi: bytes = static_cast<int>(wifi_.Read(buf)); break;
                case Link::Phone: bytes = static_cast<int>(BadgePhone::Read(buf)); break;
            }
            if (bytes <= 0) {
                break;
            }
            for (int i = 0; i < bytes; ++i) {
                ReceiveByte(link, buf[i]);
            }
        }
        const auto& peer = GetPeer(link);
        if (link != Link::Phone && peer.host &&
            esp_timer_get_time() - peer.last_ping_us > kPeerTimeoutUs) {
            Disconnect(link);
        }
    }

    auto& app = Application::GetInstance();
    const int64_t now = esp_timer_get_time();
    FlushCapture(now);
    if (mode_ == Mode::Dictation && (phase_ == Phase::Starting || phase_ == Phase::Recording)) {
        if (dictation_button_down_ && !dictation_hold_ && now - capture_started_us_ >= 300000) {
            dictation_hold_ = true;
        }
        if (dictation_hold_ && capture_sent_ && !dictation_hold_sent_ &&
            SendControl(R"({"type":"capture_hold"})", session_)) {
            dictation_hold_sent_ = true;
        }
    }
    if (phase_ == Phase::Playing && now >= deadline_us_) {
        ESP_LOGW(kTag, "Playback ended without a stop frame");
        DrainPlayback(now);
    }
    if (phase_ == Phase::Draining) {
        if (app.GetAudioService().IsPlaybackIdle()) {
            Finish();
        } else if (now >= deadline_us_) {
            ESP_LOGW(kTag, "Playback drain timed out");
            Finish();
        }
    } else if (phase_ != Phase::Idle && now >= deadline_us_) {
        Finish(capture_sent_ || phase_ == Phase::Starting ? "语音会话超时" :
                                                         CaptureConnectionNotice(),
               true);
    } else if (release_us_ && now >= release_us_ && phase_ == Phase::Recording) {
        release_us_ = 0;
        app.StopListening();
    } else if (was_preparing_playback && phase_ == Phase::PreparingPlayback &&
               app.GetDeviceState() == kDeviceStateSpeaking) {
        // Let the application reset the decoder on the Speaking transition before accepting audio.
        char ready[64];
        std::snprintf(ready, sizeof(ready), R"({"type":"speaker_ready","window":%lu})",
                      static_cast<unsigned long>(speaker_buffered_ ? kSpeakerWindow : 0));
        if (SendControl(ready, session_)) {
            if (speaker_buffered_) {
                app.GetAudioService().SetPlaybackPrimingSize(kSpeakerPrime);
                speaker_credit_ = kSpeakerWindow;
            }
            phase_ = Phase::Playing;
            deadline_us_ = now + kPlaybackPacketTimeoutUs;
        }
    }
    if (phase_ == Phase::Playing && speaker_buffered_) {
        RefillSpeakerCredit();
    }
    if (auto update = balance_.TakeUpdate()) {
        dashboard_update_(*update);
    }
    BadgePhone::Poll();
}

void MacBridge::Disconnect(Link link) {
    if (link == Link::USB) {
        wifi_ca_.clear();
    } else if (link == Link::Phone) {
        phone_ready_ = false;
    }
    auto& peer = GetPeer(link);
    peer.host = 0;
    peer.received = 0;
    peer.discard_frame = false;
    if (capture_sent_ && active_link_ == link && phase_ != Phase::Idle) {
        Finish(link == Link::Phone ? "iPhone 已断开" : "Mac 听写已断开");
    }
}

void MacBridge::RefillSpeakerCredit() {
    const auto backlog = Application::GetInstance().GetAudioService().PlaybackBacklog();
    const uint32_t consumed = speaker_frames_ - std::min<size_t>(speaker_frames_, backlog);
    const uint32_t limit = consumed + kSpeakerWindow;
    if (limit < speaker_credit_ + kSpeakerCreditStep) {
        return;
    }
    char credit[64];
    std::snprintf(credit, sizeof(credit), R"({"type":"speaker_credit","limit":%lu})",
                  static_cast<unsigned long>(limit));
    if (SendControl(credit, session_)) {
        speaker_credit_ = limit;
    }
}

void MacBridge::DrainPlayback(int64_t now) {
    if (speaker_buffered_) {
        Application::GetInstance().GetAudioService().SetPlaybackPrimingSize(0);
    }
    phase_ = Phase::Draining;
    deadline_us_ = now + kPlaybackDrainTimeoutUs;
}

void MacBridge::Finish(const char* notice, bool notify_peer) {
    const bool was_dictating = mode_ == Mode::Dictation && phase_ != Phase::Idle;
    const bool was_listening = was_dictating && capture_sent_ && phase_ == Phase::Recording;
    if (phase_ != Phase::Idle) {
        auto& app = Application::GetInstance();
        app.GetAudioService().ResetDecoder();
        if (speaker_buffered_ && speaker_frames_ > 0) {
            ESP_LOGI(kTag, "Phone playback: frames=%lu underruns=%lu",
                     static_cast<unsigned long>(speaker_frames_),
                     static_cast<unsigned long>(speaker_underruns_));
        }
        if (notify_peer) {
            if (capture_sent_ && GetPeer(active_link_).host) {
                SendControl(R"({"type":"abort"})", session_);
            }
            if (mode_ == Mode::Assistant) {
                Board::GetInstance().GetDisplay()->SetChatMessage("assistant", "");
            }
        }
        app.SetDeviceState(kDeviceStateIdle);
    }
    channel_open_ = false;
    phase_ = Phase::Idle;
    waiting_for_wifi_ = false;
    capture_sent_ = false;
    capture_end_sent_ = false;
    dictation_button_down_ = false;
    dictation_hold_ = false;
    dictation_hold_sent_ = false;
    pending_frame_size_ = 0;
    if (pending_audio_) {
        xMessageBufferReset(pending_audio_);
    }
    speaker_buffered_ = false;
    speaker_credit_ = 0;
    speaker_frames_ = 0;
    speaker_underruns_ = 0;
    release_us_ = 0;
    if (was_dictating) {
        dictation_changed_(DictationState::Idle);
    }
    UpdateStandby();
    if (notice && *notice) {
        ShowNotice(notice);
    } else if (was_listening) {
        ShowNotice("听写已结束");
    }
}

void MacBridge::ShowNotice(std::string notice, int duration_ms) {
    Application::GetInstance().Schedule(
        [show = notice_, notice = std::move(notice), duration_ms]() {
            show(notice.c_str(), duration_ms);
        });
}
#endif
