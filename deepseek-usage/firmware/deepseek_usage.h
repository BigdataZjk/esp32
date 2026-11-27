#pragma once

#include <cJSON.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

struct DeepSeekUsage {
    static constexpr int kDays = 7;
    static constexpr int kRingSteps = 10000;

    struct Spend {
        std::array<char, 63> text{};
        int32_t progress = -1;
        int32_t level = -1;
        bool operator==(const Spend&) const = default;
    };

    std::array<int64_t, kDays> tokens{};
    int64_t today_tokens = 0;
    std::array<std::array<char, 6>, kDays> dates{};
    std::array<char, 33> fingerprint{};
    Spend spend;

    bool operator==(const DeepSeekUsage&) const = default;
    static bool IsFingerprint(std::string_view fingerprint);
    static std::optional<DeepSeekUsage> Parse(const cJSON* dashboard);
    static std::optional<DeepSeekUsage> Load();
    static bool Save(const std::optional<DeepSeekUsage>& usage);

private:
    bool IsValid() const;
};
