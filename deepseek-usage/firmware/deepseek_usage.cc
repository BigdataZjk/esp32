#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "deepseek_usage.h"

#include <nvs.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr char kNamespace[] = "deepseek";
constexpr char kUsageKey[] = "usage_v1";
constexpr int64_t kMaxTokenCount = 9'007'199'254'740'991;

bool IsInteger(const cJSON* value, double max) {
    return cJSON_IsNumber(value) && value->valuedouble >= 0 && value->valuedouble <= max &&
           std::floor(value->valuedouble) == value->valuedouble;
}

template <size_t Size>
bool ReadString(const cJSON* value, std::array<char, Size>& buffer) {
    if (!cJSON_IsString(value)) {
        return false;
    }
    const std::string_view text(value->valuestring);
    if (text.empty() || text.size() >= buffer.size()) {
        return false;
    }
    std::copy(text.begin(), text.end(), buffer.begin());
    return true;
}

bool IsDate(const std::array<char, 6>& date) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (!digit(date[0]) || !digit(date[1]) || date[2] != '/' || !digit(date[3]) ||
        !digit(date[4]) || date[5] != '\0') {
        return false;
    }
    const int month = 10 * (date[0] - '0') + date[1] - '0';
    const int day = 10 * (date[3] - '0') + date[4] - '0';
    return month >= 1 && month <= 12 && day >= 1 && day <= 31;
}
}  // namespace

bool DeepSeekUsage::IsFingerprint(std::string_view fingerprint) {
    return fingerprint.size() == 32 && std::ranges::all_of(fingerprint, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::optional<DeepSeekUsage> DeepSeekUsage::Parse(const cJSON* dashboard) {
    const auto item = [](const cJSON* object, const char* key) {
        return cJSON_GetObjectItemCaseSensitive(object, key);
    };
    const auto* source = item(dashboard, "usage_source");
    const auto* days = item(dashboard, "days");
    const auto* today = item(dashboard, "today_tokens");
    DeepSeekUsage usage{};
    if (!cJSON_IsString(source) || std::strcmp(source->valuestring, "deepseek_platform") != 0 ||
        !cJSON_IsArray(days) || cJSON_GetArraySize(days) != kDays ||
        !IsInteger(today, kMaxTokenCount) ||
        !ReadString(item(dashboard, "key_fingerprint"), usage.fingerprint)) {
        return std::nullopt;
    }
    usage.today_tokens = static_cast<int64_t>(today->valuedouble);
    for (int i = 0; i < kDays; ++i) {
        const auto* day = cJSON_GetArrayItem(days, i);
        const auto* tokens = item(day, "tokens");
        if (!ReadString(item(day, "date"), usage.dates[i]) || !IsInteger(tokens, kMaxTokenCount)) {
            return std::nullopt;
        }
        usage.tokens[i] = static_cast<int64_t>(tokens->valuedouble);
    }
    if (const auto* spend = item(dashboard, "spend")) {
        if (!ReadString(item(spend, "text"), usage.spend.text)) {
            return std::nullopt;
        }
        const auto* progress = item(spend, "progress");
        const auto* level = item(spend, "level");
        if (progress || level) {
            if (!IsInteger(progress, kRingSteps) || !IsInteger(level, 2)) {
                return std::nullopt;
            }
            usage.spend.progress = progress->valueint;
            usage.spend.level = level->valueint;
        }
    }
    return usage.IsValid() ? std::optional{usage} : std::nullopt;
}

bool DeepSeekUsage::IsValid() const {
    const auto valid_tokens = [](int64_t value) { return value >= 0 && value <= kMaxTokenCount; };
    const bool ring = spend.progress >= 0 && spend.progress <= kRingSteps &&
                      spend.level >= 0 && spend.level <= 2 && spend.text.front() != '\0';
    return fingerprint.back() == '\0' && IsFingerprint(fingerprint.data()) &&
           valid_tokens(today_tokens) && std::ranges::all_of(tokens, valid_tokens) &&
           std::ranges::all_of(dates, IsDate) && spend.text.back() == '\0' &&
           (ring || (spend.progress == -1 && spend.level == -1));
}

std::optional<DeepSeekUsage> DeepSeekUsage::Load() {
    nvs_handle_t handle = 0;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return std::nullopt;
    }
    DeepSeekUsage usage{};
    size_t size = sizeof(usage);
    const auto status = nvs_get_blob(handle, kUsageKey, &usage, &size);
    nvs_close(handle);
    return status == ESP_OK && size == sizeof(usage) && usage.IsValid()
               ? std::optional{usage}
               : std::nullopt;
}

bool DeepSeekUsage::Save(const std::optional<DeepSeekUsage>& usage) {
    nvs_handle_t handle = 0;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    const auto status = usage ? nvs_set_blob(handle, kUsageKey, &*usage, sizeof(*usage))
                              : nvs_erase_key(handle, kUsageKey);
    const bool saved = (status == ESP_OK && nvs_commit(handle) == ESP_OK) ||
                       (!usage && status == ESP_ERR_NVS_NOT_FOUND);
    nvs_close(handle);
    return saved;
}
#endif
