#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "badge_motion.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <src/misc/cache/instance/lv_image_cache.h>

#include "deepseek_home.h"
#include "settings.h"

namespace {
constexpr char kTag[] = "BadgeMotion";
constexpr uint8_t kIdentity = 0x00;
constexpr uint8_t kInterface = 0x02;
constexpr uint8_t kAccelConfig = 0x03;
constexpr uint8_t kSensorEnable = 0x08;
constexpr uint8_t kAccelX = 0x35;
constexpr uint8_t kAutoIncrement = 0x60;
constexpr uint8_t kPowerDown = kAutoIncrement | 0x01;
constexpr uint8_t kLowPower128Hz = 0x0c;
constexpr uint32_t kSampleMs = 16;
constexpr int kI2cTimeoutMs = 20;
constexpr int kCenter = DISPLAY_WIDTH / 2;
constexpr float kWall = kCenter - 24.0f;
constexpr lv_area_t kScreen{0, 0, DISPLAY_WIDTH - 1, DISPLAY_HEIGHT - 1};

constexpr uint16_t Rgb565(uint32_t color) {
    return ((color >> 8) & 0xf800) | ((color >> 5) & 0x07e0) | ((color >> 3) & 0x001f);
}

float DecodeAcceleration(const uint8_t* bytes) {
    return static_cast<int16_t>(bytes[0] | (bytes[1] << 8)) * (1.0f / 16384.0f);
}

float DeadZone(float value, float width) {
    return std::copysign(std::max(0.0f, std::abs(value) - width), value);
}

float Unit(float value) { return std::clamp(value, 0.0f, 1.0f); }

float Glow(float x, float y, float radius_x, float radius_y) {
    const float strength = Unit(1.0f - x * x / (radius_x * radius_x) - y * y / (radius_y * radius_y));
    return strength * strength;
}

void DrawSprite(uint16_t* pixels, int radius, uint32_t tint) {
    const int side = 2 * radius + 1;
    constexpr int dither[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6},
                                  {3, 11, 1, 9}, {15, 7, 13, 5}};
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const float u = static_cast<float>(x - radius) / radius;
            const float v = static_cast<float>(y - radius) / radius;
            const float distance = std::sqrt(u * u + v * v);
            const float coverage = Unit((1.0f - distance) * radius + 0.5f);
            if (coverage == 0) {
                pixels[y * side + x] = 0;
                continue;
            }

            const float rim = Glow(distance - 0.92f, 0, 0.15f, 1);
            const float crescent = Glow(u + 0.27f, v + 0.65f, 0.56f, 0.25f);
            const float glint = Glow(u + 0.44f, v + 0.53f, 0.27f, 0.12f);
            const float lower = Glow(u - 0.29f, v - 0.68f, 0.56f, 0.26f);
            const float pigment = std::clamp(0.12f + 0.49f * rim + 0.14f * lower + 0.11f * v,
                                             0.07f, 0.68f);
            const float reflection = Unit(0.58f * crescent + 0.76f * glint + 0.30f * lower);
            const auto channel = [&](int shift) {
                const int base = (DeepSeekHome::kBackgroundColor >> shift) & 255;
                const int color = (tint >> shift) & 255;
                const float glass = std::lerp(std::lerp(float(base), float(color), pigment),
                                              255.0f, reflection);
                const float offset = (dither[y & 3][x & 3] - 7.5f) * (shift == 8 ? 0.25f : 0.45f);
                return std::clamp(static_cast<int>(std::lerp(float(base), glass + offset, coverage)),
                                  0, 255);
            };
            pixels[y * side + x] = (channel(16) >> 3) << 11 | (channel(8) >> 2) << 5 |
                                  (channel(0) >> 3);
        }
    }
}

lv_area_t Bounds(lv_point_t center, int radius) {
    return {center.x - radius, center.y - radius, center.x + radius, center.y + radius};
}

lv_area_t EnclosingArea(const lv_area_t& a, const lv_area_t& b) {
    return {std::min(a.x1, b.x1), std::min(a.y1, b.y1),
            std::max(a.x2, b.x2), std::max(a.y2, b.y2)};
}
}  // namespace

void BadgeMotion::Setup(i2c_master_bus_handle_t bus, DeepSeekHome& dashboard,
                        BackdropFlush flush_backdrop) {
    for (const uint8_t address : std::array<uint8_t, 2>{0x6b, 0x6a}) {
        i2c_device_config_t config{};
        config.device_address = address;
        config.scl_speed_hz = 400000;
        if (i2c_master_bus_add_device(bus, &config, &sensor_) != ESP_OK) {
            continue;
        }
        uint8_t id = 0;
        if (i2c_master_transmit_receive(sensor_, &kIdentity, 1, &id, 1, kI2cTimeoutMs) == ESP_OK &&
            id == 0x05 && WriteRegister(kSensorEnable, 0) && WriteRegister(kInterface, kPowerDown)) {
            ESP_LOGI(kTag, "QMI8658 ready at 0x%02x", address);
            break;
        }
        i2c_master_bus_rm_device(sensor_);
        sensor_ = nullptr;
    }
    if (!sensor_) {
        ESP_LOGW(kTag, "QMI8658 unavailable");
        return;
    }

    constexpr auto format = LV_COLOR_FORMAT_RGB565;
    const auto stride = lv_draw_buf_width_to_stride(DISPLAY_WIDTH, format);
    const size_t frame_bytes = stride * DISPLAY_HEIGHT;
    size_t bytes = frame_bytes;
    for (const auto& bubble : bubbles_) {
        const int side = 2 * bubble.radius + 1;
        bytes += side * side * sizeof(uint16_t);
    }
    auto* storage = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!storage || lv_draw_buf_init(&buffer_, DISPLAY_WIDTH, DISPLAY_HEIGHT, format, stride,
                                    storage, frame_bytes) != LV_RESULT_OK) {
        heap_caps_free(storage);
        i2c_master_bus_rm_device(sensor_);
        sensor_ = nullptr;
        ESP_LOGW(kTag, "Could not allocate the spectrum backdrop");
        return;
    }

    auto* sprite = reinterpret_cast<uint16_t*>(storage + frame_bytes);
    for (auto& bubble : bubbles_) {
        const int side = 2 * bubble.radius + 1;
        bubble.sprite = sprite;
        DrawSprite(sprite, bubble.radius, bubble.color);
        sprite += side * side;
    }

    enabled_ = Settings("badge").GetBool("motion", true);
    flush_backdrop_ = std::move(flush_backdrop);
    image_ = lv_image_create(dashboard.BackgroundParent());
    lv_obj_remove_style_all(image_);
    lv_obj_remove_flag(image_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_image_set_src(image_, &buffer_);
    lv_obj_center(image_);
    lv_obj_move_to_index(image_, 0);
    lv_obj_add_event_cb(
        image_,
        [](lv_event_t* event) {
            lv_image_cache_drop(lv_image_get_src(lv_event_get_target_obj(event)));
            heap_caps_free(lv_event_get_user_data(event));
        },
        LV_EVENT_DELETE, storage);
    lv_obj_set_flag(image_, LV_OBJ_FLAG_HIDDEN, !enabled_);
#if CONFIG_PM_ENABLE
    esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "badge_bubbles", &motion_lock_);
#endif
    Render(true);
    timer_ = lv_timer_create(
        [](lv_timer_t* timer) { static_cast<BadgeMotion*>(lv_timer_get_user_data(timer))->Sample(); },
        kSampleMs, this);
    lv_timer_pause(timer_);
}

void BadgeMotion::SetVisible(bool visible) {
    if (visible_ != visible) {
        visible_ = visible;
        UpdateSensor();
    }
}

void BadgeMotion::SetScreenOn(bool on) {
    if (screen_on_ != on) {
        screen_on_ = on;
        UpdateSensor();
    }
}

void BadgeMotion::SetEnabled(bool enabled) {
    if (!sensor_ || enabled_ == enabled) {
        return;
    }
    enabled_ = enabled;
    Settings("badge", true).SetBool("motion", enabled_);
    lv_obj_set_flag(image_, LV_OBJ_FLAG_HIDDEN, !enabled_);
    UpdateSensor();
}

bool BadgeMotion::WriteRegister(uint8_t reg, uint8_t value) {
    const uint8_t bytes[] = {reg, value};
    return i2c_master_transmit(sensor_, bytes, sizeof(bytes), kI2cTimeoutMs) == ESP_OK;
}

void BadgeMotion::UpdateSensor() {
    if (!timer_) {
        return;
    }
    const bool powered = enabled_ && screen_on_ && visible_;
    if (powered && !sensor_running_) {
        sensor_running_ = WriteRegister(kInterface, kAutoIncrement) &&
                          WriteRegister(kAccelConfig, kLowPower128Hz) &&
                          WriteRegister(kSensorEnable, 1);
        if (!sensor_running_) {
            WriteRegister(kInterface, kPowerDown);
            ESP_LOGW(kTag, "Could not enable the accelerometer");
        }
    } else if (!powered && sensor_running_) {
        WriteRegister(kSensorEnable, 0);
        if (!WriteRegister(kInterface, kPowerDown)) {
            ESP_LOGW(kTag, "Could not power down the accelerometer");
        }
        sensor_running_ = false;
        gravity_sampled_ = false;
        last_tick_ = 0;
        for (auto& bubble : bubbles_) {
            bubble.velocity = {};
        }
    }
    if (sensor_running_) {
        lv_timer_reset(timer_);
        lv_timer_resume(timer_);
    } else {
        lv_timer_pause(timer_);
        SetBoost(false);
    }
}

void BadgeMotion::Sample() {
    uint8_t data[6]{};
    if (i2c_master_transmit_receive(sensor_, &kAccelX, 1, data, sizeof(data), kI2cTimeoutMs) !=
        ESP_OK) {
        return;
    }

    // In screen coordinates (USB at the bottom), the two in-plane axes are exchanged.
    const float x = DecodeAcceleration(data + 2);
    const float y = DecodeAcceleration(data);
    const float z = DecodeAcceleration(data + 4);
    const float magnitude = std::sqrt(x * x + y * y + z * z);
    const bool shaking = gravity_sampled_ && std::abs(magnitude - 1.0f) > 0.18f;
    if (!shaking && magnitude >= 0.56f && magnitude <= 1.55f) {
        const Vector2 sample{x / magnitude, y / magnitude};
        const Vector2 change{sample.x - gravity_.x, sample.y - gravity_.y};
        const float delta = change.x * change.x + change.y * change.y;
        if (!gravity_sampled_ || delta > 0.25f) {
            gravity_ = sample;
        } else if (delta > 0.004f * 0.004f) {
            const float response = delta > 0.000625f ? 0.96f : 0.82f;
            gravity_.x += change.x * response;
            gravity_.y += change.y * response;
        }
        gravity_sampled_ = true;
    }

    const auto now = lv_tick_get();
    const float seconds = last_tick_ ? std::clamp((now - last_tick_) * 0.001f, 0.004f, 0.042f)
                                     : kSampleMs * 0.001f;
    last_tick_ = now;
    const Vector2 tilt{DeadZone(gravity_.x, 0.006f), DeadZone(gravity_.y, 0.006f)};
    const Vector2 shake{std::clamp(DeadZone(x - gravity_.x, 0.045f), -1.1f, 1.1f),
                        std::clamp(DeadZone(y - gravity_.y, 0.045f), -1.1f, 1.1f)};
    Advance(seconds, tilt, shake);
    Render();
}

void BadgeMotion::Advance(float seconds, Vector2 tilt, Vector2 shake) {
    constexpr float gravity_pixels = 5700.0f;
    constexpr float shake_pixels = 4200.0f;
    constexpr float max_speed = 1500.0f;
    const int steps = std::max(1, static_cast<int>(std::ceil(seconds / 0.01f)));
    const float dt = seconds / steps;
    const float damping = 1.0f - 1.6f * dt;
    const Vector2 acceleration{gravity_pixels * tilt.x + shake_pixels * shake.x,
                               gravity_pixels * tilt.y + shake_pixels * shake.y};
    const float contact_speed =
        20.0f +
        2.0f * dt * std::sqrt(acceleration.x * acceleration.x + acceleration.y * acceleration.y);
    const float rim_damping = 1.0f - 5.0f * dt;
    for (int step = 0; step < steps; ++step) {
        for (auto& bubble : bubbles_) {
            bubble.velocity.x = (bubble.velocity.x + dt * acceleration.x) * damping;
            bubble.velocity.y = (bubble.velocity.y + dt * acceleration.y) * damping;
            const float speed_squared = bubble.velocity.x * bubble.velocity.x + bubble.velocity.y * bubble.velocity.y;
            if (speed_squared > max_speed * max_speed) {
                const float scale = max_speed / std::sqrt(speed_squared);
                bubble.velocity.x *= scale;
                bubble.velocity.y *= scale;
            }
            bubble.position.x += dt * bubble.velocity.x;
            bubble.position.y += dt * bubble.velocity.y;
        }

        for (size_t i = 0; i < bubbles_.size(); ++i) {
            auto& a = bubbles_[i];
            for (size_t j = i + 1; j < bubbles_.size(); ++j) {
                auto& b = bubbles_[j];
                const float dx = b.position.x - a.position.x;
                const float dy = b.position.y - a.position.y;
                const float minimum = a.radius + b.radius + 2.0f;
                const float distance_squared = dx * dx + dy * dy;
                if (distance_squared >= minimum * minimum) {
                    continue;
                }
                const float distance = std::sqrt(distance_squared);
                const Vector2 normal = distance > 0.001f ? Vector2{dx / distance, dy / distance}
                                                         : Vector2{1, 0};
                const float a_mass = a.radius * a.radius;
                const float b_mass = b.radius * b.radius;
                const float a_share = b_mass / (a_mass + b_mass);
                const float b_share = 1.0f - a_share;
                const float overlap = minimum - distance;
                a.position.x -= overlap * normal.x * a_share;
                a.position.y -= overlap * normal.y * a_share;
                b.position.x += overlap * normal.x * b_share;
                b.position.y += overlap * normal.y * b_share;
                const float closing = (a.velocity.x - b.velocity.x) * normal.x +
                                      (a.velocity.y - b.velocity.y) * normal.y;
                const float impulse =
                    std::max(0.0f, closing) * (closing < contact_speed ? 1.0f : 1.57f);
                a.velocity.x -= impulse * normal.x * a_share;
                a.velocity.y -= impulse * normal.y * a_share;
                b.velocity.x += impulse * normal.x * b_share;
                b.velocity.y += impulse * normal.y * b_share;
            }
        }

        for (auto& bubble : bubbles_) {
            const float limit = kWall - bubble.radius;
            const float distance_squared =
                bubble.position.x * bubble.position.x + bubble.position.y * bubble.position.y;
            if (distance_squared > limit * limit) {
                const float distance = std::sqrt(distance_squared);
                const Vector2 normal{bubble.position.x / distance, bubble.position.y / distance};
                bubble.position = {normal.x * limit, normal.y * limit};
                const float outward = bubble.velocity.x * normal.x + bubble.velocity.y * normal.y;
                if (outward > 0.0f) {
                    const float restitution = outward < contact_speed ? 0.0f : 0.58f;
                    const float normal_change = outward * (rim_damping + restitution);
                    bubble.velocity.x = rim_damping * bubble.velocity.x - normal_change * normal.x;
                    bubble.velocity.y = rim_damping * bubble.velocity.y - normal_change * normal.y;
                }
            }
        }
    }
}

void BadgeMotion::Render(bool initial) {
    std::array<lv_area_t, 6> damage{};
    size_t count = 0;
    if (initial) {
        damage[count++] = kScreen;
    }
    for (auto& bubble : bubbles_) {
        const lv_point_t center{kCenter + static_cast<int>(std::lround(bubble.position.x)),
                               kCenter + static_cast<int>(std::lround(bubble.position.y))};
        if (!initial && (center.x != bubble.painted.x || center.y != bubble.painted.y)) {
            const auto previous = Bounds(bubble.painted, bubble.radius);
            const auto next = Bounds(center, bubble.radius);
            auto area = EnclosingArea(previous, next);
            for (size_t i = 0; i < count;) {
                const auto joined = EnclosingArea(area, damage[i]);
                if (10 * lv_area_get_size(&joined) <=
                    11 * (lv_area_get_size(&area) + lv_area_get_size(&damage[i]))) {
                    area = joined;
                    damage[i] = damage[--count];
                } else {
                    ++i;
                }
            }
            damage[count++] = area;
        }
        bubble.painted = center;
    }
    SetBoost(!initial && count > 0);
    if (!count) {
        return;
    }

    for (const auto& area : std::span(damage.data(), count)) {
        for (int y = area.y1; y <= area.y2; ++y) {
            auto* output = reinterpret_cast<uint16_t*>(buffer_.data + y * buffer_.header.stride);
            std::fill(output + area.x1, output + area.x2 + 1, Rgb565(DeepSeekHome::kBackgroundColor));
        }
        for (const auto& bubble : bubbles_) {
            const auto bounds = Bounds(bubble.painted, bubble.radius);
            const lv_area_t intersection{std::max(area.x1, bounds.x1), std::max(area.y1, bounds.y1),
                                         std::min(area.x2, bounds.x2), std::min(area.y2, bounds.y2)};
            if (intersection.x1 > intersection.x2 || intersection.y1 > intersection.y2) {
                continue;
            }
            const auto side = lv_area_get_width(&bounds);
            for (int y = intersection.y1; y <= intersection.y2; ++y) {
                auto* output = reinterpret_cast<uint16_t*>(buffer_.data + y * buffer_.header.stride);
                const auto* sprite =
                    bubble.sprite + (y - bounds.y1) * side + intersection.x1 - bounds.x1;
                for (int x = intersection.x1; x <= intersection.x2; ++x) {
                    const uint16_t pixel = *sprite++;
                    if (pixel) {
                        output[x] = pixel;
                    }
                }
            }
        }
    }

    if (!initial && !flush_backdrop_(buffer_, std::span(damage.data(), count))) {
        for (const auto& area : std::span(damage.data(), count)) {
            lv_obj_invalidate_area(image_, &area);
        }
    }
}

void BadgeMotion::SetBoost(bool enabled) {
#if CONFIG_PM_ENABLE
    if (motion_lock_ && boosted_ != enabled) {
        const auto result = enabled ? esp_pm_lock_acquire(motion_lock_) : esp_pm_lock_release(motion_lock_);
        if (result == ESP_OK) {
            boosted_ = enabled;
        }
    }
#endif
}
#endif
