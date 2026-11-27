#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "deepseek_balance.h"

#include "badge_connectivity.h"
#include "cjson_utils.h"
#include "settings.h"

#include <algorithm>
#include <ctime>
#include <utility>

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <psa/crypto.h>

namespace {
constexpr char kKeyNamespace[] = "deepseek";
constexpr char kKeyName[] = "api_key";
constexpr char kBalanceUrl[] = "https://api.deepseek.com/user/balance";
constexpr int64_t kRefreshUs = 60000000;
constexpr int64_t kRetryUs = 15000000;
constexpr time_t kMinTime = 1735689600;
constexpr size_t kMaxResponse = 4096;

bool IsKey(std::string_view key) {
    return key.size() <= 256 && std::ranges::all_of(key, [](unsigned char byte) {
        return byte >= 33 && byte <= 126;
    });
}

std::string Fingerprint(std::string_view key) {
    if (key.empty()) {
        return {};
    }
    uint8_t digest[32];
    size_t size = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const uint8_t*>(key.data()), key.size(),
                         digest, sizeof(digest), &size) != PSA_SUCCESS || size != sizeof(digest)) {
        return {};
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(32);
    for (size_t i = 0; i < 16; ++i) {
        result += digits[digest[i] >> 4];
        result += digits[digest[i] & 15];
    }
    return result;
}

bool StoreKey(const std::string& key) {
    nvs_handle_t handle = 0;
    if (nvs_open(kKeyNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t status = key.empty() ? nvs_erase_key(handle, kKeyName)
                                  : nvs_set_str(handle, kKeyName, key.c_str());
    if (key.empty() && status == ESP_ERR_NVS_NOT_FOUND) {
        status = ESP_OK;
    }
    const bool saved = status == ESP_OK && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return saved;
}

bool IsAmount(std::string_view amount) {
    if (amount.empty() || amount.size() > 21) {
        return false;
    }
    if (amount.front() == '-') {
        amount.remove_prefix(1);
    }
    const auto point = amount.find('.');
    const auto is_digits = [](std::string_view part) {
        return !part.empty() && std::ranges::all_of(part, [](char c) { return c >= '0' && c <= '9'; });
    };
    return is_digits(amount.substr(0, point)) &&
           (point == std::string_view::npos || is_digits(amount.substr(point + 1)));
}

std::string ParseBalance(const std::string& response) {
    CJsonUniquePtr root(cJSON_ParseWithLengthOpts(response.c_str(), response.size() + 1, nullptr, true));
    const auto* balances = cJSON_GetObjectItemCaseSensitive(root.get(), "balance_infos");
    if (!cJSON_IsArray(balances)) {
        return {};
    }
    std::string usd;
    for (const cJSON* item = balances->child; item; item = item->next) {
        const auto* currency = cJSON_GetObjectItemCaseSensitive(item, "currency");
        const auto* total = cJSON_GetObjectItemCaseSensitive(item, "total_balance");
        if (!cJSON_IsString(currency) || !cJSON_IsString(total) || !IsAmount(total->valuestring)) {
            continue;
        }
        const std::string_view code(currency->valuestring);
        if (code == "CNY") {
            return std::string("¥") + total->valuestring;
        }
        if (usd.empty() && code == "USD") {
            usd = std::string("$") + total->valuestring;
        }
    }
    return usd;
}

std::string FetchBalance(const std::string& key, bool& invalid_key) {
    std::string response;
    esp_http_client_config_t config = {};
    config.url = kBalanceUrl;
    config.timeout_ms = 6000;
    config.disable_auto_redirect = true;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.user_data = &response;
    config.event_handler = [](esp_http_client_event_t* event) -> esp_err_t {
        if (event->event_id != HTTP_EVENT_ON_DATA) {
            return ESP_OK;
        }
        auto& body = *static_cast<std::string*>(event->user_data);
        if (event->data_len < 0 || static_cast<size_t>(event->data_len) > kMaxResponse - body.size()) {
            return ESP_FAIL;
        }
        body.append(static_cast<const char*>(event->data), event->data_len);
        return ESP_OK;
    };
    auto* client = esp_http_client_init(&config);
    if (!client) {
        return {};
    }
    const std::string authorization = "Bearer " + key;
    const bool ok = esp_http_client_set_header(client, "Authorization", authorization.c_str()) == ESP_OK &&
                    esp_http_client_perform(client) == ESP_OK;
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    invalid_key = status == 401 || status == 403;
    return ok && status == 200 ? ParseBalance(response) : std::string{};
}
}  // namespace

DeepSeekBalance::DeepSeekBalance(const BadgeConnectivity& connectivity) : connectivity_(connectivity) {
    key_ = Settings(kKeyNamespace).GetString(kKeyName);
    if (IsKey(key_)) {
        fingerprint_ = Fingerprint(key_);
    } else {
        key_.clear();
    }
    if (!key_.empty()) {
        Publish("余额待更新");
    }
    usage_ = DeepSeekUsage::Load();
    if (usage_ && !key_.empty() && usage_->fingerprint.data() != fingerprint_) {
        usage_.reset();
        usage_dirty_ = true;
    }
    usage_changed_ = usage_.has_value();
}

DeepSeekBalance::~DeepSeekBalance() {
    if (task_) {
        stopping_ = true;
        xTaskNotifyGive(task_);
        while (!stopped_) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

bool DeepSeekBalance::Start() {
    return xTaskCreate([](void* arg) {
        auto* self = static_cast<DeepSeekBalance*>(arg);
        self->Run();
        self->stopped_ = true;
        vTaskDelete(nullptr);
    }, "deepseek_balance", 6144, this, 3, &task_) == pdPASS;
}

void DeepSeekBalance::SetScreenOn(bool on) {
    if (screen_on_.exchange(on) == on) {
        return;
    }
    if (on) {
        refresh_requested_ = true;
    }
    if (task_) {
        xTaskNotifyGive(task_);
    }
}

bool DeepSeekBalance::SetKey(std::string_view key) {
    if (!IsKey(key)) {
        return false;
    }
    std::lock_guard lock(mutex_);
    if (key == key_) {
        return true;
    }
    auto fingerprint = Fingerprint(key);
    if ((!key.empty() && fingerprint.empty()) || !StoreKey(std::string(key))) {
        return false;
    }
    key_ = key;
    fingerprint_ = std::move(fingerprint);
    ++key_revision_;
    balance_ = {"", key_.empty() ? "可用余额" : "余额待更新"};
    balance_changed_ = true;
    ReplaceUsage(std::nullopt);
    if (task_) {
        xTaskNotifyGive(task_);
    }
    return true;
}

bool DeepSeekBalance::HasKey() const {
    std::lock_guard lock(mutex_);
    return !key_.empty();
}

bool DeepSeekBalance::MatchesKey(std::string_view fingerprint) const {
    std::lock_guard lock(mutex_);
    return key_.empty() || (!fingerprint_.empty() && fingerprint_ == fingerprint);
}

void DeepSeekBalance::AcceptDashboard(const cJSON* dashboard, bool include_balance) {
    const auto* key = cJSON_GetObjectItemCaseSensitive(dashboard, "key_fingerprint");
    const std::string_view fingerprint = cJSON_IsString(key) ? key->valuestring : "";
    std::lock_guard lock(mutex_);
    if (!key_.empty() && (fingerprint_.empty() || fingerprint_ != fingerprint)) {
        return;
    }
    if (include_balance) {
        const auto* amount = cJSON_GetObjectItemCaseSensitive(dashboard, "balance");
        if (cJSON_IsString(amount) && std::string_view(amount->valuestring).size() <= 24) {
            Publish("可用余额", amount->valuestring);
        }
    }
    if (auto usage = DeepSeekUsage::Parse(dashboard)) {
        ReplaceUsage(std::move(usage));
    } else if (usage_ && DeepSeekUsage::IsFingerprint(fingerprint) &&
               usage_->fingerprint.data() != fingerprint) {
        ReplaceUsage(std::nullopt);
    }
}

void DeepSeekBalance::ReplaceUsage(std::optional<DeepSeekUsage> usage) {
    if (usage_ != usage) {
        usage_ = std::move(usage);
        usage_changed_ = true;
        usage_dirty_ = true;
        if (task_) {
            xTaskNotifyGive(task_);
        }
    }
}

bool DeepSeekBalance::PersistUsage() {
    std::optional<DeepSeekUsage> usage;
    {
        std::lock_guard lock(mutex_);
        if (!std::exchange(usage_dirty_, false)) {
            return true;
        }
        usage = usage_;
    }
    if (DeepSeekUsage::Save(usage)) {
        return true;
    }
    ESP_LOGW("DeepSeekBalance", "Could not store the usage snapshot");
    std::lock_guard lock(mutex_);
    usage_dirty_ = true;
    return false;
}

std::optional<DeepSeekBalance::Update> DeepSeekBalance::TakeUpdate() {
    std::lock_guard lock(mutex_);
    if (!balance_changed_ && !usage_changed_) {
        return std::nullopt;
    }
    Update update;
    if (std::exchange(balance_changed_, false)) {
        update.balance = balance_;
    }
    update.usage_changed = std::exchange(usage_changed_, false);
    if (update.usage_changed) {
        update.usage = usage_;
    }
    return update;
}

void DeepSeekBalance::Publish(const char* caption, std::string_view amount) {
    if (balance_.caption != caption || (!amount.empty() && balance_.amount != amount)) {
        balance_.caption = caption;
        if (!amount.empty()) {
            balance_.amount = amount;
        }
        balance_changed_ = true;
    }
}

void DeepSeekBalance::Run() {
    bool sntp_started = false;
    bool was_connected = false;
    uint32_t revision = 0;
    int64_t next_refresh = 0;
    int64_t next_usage_write = 0;
    while (!stopping_) {
        if (esp_timer_get_time() >= next_usage_write && !PersistUsage()) {
            next_usage_write = esp_timer_get_time() + kRetryUs;
        }
        if (!screen_on_) {
            if (sntp_started) {
                esp_netif_sntp_deinit();
                sntp_started = false;
            }
            was_connected = false;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (refresh_requested_.exchange(false)) {
            next_refresh = 0;
        }
        const bool connected = connectivity_.WifiConnected();
        if (connected && !was_connected) {
            if (sntp_started) {
                esp_netif_sntp_start();
            } else {
                auto config = esp_sntp_config_t ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
                config.wait_for_sync = false;
                sntp_started = esp_netif_sntp_init(&config) == ESP_OK;
            }
            next_refresh = 0;
        }

        std::string key;
        {
            std::lock_guard lock(mutex_);
            if (revision != key_revision_) {
                revision = key_revision_;
                next_refresh = 0;
            }
            if (!connected && was_connected && !key_.empty()) {
                Publish("余额待更新");
            }
            if (connected && esp_timer_get_time() >= next_refresh && std::time(nullptr) >= kMinTime) {
                key = key_;
            }
        }
        was_connected = connected;

        if (!key.empty() && screen_on_) {
            bool invalid_key = false;
            const auto amount = FetchBalance(key, invalid_key);
            std::lock_guard lock(mutex_);
            if (revision == key_revision_) {
                if (invalid_key) {
                    balance_.amount.clear();
                    balance_changed_ = true;
                }
                Publish(invalid_key ? "Key 无效" : amount.empty() ? "余额待更新" : "可用余额", amount);
                next_refresh = esp_timer_get_time() + (!amount.empty() || invalid_key ? kRefreshUs : kRetryUs);
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
    if (sntp_started) {
        esp_netif_sntp_deinit();
    }
}
#endif
