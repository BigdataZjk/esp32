#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <span>

#include <esp_tls.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>

class BadgeConnectivity;

class MacWifiLink {
public:
    static constexpr size_t kKeySize = 32;

    explicit MacWifiLink(const BadgeConnectivity& connectivity) : connectivity_(connectivity) {}
    ~MacWifiLink();
    bool Start();
    void SetSuspended(bool suspended);
    bool SetPairingKey(const std::array<uint8_t, kKeySize>& key);
    bool Send(std::span<const uint8_t> data);
    size_t Read(std::span<uint8_t> output);
    uint32_t Revision() const { return revision_; }
    const char* DeviceName() const { return name_; }

private:
    void Run();
    void SetConnected(bool connected);
    void CloseClient();
    void AcceptClient(const std::array<uint8_t, kKeySize>& key);
    void HandleClient();
    bool StartServer();
    void StopServer();

    const BadgeConnectivity& connectivity_;
    std::mutex mutex_;
    StreamBufferHandle_t tx_ = nullptr;
    StreamBufferHandle_t rx_ = nullptr;
    TaskHandle_t worker_ = nullptr;
    std::atomic<bool> suspended_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> stopped_{false};
    std::atomic<uint32_t> revision_{0};
    bool connected_ = false;
    char name_[24] = {};
    std::array<uint8_t, kKeySize> key_{};
    uint32_t key_revision_ = 0;

    int listener_ = -1;
    esp_tls_t* tls_ = nullptr;
    int64_t handshake_deadline_ = 0;
    int64_t read_deadline_ = 0;
    bool advertised_ = false;
    std::array<uint8_t, 512> output_{};
    size_t output_size_ = 0;
    size_t output_offset_ = 0;
};
