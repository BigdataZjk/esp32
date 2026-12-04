#pragma once

#include "deepseek_balance.h"
#include "mac_wifi.h"
#include "protocol.h"

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/message_buffer.h>
#include <array>
#include <span>

class MacBridge : public Protocol {
public:
    enum class Mode { Assistant, Dictation };
    enum class DictationState { Idle, Connecting, Listening };

    MacBridge(std::function<void(const DeepSeekBalance::Update&)> dashboard_update,
              std::function<void(const char*, int)> notice,
              std::function<void(DictationState)> dictation_changed,
              std::function<void(const AudioStreamPacket::MicrophonePeaks&)> microphone_peaks,
              std::function<void(bool)> suspend_hardware,
              BadgeConnectivity& connectivity);
    ~MacBridge() override;

    uint32_t Begin(Mode mode);
    void ReleaseAssistant(uint32_t session);
    void ReleaseDictation(uint32_t session);
    void InterruptAssistantPlayback();
    void SetScreenOn(bool on);

    bool Start() override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override { return channel_open_; }
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    void SendStartListening(ListeningMode mode) override;
    void SendStopListening() override;
    void SendAbortSpeaking(AbortReason reason) override;
    void ProcessPending() override;

protected:
    bool SendText(const std::string& text) override;

private:
    enum class Link { USB, WiFi, Phone };
    enum class Phase { Idle, Starting, Recording, Waiting, PreparingPlayback, Playing, Draining };
    enum class Kind : uint8_t { Json = 1, Microphone = 2, Speaker = 3 };

    static constexpr size_t kMaxPayload = 2048;
    static constexpr size_t kMaxMicrophonePacket = 1275;
    static constexpr size_t kHeaderSize = 8;
    static constexpr size_t kFrameSize = kMaxPayload + kHeaderSize;
    static constexpr size_t kEncodedSize = kFrameSize + kFrameSize / 254 + 3;

    struct Peer {
        uint32_t host = 0;
        int64_t last_ping_us = 0;
        size_t received = 0;
        bool discard_frame = false;
        std::array<uint8_t, kEncodedSize> encoded_rx;
    };

    Peer& GetPeer(Link link) { return peers_[static_cast<size_t>(link)]; }
    bool Write(Link link, Kind kind, uint32_t session, std::span<const uint8_t> payload);
    bool SendControl(Link link, const char* json, uint32_t session);
    bool SendControl(const char* json, uint32_t session);
    void ReceiveByte(Link link, uint8_t byte);
    void ReceiveFrame(Link link, std::span<const uint8_t> frame);
    void ReceiveControl(Link link, uint32_t session, const cJSON* root);
    void ReceiveWifiCa(const cJSON* root);
    bool ReceiveWifiSetup(const cJSON* root, bool profile_only);
    void ReplyWifiInfo(std::string_view type, const cJSON* request);
    void SyncClock(Link link, const cJSON* root);
    void ReplyToPing(Link link, const cJSON* root);
    void UpdateStandby();
    void SetSuspended(bool suspended);
    void Disconnect(Link link);
    bool StartPeerCapture();
    void FlushCapture(int64_t now);
    const char* CaptureConnectionNotice();
    void RefillSpeakerCredit();
    void DrainPlayback(int64_t now);
    void Finish(const char* notice = nullptr, bool notify_peer = false);
    void ShowNotice(std::string notice, int duration_ms = 2700);

    std::function<void(const DeepSeekBalance::Update&)> dashboard_update_;
    std::function<void(const char*, int)> notice_;
    std::function<void(DictationState)> dictation_changed_;
    std::function<void(const AudioStreamPacket::MicrophonePeaks&)> microphone_peaks_;
    std::function<void(bool)> suspend_hardware_;
    BadgeConnectivity& connectivity_;
    MacWifiLink wifi_;
    DeepSeekBalance balance_;
    esp_timer_handle_t timer_ = nullptr;
    esp_timer_handle_t deep_suspend_timer_ = nullptr;
    bool driver_installed_ = false;
    bool audio_ready_ = false;
    bool channel_open_ = false;
    bool screen_on_ = true;
    bool standby_ = false;
    bool suspended_ = false;
    int64_t suspend_at_us_ = 0;
    uint32_t wifi_revision_ = 0;
    uint32_t phone_revision_ = 0;
    bool phone_ready_ = false;
    bool waiting_for_wifi_ = false;
    bool capture_sent_ = false;
    bool capture_end_sent_ = false;
    bool dictation_button_down_ = false;
    bool dictation_hold_ = false;
    bool dictation_hold_sent_ = false;
    bool speaker_buffered_ = false;
    uint32_t speaker_credit_ = 0;
    uint32_t speaker_frames_ = 0;
    uint32_t speaker_underruns_ = 0;
    uint32_t session_ = 0;
    uint32_t dropped_packets_ = 0;
    int32_t last_first_frame_ms_ = -1;
    int64_t capture_started_us_ = 0;
    int64_t last_audio_send_us_ = 0;
    MessageBufferHandle_t pending_audio_ = nullptr;
    size_t pending_frame_size_ = 0;
    std::array<uint8_t, kMaxMicrophonePacket> pending_frame_;
    Phase phase_ = Phase::Idle;
    Mode mode_ = Mode::Assistant;
    Link active_link_ = Link::USB;
    int64_t release_us_ = 0;
    int64_t deadline_us_ = 0;
    std::string wifi_ca_;
    std::array<Peer, 3> peers_{};
    std::array<uint8_t, kFrameSize> decoded_;
    std::array<uint8_t, kEncodedSize> encoded_tx_;
};
