#pragma once

#include <array>
#include <functional>
#include <span>

#include <driver/i2c_master.h>
#include <sdkconfig.h>
#if CONFIG_PM_ENABLE
#include <esp_pm.h>
#endif
#include <lvgl.h>

class DeepSeekHome;

class BadgeMotion {
public:
    using BackdropFlush =
        std::function<bool(const lv_draw_buf_t&, std::span<const lv_area_t>)>;

    void Setup(i2c_master_bus_handle_t bus, DeepSeekHome& dashboard, BackdropFlush flush_backdrop);
    void SetVisible(bool visible);
    void SetScreenOn(bool on);
    void SetEnabled(bool enabled);
    bool Available() const { return sensor_ != nullptr; }
    bool Enabled() const { return enabled_; }

private:
    struct Vector2 {
        float x = 0;
        float y = 0;
    };

    struct Bubble {
        int radius;
        uint32_t color;
        Vector2 position;
        Vector2 velocity{};
        lv_point_t painted{};
        uint16_t* sprite = nullptr;
    };

    bool WriteRegister(uint8_t reg, uint8_t value);
    void UpdateSensor();
    void Sample();
    void Advance(float seconds, Vector2 tilt, Vector2 shake);
    void Render(bool initial = false);
    void SetBoost(bool enabled);

    i2c_master_dev_handle_t sensor_ = nullptr;
    lv_obj_t* image_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    lv_draw_buf_t buffer_{};
    BackdropFlush flush_backdrop_;
    std::array<Bubble, 6> bubbles_{{
        {46, 0x658cf7, {-103, -107}},
        {35, 0x9a6bed, {103, -95}},
        {33, 0x50bfe9, {-156, 26}},
        {48, 0xf078b2, {138, 34}},
        {51, 0x47cdb0, {-79, 122}},
        {27, 0xffaf63, {74, 142}},
    }};
    Vector2 gravity_{};
    uint32_t last_tick_ = 0;
    bool gravity_sampled_ = false;
    bool enabled_ = false;
    bool screen_on_ = false;
    bool visible_ = false;
    bool sensor_running_ = false;
#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t motion_lock_ = nullptr;
    bool boosted_ = false;
#endif
};
