#pragma once

#include "deepseek_usage.h"

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class BadgeConnectivity;

class DeepSeekBalance {
public:
    struct Balance {
        std::string amount;
        const char* caption = "可用余额";
    };

    struct Update {
        std::optional<Balance> balance;
        bool usage_changed = false;
        std::optional<DeepSeekUsage> usage;
    };

    explicit DeepSeekBalance(const BadgeConnectivity& connectivity);
    ~DeepSeekBalance();

    bool Start();
    void SetScreenOn(bool on);
    bool SetKey(std::string_view key);
    bool HasKey() const;
    bool MatchesKey(std::string_view fingerprint) const;
    void AcceptDashboard(const cJSON* dashboard, bool include_balance);
    std::optional<Update> TakeUpdate();

private:
    void Run();
    void Publish(const char* caption, std::string_view amount = {});
    void ReplaceUsage(std::optional<DeepSeekUsage> usage);
    bool PersistUsage();

    const BadgeConnectivity& connectivity_;
    mutable std::mutex mutex_;
    std::string key_;
    std::string fingerprint_;
    uint32_t key_revision_ = 0;
    Balance balance_;
    std::optional<DeepSeekUsage> usage_;
    bool balance_changed_ = false;
    bool usage_changed_ = false;
    bool usage_dirty_ = false;
    TaskHandle_t task_ = nullptr;
    std::atomic<bool> screen_on_{true};
    std::atomic<bool> refresh_requested_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> stopped_{false};
};
