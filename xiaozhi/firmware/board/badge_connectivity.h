#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class BadgeConnectivity {
public:
    static constexpr size_t kMaxEnterpriseCaBytes = 8192;

    enum class EnterpriseMethod { Peap, TtlsPap, TtlsMschapv2 };

    struct EnterpriseCredentials {
        EnterpriseMethod method;
        std::string username;
        std::string identity;
        std::string server;
        std::string ca;
        int64_t unix_time;
    };

    struct WifiSetupResult {
        uint32_t request = 0;
        bool connecting = false;
        bool connected = false;
        int reason = 0;
        int tls_alert = 0;
        int tls_rsa_peer_alert = 0;
        int tls_rsa_client_alert = 0;
        int tls_rsa_last_state = -1;
        int tls_rsa_server_version = 0;
        const char* tls_stage = nullptr;
        std::string network;
        std::string address;
        std::string error;
    };

    struct Status {
        bool wifi_enabled = true;
        bool wifi_available = true;
        bool wifi_connected = false;
        bool wifi_connecting = false;
        bool wifi_scanning = false;
        bool ble_enabled = true;
        bool ble_available = false;
        bool ble_connected = false;
        uint8_t wifi_channel = 0;
        int wifi_connect_ms = -1;
        uint32_t scan_revision = 0;
        std::string network;
        std::string address;
        std::string wifi_error;
        WifiSetupResult wifi_setup;
    };

    struct Network {
        std::string ssid;
        int rssi;
        bool secured;
        bool supported;
        bool enterprise;
        uint8_t channel = 0;
        std::array<uint8_t, 6> bssid{};
        bool saved = false;
    };

    void Start();
    void SetWifiEnabled(bool enabled);
    void SetStandby(bool standby);
    void SetSuspended(bool suspended);
    void SetDeepSuspended(bool deep_suspended);
    void RequestWifiReconnect();
    std::optional<uint32_t> ScanWifi();
    bool ConfigureWifi(const char* ssid, const char* password, uint32_t request = 0);
    bool ConfigureEnterpriseWifi(const char* ssid, const char* password,
                                 EnterpriseCredentials credentials, uint32_t request = 0);
    bool SaveEnterpriseProfile(std::string_view ssid, const EnterpriseCredentials& credentials);
    bool HasEnterpriseProfile(std::string_view ssid) const;
    bool HasSavedCredentials(std::string_view ssid, bool enterprise) const;
    bool ConnectSavedWifi(const char* ssid, bool enterprise, uint8_t channel = 0,
                          const std::array<uint8_t, 6>* bssid = nullptr);
    bool JoinEnterpriseWifi(const char* ssid, const char* username, const char* password);
    void SetBleEnabled(bool enabled);
    void SetBatteryLevel(int level) { battery_ = level; }
    int BatteryLevel() const { return battery_; }
    Status GetStatus();
    std::vector<Network> GetWifiNetworks(uint32_t* revision = nullptr);
    bool WifiConnected() const { return wifi_connected_; }
    const char* DeviceName() const { return device_name_; }

private:
    struct WifiProfile {
        std::string ssid;
        std::string password;
        std::optional<EnterpriseCredentials> enterprise;
        uint32_t request = 0;
        uint8_t channel = 0;
        bool pinned_rsa = false;
        std::array<uint8_t, 6> bssid{};
    };

    static WifiSetupResult PendingWifiSetup(const WifiProfile& profile);
    bool QueueWifi(WifiProfile profile);
    WifiProfile LoadInitialWifiProfile();
    std::optional<WifiProfile> FindVisibleSaved();
    void Run();
    bool InitializeWifi();
    void ScanNetworks(Status& status);

    std::mutex mutex_;
    TaskHandle_t worker_ = nullptr;
    Status status_;
    std::vector<Network> visible_networks_;
    char device_name_[24] = {};
    std::atomic<int> battery_{-1};
    std::atomic<bool> wifi_station_ready_{false};
    std::atomic<bool> wifi_reconnect_requested_{false};
    std::atomic<bool> wifi_connected_{false};
    std::atomic<bool> wifi_associated_{false};
    std::atomic<int64_t> wifi_associated_us_{0};
    std::atomic<bool> wifi_got_ip_{false};
    std::atomic<int> wifi_disconnect_reason_{0};
    std::atomic<bool> standby_{false};
    std::atomic<bool> suspended_{false};
    std::atomic<bool> deep_suspended_{false};
    esp_netif_t* station_ = nullptr;
    bool want_wifi_ = true;
    bool want_ble_ = true;
    bool scan_requested_ = false;
    WifiProfile pending_wifi_;
    WifiProfile saved_;
    WifiProfile attempt_;
    WifiProfile requested_;
    WifiProfile auto_requested_;
};
