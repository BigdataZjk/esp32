#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "badge_connectivity.h"

#include "badge_phone.h"
#include "cjson_utils.h"
#include "enterprise/tls.h"
#include "settings.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/time.h>
#include <utility>

#include <esp_app_desc.h>
#include <esp_eap_client.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <host/ble_hs.h>
#include <host/util/util.h>
#include <mbedtls/ssl.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include <services/bas/ble_svc_bas.h>
#include <services/dis/ble_svc_dis.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>
#include <ssid_manager.h>

#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
extern "C" int (*esp_crt_bundle_attach_fn)(void* config);
#endif

namespace {
constexpr char kTag[] = "BadgeConnectivity";
constexpr int64_t kConnectTimeoutUs = 15000000;
constexpr int64_t kEnterpriseTimeoutUs = 37000000;
constexpr int64_t kRetryDelayUs = 5000000;
constexpr int64_t kSuspendedRetryDelayUs = 60000000;
constexpr uint16_t kWifiListenInterval = 15;
constexpr uint16_t kNoConnection = BLE_HS_CONN_HANDLE_NONE;
constexpr uint32_t kPinNotChecked = UINT32_MAX;
constexpr char kEnterpriseNamespace[] = "badge_eap";
constexpr char kPreferredEnterpriseKey[] = "preferred";
constexpr int64_t kMinEnterpriseTime = 1704067200;
constexpr int64_t kMaxEnterpriseTime = 4102444800;
std::atomic<uint32_t> enterprise_pin_flags{kPinNotChecked};
std::atomic<bool> enterprise_leaf_pin{false};
std::atomic<bool> ble_enabled{false};
std::atomic<bool> ble_low_power{false};
std::atomic<bool> ble_synced{false};
std::atomic<uint16_t> ble_connection{kNoConnection};
uint8_t ble_address_type;

void Advertise();

void UpdateBleConnParams(uint16_t conn_handle, bool low_power) {
    if (conn_handle == kNoConnection) {
        return;
    }
    ble_gap_upd_params params = {};
    if (low_power) {
        params.itvl_min = 60;   // 75 ms
        params.itvl_max = 120;  // 150 ms
        params.latency = 4;
        params.supervision_timeout = 500;  // 5 s
    } else {
        params.itvl_min = 12;   // 15 ms
        params.itvl_max = 24;   // 30 ms
        params.latency = 0;
        params.supervision_timeout = 400;  // 4 s
    }
    ble_gap_update_params(conn_handle, &params);
}

int BleEvent(ble_gap_event* event, void*) {
    const int phone_result = BadgePhone::HandleEvent(*event);
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                ble_connection = event->connect.conn_handle;
                if (!ble_enabled) {
                    ble_gap_terminate(ble_connection, BLE_ERR_REM_USER_CONN_TERM);
                } else {
                    UpdateBleConnParams(ble_connection, ble_low_power);
                }
            } else {
                Advertise();
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            ble_connection = kNoConnection;
            Advertise();
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            Advertise();
            break;
        default:
            break;
    }
    return phone_result;
}

void Advertise() {
    if (!ble_synced || !ble_enabled || ble_connection != kNoConnection || ble_gap_adv_active()) {
        return;
    }
    ble_uuid16_t battery_service = BLE_UUID16_INIT(BLE_SVC_BAS_UUID16);
    const auto* name = ble_svc_gap_device_name();
    ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &battery_service;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    BadgePhone::AdvertiseService(fields);
    ble_hs_adv_fields response = {};
    response.name = reinterpret_cast<const uint8_t*>(name);
    response.name_len = std::strlen(name);
    response.name_is_complete = 1;
    ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (ble_low_power) {
        params.itvl_min = 800;   // 500 ms
        params.itvl_max = 1200;  // 750 ms
    } else {
        params.itvl_min = 160;   // 100 ms
        params.itvl_max = 240;   // 150 ms
    }
    if (ble_gap_adv_set_fields(&fields) == 0 && ble_gap_adv_rsp_set_fields(&response) == 0) {
        ble_gap_adv_start(ble_address_type, nullptr, BLE_HS_FOREVER, &params, BleEvent, nullptr);
    }
}

bool StartBle(const char* name) {
    if (nimble_port_init() != ESP_OK) {
        return false;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_bas_init();
    ble_svc_dis_init();
    const bool phone_ready = BadgePhone::Initialize();
    if (!phone_ready) {
        ESP_LOGW(kTag, "iPhone BLE service unavailable");
    }
    BadgePhone::SetEnabled(phone_ready);
    ble_svc_gap_device_name_set(name);
    ble_svc_dis_manufacturer_name_set("Waveshare");
    ble_svc_dis_model_number_set("ESP32-S3-Touch-AMOLED-1.75C");
    ble_svc_dis_firmware_revision_set(esp_app_get_description()->version);
    ble_hs_cfg.sync_cb = [] {
        ble_synced = ble_hs_util_ensure_addr(0) == 0 &&
                     ble_hs_id_infer_auto(0, &ble_address_type) == 0;
        Advertise();
    };
    ble_hs_cfg.reset_cb = [](int) {
        BadgePhone::Reset();
        ble_synced = false;
        ble_connection = kNoConnection;
    };
    nimble_port_freertos_init([](void*) {
        nimble_port_run();
        // StopBle owns the task handle until the host has stopped.
        vTaskSuspend(nullptr);
    });
    return true;
}

void SetBleAdvertising(bool enabled) {
    ble_enabled = enabled;
    if (enabled) {
        Advertise();
    } else if (ble_synced) {
        ble_gap_adv_stop();
        const uint16_t connection = ble_connection;
        if (connection != kNoConnection) {
            ble_gap_terminate(connection, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
}

bool EnterpriseAuthMode(wifi_auth_mode_t auth) {
    return auth == WIFI_AUTH_WPA2_ENTERPRISE || auth == WIFI_AUTH_WPA3_ENTERPRISE ||
           auth == WIFI_AUTH_WPA2_WPA3_ENTERPRISE;
}

bool SupportedAuthMode(wifi_auth_mode_t auth) {
    switch (auth) {
        case WIFI_AUTH_OPEN:
        case WIFI_AUTH_WPA_PSK:
        case WIFI_AUTH_WPA2_PSK:
        case WIFI_AUTH_WPA_WPA2_PSK:
        case WIFI_AUTH_WPA3_PSK:
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return true;
        default:
            return EnterpriseAuthMode(auth);
    }
}

std::string EnterpriseProfileKey(std::string_view ssid) {
    char key[12];
    const auto hash = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(ssid.data()), ssid.size());
    std::snprintf(key, sizeof(key), "eap%08lx", static_cast<unsigned long>(hash));
    return key;
}

bool ValidEnterpriseProfile(std::string_view ssid,
                            const BadgeConnectivity::EnterpriseCredentials& credentials) {
    return !ssid.empty() && ssid.size() <= 32 && credentials.identity.size() <= 127 &&
           !credentials.server.empty() && credentials.server.size() <= 253 &&
           credentials.ca.size() <= BadgeConnectivity::kMaxEnterpriseCaBytes &&
           credentials.unix_time >= kMinEnterpriseTime && credentials.unix_time < kMaxEnterpriseTime;
}

bool ValidEnterpriseLogin(std::string_view username, std::string_view password) {
    return !username.empty() && username.size() <= 127 && !password.empty() &&
           password.size() <= 128;
}

struct StoredEnterpriseProfile {
    std::string ssid;
    BadgeConnectivity::EnterpriseCredentials credentials;
    std::string password;
    uint8_t channel = 0;
    bool pinned_rsa = false;
};

std::optional<StoredEnterpriseProfile> ReadEnterpriseProfile(const char* key) {
    nvs_handle_t handle;
    if (nvs_open(kEnterpriseNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return std::nullopt;
    }
    size_t size = 0;
    std::string data;
    if (nvs_get_blob(handle, key, nullptr, &size) == ESP_OK && size > 0 &&
        size <= 6 * (BadgeConnectivity::kMaxEnterpriseCaBytes + 700)) {
        data.resize(size);
        if (nvs_get_blob(handle, key, data.data(), &size) != ESP_OK) {
            data.clear();
        }
    }
    nvs_close(handle);
    CJsonUniquePtr root(cJSON_ParseWithLengthOpts(data.c_str(), data.size() + 1, nullptr, true));
    const auto* name = cJSON_GetObjectItemCaseSensitive(root.get(), "ssid");
    const auto* method = cJSON_GetObjectItemCaseSensitive(root.get(), "method");
    const auto* identity = cJSON_GetObjectItemCaseSensitive(root.get(), "identity");
    const auto* server = cJSON_GetObjectItemCaseSensitive(root.get(), "server");
    const auto* ca = cJSON_GetObjectItemCaseSensitive(root.get(), "ca");
    const auto* time = cJSON_GetObjectItemCaseSensitive(root.get(), "time");
    const auto* username = cJSON_GetObjectItemCaseSensitive(root.get(), "username");
    const auto* password = cJSON_GetObjectItemCaseSensitive(root.get(), "password");
    const auto* channel = cJSON_GetObjectItemCaseSensitive(root.get(), "channel");
    using Method = BadgeConnectivity::EnterpriseMethod;
    if (!cJSON_IsString(name) || !cJSON_IsNumber(method) ||
        method->valuedouble != method->valueint ||
        method->valueint < static_cast<int>(Method::Peap) ||
        method->valueint > static_cast<int>(Method::TtlsMschapv2) || !cJSON_IsString(identity) ||
        !cJSON_IsString(server) || !cJSON_IsString(ca) || !cJSON_IsNumber(time) ||
        time->valuedouble < kMinEnterpriseTime || time->valuedouble >= kMaxEnterpriseTime) {
        return std::nullopt;
    }
    if ((username || password) &&
        (!cJSON_IsString(username) || !cJSON_IsString(password) ||
         !ValidEnterpriseLogin(username->valuestring, password->valuestring))) {
        return std::nullopt;
    }
    StoredEnterpriseProfile profile = {
        name->valuestring,
        {static_cast<Method>(method->valueint), username ? username->valuestring : "",
         identity->valuestring, server->valuestring, ca->valuestring,
         static_cast<int64_t>(time->valuedouble)},
        password ? password->valuestring : "",
    };
    if (!ValidEnterpriseProfile(profile.ssid, profile.credentials)) {
        return std::nullopt;
    }
    if (cJSON_IsNumber(channel) && channel->valueint >= 1 && channel->valueint <= 13 &&
        channel->valuedouble == channel->valueint) {
        profile.channel = channel->valueint;
    }
    profile.pinned_rsa = profile.credentials.method == Method::Peap &&
                         !profile.credentials.ca.empty() &&
                         cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root.get(), "pinned_rsa"));
    return profile;
}

bool WriteEnterpriseProfile(const char* key, std::string_view ssid,
                            const BadgeConnectivity::EnterpriseCredentials& credentials,
                            const std::string& password = {}, uint8_t channel = 0,
                            bool pinned_rsa = false) {
    if (!ValidEnterpriseProfile(ssid, credentials) ||
        (!password.empty() && !ValidEnterpriseLogin(credentials.username, password))) {
        return false;
    }
    CJsonUniquePtr profile(cJSON_CreateObject());
    const auto name = std::string(ssid);
    if (!profile || !cJSON_AddStringToObject(profile.get(), "ssid", name.c_str()) ||
        !cJSON_AddNumberToObject(profile.get(), "method", static_cast<int>(credentials.method)) ||
        !cJSON_AddStringToObject(profile.get(), "identity", credentials.identity.c_str()) ||
        !cJSON_AddStringToObject(profile.get(), "server", credentials.server.c_str()) ||
        !cJSON_AddStringToObject(profile.get(), "ca", credentials.ca.c_str()) ||
        !cJSON_AddNumberToObject(profile.get(), "time",
                                 static_cast<double>(credentials.unix_time))) {
        return false;
    }
    if (!password.empty() &&
        (!cJSON_AddStringToObject(profile.get(), "username", credentials.username.c_str()) ||
         !cJSON_AddStringToObject(profile.get(), "password", password.c_str()) ||
         !cJSON_AddNumberToObject(profile.get(), "channel", channel) ||
         !cJSON_AddBoolToObject(profile.get(), "pinned_rsa", pinned_rsa))) {
        return false;
    }
    CJsonStringUniquePtr data(cJSON_PrintUnformatted(profile.get()));
    nvs_handle_t handle;
    if (!data || nvs_open(kEnterpriseNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    const bool saved = nvs_set_blob(handle, key, data.get(), std::strlen(data.get())) == ESP_OK &&
                       nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return saved;
}

constexpr char kEnterpriseListKey[] = "ssids";
constexpr size_t kMaxSavedEnterpriseSsids = 8;

std::optional<StoredEnterpriseProfile> ReadEnterpriseLoginProfile(std::string_view ssid) {
    auto profile = ReadEnterpriseProfile(EnterpriseProfileKey(ssid).c_str());
    if (profile && profile->ssid == ssid && !profile->password.empty()) {
        return profile;
    }
    profile = ReadEnterpriseProfile(kPreferredEnterpriseKey);
    if (profile && profile->ssid == ssid && !profile->password.empty()) {
        return profile;
    }
    return std::nullopt;
}

std::vector<std::string> LoadEnterpriseSsids() {
    std::vector<std::string> result;
    nvs_handle_t handle;
    if (nvs_open(kEnterpriseNamespace, NVS_READONLY, &handle) == ESP_OK) {
        size_t size = 0;
        if (nvs_get_blob(handle, kEnterpriseListKey, nullptr, &size) == ESP_OK && size > 0 &&
            size <= 1024) {
            std::string data(size, '\0');
            if (nvs_get_blob(handle, kEnterpriseListKey, data.data(), &size) == ESP_OK) {
                CJsonUniquePtr root(
                    cJSON_ParseWithLengthOpts(data.c_str(), data.size() + 1, nullptr, true));
                if (cJSON_IsArray(root.get())) {
                    for (const cJSON* item = root->child; item; item = item->next) {
                        if (cJSON_IsString(item) && item->valuestring[0]) {
                            result.emplace_back(item->valuestring);
                        }
                    }
                }
            }
        }
        nvs_close(handle);
    }
    if (auto legacy = ReadEnterpriseProfile(kPreferredEnterpriseKey);
        legacy && !legacy->password.empty() &&
        std::find(result.begin(), result.end(), legacy->ssid) == result.end()) {
        result.push_back(std::move(legacy->ssid));
    }
    return result;
}

void RememberEnterpriseSsid(std::string_view ssid) {
    if (ssid.empty() || ssid.size() > 32) {
        return;
    }
    auto list = LoadEnterpriseSsids();
    list.erase(std::remove(list.begin(), list.end(), ssid), list.end());
    list.insert(list.begin(), std::string(ssid));
    if (list.size() > kMaxSavedEnterpriseSsids) {
        list.resize(kMaxSavedEnterpriseSsids);
    }
    CJsonUniquePtr array(cJSON_CreateArray());
    if (!array) {
        return;
    }
    for (const auto& name : list) {
        cJSON_AddItemToArray(array.get(), cJSON_CreateString(name.c_str()));
    }
    CJsonStringUniquePtr data(cJSON_PrintUnformatted(array.get()));
    nvs_handle_t handle;
    if (!data || nvs_open(kEnterpriseNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_blob(handle, kEnterpriseListKey, data.get(), std::strlen(data.get())) == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

std::optional<BadgeConnectivity::EnterpriseCredentials> ReadEnterpriseTrust(std::string_view ssid) {
    auto profile = ReadEnterpriseProfile(EnterpriseProfileKey(ssid).c_str());
    if (!profile || profile->ssid != ssid) {
        profile = ReadEnterpriseProfile(kPreferredEnterpriseKey);
    }
    if (profile && profile->ssid == ssid) {
        return std::move(profile->credentials);
    }
    return std::nullopt;
}

#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
int VerifyEnterpriseServer(void* context, mbedtls_x509_crt* remote, int depth, uint32_t* flags) {
    if (depth != 0) {
        return 0;
    }
    const auto* expected = static_cast<const mbedtls_x509_crt*>(context);
    if (remote->raw.len == expected->raw.len &&
        std::memcmp(remote->raw.p, expected->raw.p, expected->raw.len) == 0) {
        *flags &= ~static_cast<uint32_t>(MBEDTLS_X509_BADCERT_NOT_TRUSTED);
    } else {
        *flags |= MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    }
    enterprise_pin_flags = *flags;
    return 0;
}

int AttachEnterpriseTrust(void* context) {
    auto* config = static_cast<mbedtls_ssl_config*>(context);
    auto* certificate = config->MBEDTLS_PRIVATE(ca_chain);
    if (!certificate || !certificate->raw.p || !certificate->raw.len) {
        return ESP_ERR_INVALID_STATE;
    }
    if (badge_eap_is_leaf(certificate)) {
        enterprise_leaf_pin = true;
        mbedtls_ssl_conf_verify(config, VerifyEnterpriseServer, certificate);
    }
    return ESP_OK;
}
#endif

bool ConfigureEnterpriseTrust(const std::string& certificate) {
    if (esp_eap_client_use_default_cert_bundle(true) != ESP_OK) {
        return false;
    }
    if (certificate.empty()) {
        return true;
    }
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    if (esp_eap_client_set_ca_cert(reinterpret_cast<const uint8_t*>(certificate.c_str()),
                                   certificate.size() + 1) != ESP_OK) {
        return false;
    }
    // The ESP-IDF EAP hook runs after the supplicant loads the supplied certificate.
    esp_crt_bundle_attach_fn = AttachEnterpriseTrust;
    return true;
#else
    return false;
#endif
}

bool ConfigureEap(const BadgeConnectivity::EnterpriseCredentials& credentials,
                  const std::string& password, const std::string& ca) {
    using Method = BadgeConnectivity::EnterpriseMethod;
    const bool peap = credentials.method == Method::Peap;
    const auto inner = credentials.method == Method::TtlsPap ? ESP_EAP_TTLS_PHASE2_PAP
                                                             : ESP_EAP_TTLS_PHASE2_MSCHAPV2;
    const auto& outer_identity = credentials.identity.empty() ? credentials.username : credentials.identity;
    const auto* identity = reinterpret_cast<const uint8_t*>(outer_identity.data());
    const auto* username = reinterpret_cast<const uint8_t*>(credentials.username.data());
    const auto* secret = reinterpret_cast<const uint8_t*>(password.data());
    if (credentials.unix_time > std::time(nullptr)) {
        const timeval now = {static_cast<time_t>(credentials.unix_time), 0};
        if (settimeofday(&now, nullptr) != 0) {
            return false;
        }
    }
    return esp_eap_client_set_identity(identity, outer_identity.size()) == ESP_OK &&
           esp_eap_client_set_username(username, credentials.username.size()) == ESP_OK &&
           esp_eap_client_set_password(secret, password.size()) == ESP_OK &&
           esp_eap_client_set_eap_methods(peap ? ESP_EAP_TYPE_PEAP : ESP_EAP_TYPE_TTLS) == ESP_OK &&
           (peap || esp_eap_client_set_ttls_phase2_method(inner) == ESP_OK) &&
           esp_eap_client_set_domain_name(credentials.server.c_str()) == ESP_OK &&
           esp_eap_client_set_disable_time_check(false) == ESP_OK &&
           ConfigureEnterpriseTrust(ca) &&
           esp_wifi_sta_enterprise_enable() == ESP_OK;
}

const char* ConnectionError(bool enterprise, bool pinned_rsa, bool associated, int reason) {
    if (associated) {
        return "Wi-Fi 已认证，未获取到 IP 地址";
    }
    if (enterprise && badge_eap_tunnel_established()) {
        return "企业网证书已验证，账号认证未完成";
    }
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return "未找到该 Wi-Fi，请检查信号和 2.4 GHz";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "设备与该 Wi-Fi 的安全模式不兼容";
        default:
            break;
    }
    if (enterprise) {
        const uint32_t flags = enterprise_pin_flags;
        if (flags != kPinNotChecked && flags != 0) {
            return "企业网服务器证书校验失败，请检查认证配置";
        }
        if (flags == 0) {
            return "企业网证书已验证，后续认证未完成";
        }
        if (pinned_rsa || badge_eap_peer_alert()) {
            return "企业网 TLS 握手未完成，请检查服务器兼容性";
        }
        return "企业网认证未完成，请检查网络和认证配置";
    }
    if (reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
        reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_802_1X_AUTH_FAILED) {
        return "密码或认证失败";
    }
    return "连接失败，请检查网络";
}
}  // namespace

void BadgeConnectivity::Start() {
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    std::snprintf(device_name_, sizeof(device_name_), "Xiaozhi-%02X%02X%02X%02X%02X%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    Settings settings("badge", false);
    status_.wifi_enabled = want_wifi_ = settings.GetBool("wifi", true);
    status_.ble_enabled = want_ble_ = settings.GetBool("ble", true);
    xTaskCreate([](void* arg) { static_cast<BadgeConnectivity*>(arg)->Run(); },
                "badge_network", 5120, this, 3, &worker_);
}

void BadgeConnectivity::SetWifiEnabled(bool enabled) {
    std::lock_guard lock(mutex_);
    want_wifi_ = enabled;
    if (worker_) {
        xTaskNotifyGive(worker_);
    }
}

void BadgeConnectivity::SetStandby(bool standby) {
    if (standby_.exchange(standby) != standby && worker_) {
        xTaskNotifyGive(worker_);
    }
}

void BadgeConnectivity::SetSuspended(bool suspended) {
    if (suspended_.exchange(suspended) != suspended && worker_) {
        xTaskNotifyGive(worker_);
    }
}

void BadgeConnectivity::SetDeepSuspended(bool deep_suspended) {
    if (deep_suspended_.exchange(deep_suspended) != deep_suspended && worker_) {
        xTaskNotifyGive(worker_);
    }
}

void BadgeConnectivity::RequestWifiReconnect() {
    wifi_reconnect_requested_ = true;
    if (worker_) {
        xTaskNotifyGive(worker_);
    }
}

std::optional<uint32_t> BadgeConnectivity::ScanWifi() {
    std::lock_guard lock(mutex_);
    if (!worker_ || suspended_ || !want_wifi_ || !status_.wifi_available) {
        return std::nullopt;
    }
    scan_requested_ = true;
    xTaskNotifyGive(worker_);
    return status_.scan_revision;
}

bool BadgeConnectivity::ConfigureWifi(const char* ssid, const char* password, uint32_t request) {
    const auto ssid_bytes = std::strlen(ssid);
    const auto password_bytes = std::strlen(password);
    const bool hex_key = password_bytes == 64 &&
        std::all_of(password, password + password_bytes, [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        });
    if (ssid_bytes == 0 || ssid_bytes > 32 ||
        (password_bytes != 0 && (password_bytes < 8 || (password_bytes > 63 && !hex_key)))) {
        return false;
    }
    return QueueWifi({ssid, password, std::nullopt, request});
}

bool BadgeConnectivity::ConfigureEnterpriseWifi(const char* ssid, const char* password,
                                                EnterpriseCredentials credentials,
                                                uint32_t request) {
    if (!ValidEnterpriseLogin(credentials.username, password) ||
        !ValidEnterpriseProfile(ssid, credentials)) {
        return false;
    }
    return QueueWifi({ssid, password, std::move(credentials), request});
}

bool BadgeConnectivity::SaveEnterpriseProfile(std::string_view ssid,
                                              const EnterpriseCredentials& credentials) {
    const auto key = EnterpriseProfileKey(ssid);
    if (auto existing = ReadEnterpriseLoginProfile(ssid)) {
        EnterpriseCredentials merged = credentials;
        merged.username = existing->credentials.username;
        return WriteEnterpriseProfile(key.c_str(), ssid, merged, existing->password,
                                      existing->channel, existing->pinned_rsa);
    }
    return WriteEnterpriseProfile(key.c_str(), ssid, credentials);
}

bool BadgeConnectivity::HasEnterpriseProfile(std::string_view ssid) const {
    return ReadEnterpriseTrust(ssid).has_value();
}

bool BadgeConnectivity::HasSavedCredentials(std::string_view ssid, bool enterprise) const {
    if (ssid.empty()) {
        return false;
    }
    if (enterprise) {
        return ReadEnterpriseLoginProfile(ssid).has_value();
    }
    const auto& list = SsidManager::GetInstance().GetSsidList();
    return std::any_of(list.begin(), list.end(),
                       [ssid](const auto& item) { return item.ssid == ssid; });
}

bool BadgeConnectivity::ConnectSavedWifi(const char* ssid, bool enterprise, uint8_t channel,
                                         const std::array<uint8_t, 6>* bssid) {
    if (!ssid || !ssid[0]) {
        return false;
    }
    WifiProfile profile;
    if (enterprise) {
        auto stored = ReadEnterpriseLoginProfile(ssid);
        if (!stored) {
            return false;
        }
        profile.ssid = std::move(stored->ssid);
        profile.password = std::move(stored->password);
        profile.enterprise = std::move(stored->credentials);
        profile.channel = channel ? channel : stored->channel;
        profile.pinned_rsa = stored->pinned_rsa;
    } else {
        const auto& list = SsidManager::GetInstance().GetSsidList();
        const auto found = std::find_if(list.begin(), list.end(),
                                        [ssid](const auto& item) { return item.ssid == ssid; });
        if (found == list.end()) {
            return false;
        }
        profile.ssid = found->ssid;
        profile.password = found->password;
        profile.channel = channel ? channel : found->channel;
    }
    if (bssid) {
        profile.bssid = *bssid;
    }
    return QueueWifi(std::move(profile));
}

bool BadgeConnectivity::JoinEnterpriseWifi(const char* ssid, const char* username,
                                           const char* password) {
    auto profile = ReadEnterpriseTrust(ssid);
    if (!profile) {
        return false;
    }
    profile->username = username;
    return ConfigureEnterpriseWifi(ssid, password, std::move(*profile));
}

BadgeConnectivity::WifiSetupResult BadgeConnectivity::PendingWifiSetup(const WifiProfile& profile) {
    WifiSetupResult setup;
    setup.request = profile.request;
    setup.connecting = true;
    setup.network = profile.ssid;
    return setup;
}

bool BadgeConnectivity::QueueWifi(WifiProfile profile) {
    if (!worker_ || suspended_) {
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        if (profile.channel == 0) {
            const auto found = std::find_if(
                visible_networks_.begin(), visible_networks_.end(),
                [&profile](const Network& net) { return net.ssid == profile.ssid; });
            if (found != visible_networks_.end()) {
                profile.channel = found->channel;
                profile.bssid = found->bssid;
            }
        }
        want_wifi_ = true;
        pending_wifi_ = std::move(profile);
        status_.wifi_setup = PendingWifiSetup(pending_wifi_);
    }
    xTaskNotifyGive(worker_);
    return true;
}

void BadgeConnectivity::SetBleEnabled(bool enabled) {
    std::lock_guard lock(mutex_);
    want_ble_ = enabled;
    if (worker_) {
        xTaskNotifyGive(worker_);
    }
}

BadgeConnectivity::Status BadgeConnectivity::GetStatus() {
    std::lock_guard lock(mutex_);
    return status_;
}

std::vector<BadgeConnectivity::Network> BadgeConnectivity::GetWifiNetworks(uint32_t* revision) {
    std::lock_guard lock(mutex_);
    if (revision) {
        *revision = status_.scan_revision;
    }
    return visible_networks_;
}

bool BadgeConnectivity::InitializeWifi() {
    auto error = esp_netif_init();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) {
        return false;
    }
    error = esp_event_loop_create_default();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) {
        return false;
    }
    station_ = esp_netif_create_default_wifi_sta();
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    config.nvs_enable = false;
    if (esp_wifi_init(&config) != ESP_OK || esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) {
        return false;
    }
    esp_netif_set_hostname(station_, device_name_);

    auto wake_worker = [](void* context, esp_event_base_t base, int32_t id, void* data) {
        auto* self = static_cast<BadgeConnectivity*>(context);
        if (base == WIFI_EVENT) {
            switch (id) {
                case WIFI_EVENT_STA_START:
                    self->wifi_station_ready_ = true;
                    break;
                case WIFI_EVENT_STA_STOP:
                    self->wifi_station_ready_ = false;
                    self->wifi_connected_ = false;
                    self->wifi_associated_ = false;
                    self->wifi_got_ip_ = false;
                    break;
                case WIFI_EVENT_STA_DISCONNECTED:
                    self->wifi_connected_ = false;
                    self->wifi_associated_ = false;
                    self->wifi_got_ip_ = false;
                    self->wifi_disconnect_reason_ =
                        static_cast<wifi_event_sta_disconnected_t*>(data)->reason;
                    break;
                case WIFI_EVENT_STA_CONNECTED:
                    self->wifi_disconnect_reason_ = 0;
                    self->wifi_associated_us_ = esp_timer_get_time();
                    self->wifi_associated_ = true;
                    break;
                default:
                    return;
            }
        } else if (id == IP_EVENT_STA_LOST_IP) {
            esp_netif_ip_info_t ip = {};
            if (esp_netif_get_ip_info(self->station_, &ip) == ESP_OK && ip.ip.addr == 0) {
                self->wifi_got_ip_ = false;
                self->wifi_connected_ = false;
            }
        } else if (static_cast<ip_event_got_ip_t*>(data)->esp_netif == self->station_ &&
                   self->wifi_associated_ && self->wifi_station_ready_) {
            self->wifi_got_ip_ = true;
        }
        xTaskNotifyGive(self->worker_);
    };
    return esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wake_worker, this) == ESP_OK &&
           esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wake_worker, this) == ESP_OK &&
           esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wake_worker, this) == ESP_OK;
}

void BadgeConnectivity::ScanNetworks(Status& status) {
    {
        std::lock_guard lock(mutex_);
        status_.wifi_scanning = true;
    }
    wifi_scan_config_t scan = {};
    scan.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan.scan_time.active.min = 30;
    scan.scan_time.active.max = 65;
    std::vector<Network> visible;
    auto result = esp_wifi_scan_start(&scan, true);
    if (result == ESP_OK) {
        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        count = std::min<uint16_t>(count, 32);
        if (count) {
            std::vector<wifi_ap_record_t> records(count);
            result = esp_wifi_scan_get_ap_records(&count, records.data());
            if (result == ESP_OK) {
                for (size_t i = 0; i < count; ++i) {
                    const auto& record = records[i];
                    const std::string ssid(reinterpret_cast<const char*>(record.ssid));
                    if (ssid.empty()) {
                        continue;
                    }
                    const bool is_enterprise = EnterpriseAuthMode(record.authmode);
                    Network network = {ssid,
                                       record.rssi,
                                       record.authmode != WIFI_AUTH_OPEN,
                                       SupportedAuthMode(record.authmode),
                                       is_enterprise,
                                       record.primary,
                                       {},
                                       HasSavedCredentials(ssid, is_enterprise)};
                    std::copy_n(record.bssid, network.bssid.size(), network.bssid.begin());
                    const auto same = std::find_if(visible.begin(), visible.end(), [&ssid](const auto& network) {
                        return network.ssid == ssid;
                    });
                    if (same == visible.end()) {
                        visible.push_back(std::move(network));
                    } else if ((!same->supported && network.supported) ||
                               (same->supported == network.supported && network.rssi > same->rssi)) {
                        *same = std::move(network);
                    }
                }
            }
        }
        esp_wifi_clear_ap_list();
    }
    std::sort(visible.begin(), visible.end(), [](const auto& left, const auto& right) {
        return left.rssi > right.rssi;
    });
    status.wifi_error = result == ESP_OK ? "" : "扫描失败，请重试";
    std::lock_guard lock(mutex_);
    visible_networks_ = std::move(visible);
    status_.scan_revision = ++status.scan_revision;
}

BadgeConnectivity::WifiProfile BadgeConnectivity::LoadInitialWifiProfile() {
    auto& saved_networks = SsidManager::GetInstance();
    auto load_saved_for_ssid = [&](std::string_view ssid,
                                   bool prefer_enterprise) -> std::optional<WifiProfile> {
        if (ssid.empty()) {
            return std::nullopt;
        }
        auto load_enterprise = [&]() -> std::optional<WifiProfile> {
            if (auto eap = ReadEnterpriseLoginProfile(ssid)) {
                return WifiProfile{std::move(eap->ssid), std::move(eap->password),
                                   std::move(eap->credentials), 0, eap->channel, eap->pinned_rsa};
            }
            return std::nullopt;
        };
        auto load_personal = [&]() -> std::optional<WifiProfile> {
            for (const auto& network : saved_networks.GetSsidList()) {
                if (network.ssid == ssid) {
                    return WifiProfile{network.ssid, network.password, std::nullopt, 0,
                                       network.channel};
                }
            }
            return std::nullopt;
        };
        if (prefer_enterprise) {
            if (auto profile = load_enterprise()) {
                return profile;
            }
            return load_personal();
        }
        if (auto profile = load_personal()) {
            return profile;
        }
        return load_enterprise();
    };

    Settings badge_settings("badge", false);
    const auto preferred_ssid = badge_settings.GetString("ssid");
    const bool preferred_eap = badge_settings.GetBool("ssid_eap", false);
    if (auto profile = load_saved_for_ssid(preferred_ssid, preferred_eap)) {
        return std::move(*profile);
    }
    if (auto enterprise = ReadEnterpriseProfile(kPreferredEnterpriseKey);
        enterprise && !enterprise->password.empty()) {
        return {std::move(enterprise->ssid), std::move(enterprise->password),
                std::move(enterprise->credentials), 0, enterprise->channel,
                enterprise->pinned_rsa};
    }
    if (const auto& list = saved_networks.GetSsidList(); !list.empty()) {
        return {list.front().ssid, list.front().password, std::nullopt, 0, list.front().channel};
    }
    for (const auto& eap_ssid : LoadEnterpriseSsids()) {
        if (auto profile = load_saved_for_ssid(eap_ssid, true)) {
            return std::move(*profile);
        }
    }
    return {};
}

std::optional<BadgeConnectivity::WifiProfile> BadgeConnectivity::FindVisibleSaved() {
    std::vector<Network> snapshot;
    {
        std::lock_guard lock(mutex_);
        snapshot = visible_networks_;
    }
    auto& saved_networks = SsidManager::GetInstance();
    for (const auto& net : snapshot) {
        if (!net.supported) {
            continue;
        }
        if (net.enterprise) {
            if (auto eap = ReadEnterpriseLoginProfile(net.ssid)) {
                return WifiProfile{std::move(eap->ssid), std::move(eap->password),
                                   std::move(eap->credentials), 0,
                                   net.channel ? net.channel : eap->channel, eap->pinned_rsa,
                                   net.bssid};
            }
        } else {
            for (const auto& item : saved_networks.GetSsidList()) {
                if (item.ssid == net.ssid) {
                    return WifiProfile{item.ssid, item.password, std::nullopt, 0,
                                       net.channel ? net.channel : item.channel, false, net.bssid};
                }
            }
        }
    }
    return std::nullopt;
}

void BadgeConnectivity::Run() {
    const bool wifi_ready = InitializeWifi();
    if (!wifi_ready) {
        ESP_LOGE(kTag, "Station initialization failed");
    }
    auto& saved_networks = SsidManager::GetInstance();
    auto& saved = saved_;
    auto& attempt = attempt_;
    auto& requested = requested_;
    saved = LoadInitialWifiProfile();
    attempt = {};
    requested = {};
    auto_requested_ = {};
    auto has_any_saved = [&]() {
        return !saved.ssid.empty() || !saved_networks.GetSsidList().empty() ||
               !LoadEnterpriseSsids().empty();
    };

    std::string eap_ca;  // ESP-IDF borrows the certificate until EAP is disabled.
    bool manual_attempt = false;
    bool fast_attempt = false;
    bool scan_pending = false;
    bool auto_scan_needed = false;
    bool auto_restart = false;
    bool station_started = false;
    wifi_ps_type_t wifi_power_save = WIFI_PS_NONE;
    bool wifi_applied = want_wifi_;
    bool ble_applied = false;
    bool ble_started = false;
    bool ble_advertising = false;
    bool reconnect_blocked = false;
    int last_battery = -1;
    int64_t connect_started = 0;
    int64_t deadline = 0;
    int64_t retry_after = 0;
    Status current;
    current.wifi_available = wifi_ready;

    auto connect = [&](WifiProfile profile, bool manual, bool fast) {
        wifi_connected_ = false;
        wifi_associated_ = false;
        wifi_got_ip_ = false;
        esp_wifi_disconnect();
        wifi_disconnect_reason_ = 0;
        enterprise_pin_flags = kPinNotChecked;
        enterprise_leaf_pin = false;
        attempt = std::move(profile);
        manual_attempt = manual;
        fast_attempt = fast;
        wifi_config_t config = {};
        std::memcpy(config.sta.ssid, attempt.ssid.data(), attempt.ssid.size());
        if (!attempt.enterprise) {
            std::memcpy(config.sta.password, attempt.password.data(), attempt.password.size());
        }
        config.sta.scan_method = fast ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN;
        config.sta.channel = fast ? attempt.channel : 0;
        if (fast && !attempt.enterprise &&
            std::any_of(attempt.bssid.begin(), attempt.bssid.end(),
                        [](uint8_t byte) { return byte != 0; })) {
            config.sta.bssid_set = true;
            std::copy(attempt.bssid.begin(), attempt.bssid.end(), config.sta.bssid);
        }
        config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        config.sta.listen_interval = kWifiListenInterval;
        config.sta.failure_retry_cnt = fast ? 0 : 1;
        config.sta.threshold.authmode = attempt.enterprise ? WIFI_AUTH_WPA2_ENTERPRISE
                                                           : attempt.password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA_PSK;
        config.sta.pmf_cfg.capable = true;
        config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        current.wifi_error.clear();
        const bool eap_cleared = esp_wifi_sta_enterprise_disable() == ESP_OK;
        if (eap_cleared) {
            badge_eap_prepare(attempt.pinned_rsa);
            eap_ca = attempt.enterprise ? attempt.enterprise->ca : std::string();
        }
        const bool started = eap_cleared && esp_wifi_set_config(WIFI_IF_STA, &config) == ESP_OK &&
                             (!attempt.enterprise || ConfigureEap(*attempt.enterprise, attempt.password, eap_ca)) &&
                             esp_wifi_connect() == ESP_OK;
        if (!started) {
            current.wifi_error = attempt.enterprise ? "设备未能启动企业网认证" : "设备未能启动 Wi-Fi 连接";
        }
        const auto timeout = attempt.enterprise ? kEnterpriseTimeoutUs : kConnectTimeoutUs;
        deadline = esp_timer_get_time() + (started ? timeout : 1);
    };

    while (true) {
        const bool suspended = suspended_;
        const bool deep_suspended = suspended && deep_suspended_;
        bool new_request = false;
        {
            std::lock_guard lock(mutex_);
            current.wifi_enabled = want_wifi_;
            current.ble_enabled = want_ble_;
            if (!suspended) {
                if (current.wifi_enabled) {
                    scan_pending |= std::exchange(scan_requested_, false);
                }
                if (!pending_wifi_.ssid.empty()) {
                    requested = std::exchange(pending_wifi_, {});
                    current.wifi_setup = PendingWifiSetup(requested);
                    current.wifi_error.clear();
                    new_request = true;
                }
            }
        }

        current.wifi_connected = false;
        current.wifi_channel = 0;
        current.network.clear();
        current.address.clear();
        const bool station_enabled = wifi_ready && current.wifi_enabled && !deep_suspended;
        if (wifi_ready) {
            const bool need_restart_for_request =
                wifi_station_ready_ &&
                ((new_request && (wifi_associated_ || wifi_got_ip_ || deadline != 0 ||
                                  attempt.enterprise || requested.enterprise)) ||
                 std::exchange(auto_restart, false));
            // Restart the station before replacing an active or enterprise join so old
            // association, EAP, and DHCP events drain cleanly from the event loop.
            if (station_started && (!station_enabled || need_restart_for_request)) {
                wifi_station_ready_ = false;
                wifi_connected_ = false;
                wifi_associated_ = false;
                wifi_got_ip_ = false;
                if (const auto result = esp_wifi_stop(); result != ESP_OK) {
                    ESP_LOGW(kTag, "Could not stop Wi-Fi: %s", esp_err_to_name(result));
                    if (new_request) {
                        requested = {};
                        current.wifi_setup.connecting = false;
                        current.wifi_setup.error = "无法切换 Wi-Fi，请重试";
                    }
                }
                station_started = false;
                deadline = retry_after = 0;
            }
            if (station_enabled && !station_started) {
                wifi_station_ready_ = false;
                station_started = esp_wifi_start() == ESP_OK;
                current.wifi_available = station_started;
                if (station_started) {
                    reconnect_blocked = false;
                    esp_wifi_set_ps(WIFI_PS_NONE);
                    wifi_power_save = WIFI_PS_NONE;
                } else if (!requested.ssid.empty()) {
                    requested = {};
                    current.wifi_setup.connecting = false;
                    current.wifi_setup.error = "设备 Wi-Fi 启动失败";
                }
            } else if (!station_enabled) {
                requested = {};
                auto_requested_ = {};
                auto_restart = false;
                scan_pending = false;
                if (suspended) {
                    current.wifi_setup = {};
                } else if (current.wifi_setup.connecting) {
                    current.wifi_setup.connecting = false;
                    current.wifi_setup.error = "设备 Wi-Fi 已关闭";
                }
                current.wifi_error.clear();
            }
            if (station_enabled && station_started && wifi_station_ready_) {
                const bool reconnect_requested = wifi_reconnect_requested_.exchange(false);
                if (reconnect_requested) {
                    reconnect_blocked = false;
                    retry_after = 0;
                    if (!wifi_got_ip_) {
                        auto_scan_needed = true;
                        if (deadline && !manual_attempt && !wifi_associated_ &&
                            esp_timer_get_time() - connect_started >= 2000000) {
                            esp_wifi_disconnect();
                            deadline = 0;
                        }
                    }
                }
                const auto target_power_save =
                    suspended && wifi_got_ip_ && requested.ssid.empty() &&
                            auto_requested_.ssid.empty() && !scan_pending
                        ? WIFI_PS_MAX_MODEM
                    : standby_ && wifi_got_ip_ && requested.ssid.empty() &&
                            auto_requested_.ssid.empty() && !scan_pending
                        ? WIFI_PS_MIN_MODEM
                        : WIFI_PS_NONE;
                if (target_power_save != wifi_power_save) {
                    const auto result = esp_wifi_set_ps(target_power_save);
                    if (result == ESP_OK) {
                        wifi_power_save = target_power_save;
                    }
                }
                if (!requested.ssid.empty()) {
                    auto_requested_ = {};
                    connect_started = esp_timer_get_time();
                    auto next = std::exchange(requested, {});
                    const bool fast = next.channel >= 1 && next.channel <= 13;
                    connect(std::move(next), true, fast);
                } else if (!auto_requested_.ssid.empty()) {
                    connect_started = esp_timer_get_time();
                    auto next = std::exchange(auto_requested_, {});
                    const bool fast = next.channel >= 1 && next.channel <= 13;
                    connect(std::move(next), false, fast);
                }
                const auto now = esp_timer_get_time();
                const int tls_alert = badge_eap_peer_alert();
                if (deadline && manual_attempt && attempt.enterprise) {
                    current.wifi_setup.tls_stage = badge_eap_stage();
                    if (tls_alert) {
                        current.wifi_setup.tls_alert = tls_alert;
                    }
                    if (attempt.pinned_rsa) {
                        const auto trace = badge_eap_get_rsa_trace();
                        current.wifi_setup.tls_rsa_peer_alert = trace.peer_alert;
                        current.wifi_setup.tls_rsa_client_alert = trace.client_alert;
                        current.wifi_setup.tls_rsa_last_state = trace.last_state;
                        current.wifi_setup.tls_rsa_server_version = trace.server_version;
                    }
                }
                if (deadline > now && attempt.enterprise && !attempt.pinned_rsa && enterprise_leaf_pin &&
                    attempt.enterprise->method == EnterpriseMethod::Peap &&
                    enterprise_pin_flags == kPinNotChecked &&
                    tls_alert == MBEDTLS_SSL_ALERT_MSG_HANDSHAKE_FAILURE) {
                    const auto original_deadline = deadline;
                    attempt.pinned_rsa = true;
                    connect(std::move(attempt), manual_attempt, fast_attempt);
                    deadline = std::min(deadline, original_deadline);
                }
                wifi_ap_record_t access_point = {};
                esp_netif_ip_info_t ip = {};
                if (wifi_got_ip_ && esp_wifi_sta_get_ap_info(&access_point) == ESP_OK &&
                    esp_netif_get_ip_info(station_, &ip) == ESP_OK && ip.ip.addr != 0) {
                    current.network.assign(reinterpret_cast<const char*>(access_point.ssid));
                    current.wifi_connected = !deadline || current.network == attempt.ssid;
                    if (current.wifi_connected) {
                        char address[16];
                        std::snprintf(address, sizeof(address), IPSTR, IP2STR(&ip.ip));
                        current.address = address;
                        current.wifi_channel = access_point.primary;
                        current.wifi_error.clear();
                        if (deadline) {
                            current.wifi_connect_ms = (now - connect_started) / 1000;
                            const auto associated_at = wifi_associated_us_.load();
                            ESP_LOGI(kTag, "Wi-Fi ready in %d ms (association %lld ms, IP %lld ms), channel %u%s",
                                     current.wifi_connect_ms,
                                     std::max<int64_t>(0, associated_at - connect_started) / 1000,
                                     std::max<int64_t>(0, now - associated_at) / 1000,
                                     current.wifi_channel, fast_attempt ? ", known AP first" : "");
                            attempt.channel = current.wifi_channel;
                            std::copy_n(access_point.bssid, attempt.bssid.size(),
                                        attempt.bssid.begin());
                            if (manual_attempt) {
                                current.wifi_setup.connecting = false;
                                current.wifi_setup.connected = true;
                                current.wifi_setup.address = current.address;
                                reconnect_blocked = false;
                            }
                            const bool switched_network =
                                attempt.ssid != saved.ssid ||
                                attempt.enterprise.has_value() != saved.enterprise.has_value();
                            bool persisted = true;
                            if (!attempt.enterprise) {
                                if (manual_attempt) {
                                    saved_networks.AddSsid(attempt.ssid, attempt.password,
                                                           attempt.channel);
                                } else if (attempt.channel != saved.channel) {
                                    saved_networks.UpdateSsidChannel(attempt.ssid, attempt.channel);
                                }
                                if (manual_attempt || switched_network) {
                                    Settings badge_settings("badge", true);
                                    badge_settings.SetString("ssid", attempt.ssid);
                                    badge_settings.SetBool("ssid_eap", false);
                                }
                            } else {
                                if (manual_attempt || switched_network ||
                                    attempt.channel != saved.channel ||
                                    attempt.pinned_rsa != saved.pinned_rsa) {
                                    attempt.enterprise->unix_time = std::time(nullptr);
                                    const auto per_ssid_key = EnterpriseProfileKey(attempt.ssid);
                                    const bool saved_per_ssid = WriteEnterpriseProfile(
                                        per_ssid_key.c_str(), attempt.ssid, *attempt.enterprise,
                                        attempt.password, attempt.channel, attempt.pinned_rsa);
                                    const bool saved_preferred = WriteEnterpriseProfile(
                                        kPreferredEnterpriseKey, attempt.ssid, *attempt.enterprise,
                                        attempt.password, attempt.channel, attempt.pinned_rsa);
                                    RememberEnterpriseSsid(attempt.ssid);
                                    Settings badge_settings("badge", true);
                                    badge_settings.SetString("ssid", attempt.ssid);
                                    badge_settings.SetBool("ssid_eap", true);
                                    persisted = saved_per_ssid && saved_preferred;
                                }
                            }
                            if (!persisted) {
                                if (manual_attempt) {
                                    current.wifi_setup.error = "已连接，重启回连配置保存失败";
                                }
                                ESP_LOGW(kTag, "Could not store preferred Wi-Fi");
                            }
                            {
                                std::lock_guard lock(mutex_);
                                for (auto& net : visible_networks_) {
                                    if (net.ssid == attempt.ssid &&
                                        net.enterprise == attempt.enterprise.has_value()) {
                                        net.saved = true;
                                        net.channel = attempt.channel;
                                        net.bssid = attempt.bssid;
                                    }
                                }
                            }
                            saved = std::move(attempt);
                            auto_scan_needed = false;
                            deadline = retry_after = 0;
                        }
                    }
                }
                const int reason = wifi_disconnect_reason_;
                const bool disconnected = reason != 0 && reason != WIFI_REASON_ASSOC_LEAVE &&
                                          reason != WIFI_REASON_AUTH_LEAVE;
                if (deadline && (now >= deadline || disconnected)) {
                    const bool associated = wifi_associated_;
                    const bool rejected = attempt.enterprise && !associated &&
                                          (reason == WIFI_REASON_802_1X_AUTH_FAILED ||
                                           reason == WIFI_REASON_AUTH_FAIL) &&
                                          badge_eap_tunnel_established();
                    const bool no_ap = reason == WIFI_REASON_NO_AP_FOUND ||
                                       reason == WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD;
                    if (current.wifi_error.empty()) {
                        current.wifi_error = ConnectionError(attempt.enterprise.has_value(),
                                                             attempt.pinned_rsa, associated, reason);
                    }
                    const auto retry_delay = suspended ? kSuspendedRetryDelayUs : kRetryDelayUs;
                    auto schedule_auto_candidate = [&](WifiProfile candidate) {
                        const bool need_clean_restart =
                            candidate.enterprise.has_value() || attempt.enterprise.has_value();
                        if (need_clean_restart) {
                            auto_requested_ = std::move(candidate);
                            auto_restart = true;
                            deadline = 0;
                            xTaskNotifyGive(worker_);
                        } else {
                            connect_started = esp_timer_get_time();
                            const bool fast = candidate.channel >= 1 && candidate.channel <= 13;
                            connect(std::move(candidate), false, fast);
                        }
                    };
                    if (fast_attempt && !rejected) {
                        if (!manual_attempt && no_ap) {
                            esp_wifi_disconnect();
                            ScanNetworks(current);
                            if (auto candidate = FindVisibleSaved()) {
                                schedule_auto_candidate(std::move(*candidate));
                            } else {
                                auto_scan_needed = true;
                                deadline = 0;
                                retry_after = esp_timer_get_time() + retry_delay;
                            }
                        } else {
                            attempt.bssid = {};
                            attempt.pinned_rsa = attempt.pinned_rsa && (associated || no_ap);
                            connect(std::move(attempt), manual_attempt, false);
                        }
                    } else {
                        if (manual_attempt) {
                            current.wifi_setup.connecting = false;
                            current.wifi_setup.reason = reason;
                            current.wifi_setup.error = current.wifi_error;
                        } else {
                            reconnect_blocked = rejected;
                            auto_scan_needed = !rejected;
                        }
                        ESP_LOGW(kTag, "Wi-Fi attempt ended after %lld ms, associated=%d, reason=%d",
                                 (now - connect_started) / 1000, associated, reason);
                        esp_wifi_disconnect();
                        deadline = 0;
                        retry_after = now + retry_delay;
                    }
                }
                wifi_connected_ = current.wifi_connected;
                if (!current.wifi_connected && !deadline && !auto_restart &&
                    auto_requested_.ssid.empty() && !reconnect_blocked && now >= retry_after &&
                    has_any_saved()) {
                    const auto retry_delay = suspended ? kSuspendedRetryDelayUs : kRetryDelayUs;
                    if (auto_scan_needed || saved.ssid.empty()) {
                        ScanNetworks(current);
                        if (auto candidate = FindVisibleSaved()) {
                            const bool need_clean_restart =
                                candidate->enterprise.has_value() || attempt.enterprise.has_value();
                            if (need_clean_restart) {
                                auto_requested_ = std::move(*candidate);
                                auto_restart = true;
                                xTaskNotifyGive(worker_);
                            } else {
                                connect_started = esp_timer_get_time();
                                const bool fast =
                                    candidate->channel >= 1 && candidate->channel <= 13;
                                connect(std::move(*candidate), false, fast);
                            }
                        } else {
                            auto_scan_needed = true;
                            retry_after = esp_timer_get_time() + retry_delay;
                        }
                    } else {
                        connect_started = now;
                        connect(saved, false, saved.channel >= 1 && saved.channel <= 13);
                    }
                } else if (scan_pending && !deadline) {
                    scan_pending = false;
                    ScanNetworks(current);
                }
            }
        } else if (new_request) {
            requested = {};
            current.wifi_setup.connecting = false;
            current.wifi_setup.error = "Wi-Fi 暂不可用";
        }
        current.wifi_connecting =
            deadline != 0 || !requested.ssid.empty() || !auto_requested_.ssid.empty();
        if (current.wifi_connecting) {
            current.network = !requested.ssid.empty()         ? requested.ssid
                              : !auto_requested_.ssid.empty() ? auto_requested_.ssid
                                                              : attempt.ssid;
        }
        if (wifi_applied != current.wifi_enabled) {
            Settings("badge", true).SetBool("wifi", current.wifi_enabled);
            wifi_applied = current.wifi_enabled;
        }
        const bool enable_ble = current.ble_enabled && !deep_suspended;
        const bool prev_ble_low_power = ble_low_power.exchange(suspended);
        if (enable_ble != ble_advertising ||
            (!ble_started && enable_ble && current.ble_enabled != ble_applied)) {
            if (enable_ble && !ble_started) {
                ble_enabled = true;
                ble_started = StartBle(device_name_);
            }
            SetBleAdvertising(enable_ble && ble_started);
            ble_advertising = enable_ble;
        } else if (enable_ble && ble_started && ble_synced) {
            const uint16_t conn = ble_connection;
            if (conn != kNoConnection) {
                if (prev_ble_low_power != suspended) {
                    UpdateBleConnParams(conn, suspended);
                }
            } else if (prev_ble_low_power != suspended) {
                ble_gap_adv_stop();
                Advertise();
            } else if (!ble_gap_adv_active()) {
                Advertise();
            }
        }
        if (ble_applied != current.ble_enabled) {
            Settings("badge", true).SetBool("ble", current.ble_enabled);
            ble_applied = current.ble_enabled;
        }
        const int battery = battery_;
        if (!suspended && ble_synced && battery != last_battery) {
            ble_svc_bas_battery_level_set(std::clamp(battery, 0, 100));
            last_battery = battery;
        }
        current.ble_available = ble_synced;
        current.ble_connected = ble_connection != kNoConnection;
        {
            std::lock_guard lock(mutex_);
            status_ = current;
            if (!pending_wifi_.ssid.empty()) {
                status_.wifi_setup = PendingWifiSetup(pending_wifi_);
            }
        }
        TickType_t wait_ticks = pdMS_TO_TICKS(250);
        if (suspended) {
            if (!station_enabled || current.wifi_connected || reconnect_blocked ||
                !has_any_saved()) {
                wait_ticks = portMAX_DELAY;
            } else if (deadline == 0) {
                const int64_t remaining_us = retry_after - esp_timer_get_time();
                wait_ticks = remaining_us > 0 ? pdMS_TO_TICKS((remaining_us + 999) / 1000) : 1;
            }
        }
        ulTaskNotifyTake(pdTRUE, wait_ticks);
    }
}
#endif
