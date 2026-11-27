#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "mac_wifi.h"

#include "application.h"
#include "badge_connectivity.h"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

#include <esp_mac.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <mbedtls/ssl_ciphersuites.h>
#include <mdns.h>
#include <nvs.h>

namespace {
constexpr uint16_t kPort = 29383;
constexpr char kName[] = "mac_wifi";
constexpr char kIdentity[] = "xiaozhi-mac";
constexpr char kService[] = "_xiaozhi-badge";
constexpr size_t kBufferSize = 4096;

bool Pending(int result) {
    return result == ESP_TLS_ERR_SSL_WANT_READ || result == ESP_TLS_ERR_SSL_WANT_WRITE;
}
}  // namespace

MacWifiLink::~MacWifiLink() {
    if (worker_) {
        stopping_ = true;
        xTaskNotifyGive(worker_);
        while (!stopped_) {
            vTaskDelay(1);
        }
    }
    if (tx_) {
        vStreamBufferDelete(tx_);
    }
    if (rx_) {
        vStreamBufferDelete(rx_);
    }
}

bool MacWifiLink::Start() {
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    std::snprintf(name_, sizeof(name_), "Xiaozhi-%02X%02X%02X%02X%02X%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    nvs_handle_t nvs;
    if (nvs_open(kName, NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = key_.size();
        if (nvs_get_blob(nvs, "psk", key_.data(), &size) == ESP_OK && size == key_.size()) {
            ++key_revision_;
        }
        nvs_close(nvs);
    }
    tx_ = xStreamBufferCreate(kBufferSize, 1);
    rx_ = xStreamBufferCreate(kBufferSize, 1);
    return tx_ && rx_ &&
           xTaskCreate([](void* context) { static_cast<MacWifiLink*>(context)->Run(); },
                       kName, 6144, this, 4, &worker_) == pdPASS;
}

bool MacWifiLink::SetPairingKey(const std::array<uint8_t, kKeySize>& key) {
    if (!worker_ || std::none_of(key.begin(), key.end(), [](uint8_t byte) { return byte != 0; })) {
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        if (key_revision_ && key_ == key) {
            return true;
        }
    }
    nvs_handle_t nvs;
    if (nvs_open(kName, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }
    const bool saved = nvs_set_blob(nvs, "psk", key.data(), key.size()) == ESP_OK &&
                       nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    if (saved) {
        std::lock_guard lock(mutex_);
        key_ = key;
        ++key_revision_;
    }
    return saved;
}

void MacWifiLink::SetSuspended(bool suspended) {
    if (suspended_.exchange(suspended) != suspended && worker_) {
        xTaskNotifyGive(worker_);
    }
}

bool MacWifiLink::Send(std::span<const uint8_t> data) {
    std::lock_guard lock(mutex_);
    return connected_ && xStreamBufferSpacesAvailable(tx_) >= data.size() &&
           xStreamBufferSend(tx_, data.data(), data.size(), 0) == data.size();
}

size_t MacWifiLink::Read(std::span<uint8_t> output) {
    std::lock_guard lock(mutex_);
    return connected_ ? xStreamBufferReceive(rx_, output.data(), output.size(), 0) : 0;
}

void MacWifiLink::SetConnected(bool connected) {
    std::lock_guard lock(mutex_);
    if (connected_ != connected) {
        xStreamBufferReset(tx_);
        xStreamBufferReset(rx_);
        connected_ = connected;
        ++revision_;
    }
}

bool MacWifiLink::StartServer() {
    listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener_ < 0) {
        return false;
    }
    const int enabled = 1;
    setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(kPort);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (fcntl(listener_, F_SETFL, O_NONBLOCK) < 0 ||
        bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0 ||
        listen(listener_, 1) < 0) {
        StopServer();
        return false;
    }
    if (mdns_init() == ESP_OK) {
        advertised_ = mdns_hostname_set(name_) == ESP_OK &&
                      mdns_service_add(name_, kService, "_tcp", kPort, nullptr, 0) == ESP_OK;
        if (!advertised_) {
            mdns_free();
        }
    }
    return true;
}

void MacWifiLink::StopServer() {
    CloseClient();
    if (listener_ >= 0) {
        close(listener_);
        listener_ = -1;
    }
    if (advertised_) {
        mdns_free();
        advertised_ = false;
    }
}

void MacWifiLink::AcceptClient(const std::array<uint8_t, kKeySize>& key) {
    const int client = accept(listener_, nullptr, nullptr);
    if (client < 0) {
        return;
    }
    const int enabled = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
    if (fcntl(client, F_SETFL, O_NONBLOCK) < 0) {
        close(client);
        return;
    }
    tls_ = esp_tls_init();
    if (!tls_) {
        close(client);
        return;
    }
    const psk_hint_key_t psk = {.key = key.data(), .key_size = key.size(), .hint = kIdentity};
    static const int ciphers[] = {MBEDTLS_TLS_PSK_WITH_AES_128_GCM_SHA256, 0};
    esp_tls_cfg_server_t config = {};
    config.psk_hint_key = &psk;
    config.ciphersuites_list = ciphers;
    config.tls_version = ESP_TLS_VER_TLS_1_2;
    if (esp_tls_server_session_init(&config, client, tls_) != ESP_OK) {
        esp_tls_conn_destroy(tls_);
        tls_ = nullptr;
        return;
    }
    handshake_deadline_ = esp_timer_get_time() + 3000000;
}

void MacWifiLink::CloseClient() {
    if (!tls_) {
        return;
    }
    SetConnected(false);
    esp_tls_server_session_delete(tls_);
    tls_ = nullptr;
    handshake_deadline_ = 0;
    output_size_ = 0;
    output_offset_ = 0;
}

void MacWifiLink::HandleClient() {
    const int64_t now = esp_timer_get_time();
    if (handshake_deadline_) {
        const int result = esp_tls_server_session_continue_async(tls_);
        if (result == 0) {
            handshake_deadline_ = 0;
            read_deadline_ = now + 4500000;
            SetConnected(true);
        } else if (!Pending(result) || now > handshake_deadline_) {
            CloseClient();
        }
        return;
    }

    uint8_t input[512];
    const int received = esp_tls_conn_read(tls_, input, sizeof(input));
    if (received > 0) {
        bool accepted;
        {
            std::lock_guard lock(mutex_);
            accepted = xStreamBufferSend(rx_, input, received, 0) == static_cast<size_t>(received);
        }
        if (!accepted) {
            CloseClient();
            return;
        }
        read_deadline_ = now + 4500000;
        Application::GetInstance().NotifyProtocolPending();
    } else if (!Pending(received) || now > read_deadline_) {
        CloseClient();
        return;
    }

    if (output_size_ == output_offset_) {
        std::lock_guard lock(mutex_);
        output_size_ = xStreamBufferReceive(tx_, output_.data(), output_.size(), 0);
        output_offset_ = 0;
    }
    if (output_size_) {
        const int sent = esp_tls_conn_write(tls_, output_.data() + output_offset_,
                                            output_size_ - output_offset_);
        if (sent > 0) {
            output_offset_ += sent;
        } else if (!Pending(sent)) {
            CloseClient();
        }
    }
}

void MacWifiLink::Run() {
    std::array<uint8_t, kKeySize> key{};
    uint32_t key_revision = 0;
    while (!stopping_) {
        if (suspended_) {
            StopServer();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        bool key_changed = false;
        {
            std::lock_guard lock(mutex_);
            if (key_revision != key_revision_) {
                key_changed = true;
                key_revision = key_revision_;
                key = key_;
            }
        }
        if (key_changed) {
            CloseClient();
        }
        if (!key_revision || !connectivity_.WifiConnected()) {
            StopServer();
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(150));
            continue;
        }
        if (listener_ < 0 && !StartServer()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }
        if (tls_) {
            HandleClient();
        } else {
            AcceptClient(key);
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }
    StopServer();
    stopped_ = true;
    vTaskDelete(nullptr);
}
#endif
