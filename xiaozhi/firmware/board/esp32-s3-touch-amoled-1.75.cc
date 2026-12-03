#include "wifi_board.h"
#include "display/lcd_display.h"
#include "esp_lcd_co5300.h"

#include "codecs/box_audio_codec.h"
#include "application.h"
#include "button.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "config.h"
#include "power_save_timer.h"
#include "axp2101.h"
#include "i2c_device.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include "esp_io_expander_tca9554.h"
#include "settings.h"

#include <esp_lcd_touch_cst9217.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include <esp_heap_caps.h>
#include <esp_pm.h>
#include <esp_sleep.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <material_symbols.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include "assets/lang_config.h"
#include "badge_connectivity.h"
#include "badge_listening.h"
#include "badge_motion.h"
#include "badge_settings.h"
#include "badge_theme.h"
#include "deepseek_home.h"
#include "lvgl_theme.h"
#include "mac_bridge.h"

LV_FONT_DECLARE(font_material_symbols_20_4);

#endif

#define TAG "WaveshareEsp32s3TouchAMOLED1inch75"

class Pmic : public Axp2101 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        // AXP2101 supports a 2 s cold start and a 6 s hardware shutdown fallback.
        WriteReg(0x27, (ReadReg(0x27) & ~0x0f) | 0x07);
        WriteReg(0x22, (ReadReg(0x22) & ~0x01) | 0x02);
        WriteReg(0x49, kPowerKeyIrqs);
        WriteReg(0x41, ReadReg(0x41) | kPowerKeyIrqs);
#else
        WriteReg(0x22, 0b110); // PWRON > OFFLEVEL as POWEROFF Source enable
        WriteReg(0x27, 0x10);  // hold 4s to power off
#endif

        // Disable All DCs but DC1
        WriteReg(0x80, 0x01);
        // Disable All LDOs
        WriteReg(0x90, 0x00);
        WriteReg(0x91, 0x00);

        // Set DC1 to 3.3V
        WriteReg(0x82, (3300 - 1500) / 100);

        // Set ALDO1 to 3.3V
        WriteReg(0x92, (3300 - 500) / 100);

        // Enable ALDO1(MIC)
        WriteReg(0x90, 0x01);

        WriteReg(0x64, 0x02); // CV charger voltage setting to 4.1V

        WriteReg(0x61, 0x02); // set Main battery precharge current to 50mA
        WriteReg(0x62, 0x08); // set Main battery charger current to 400mA ( 0x08-200mA, 0x09-300mA, 0x0A-400mA )
        WriteReg(0x63, 0x01); // set Main battery term charge current to 25mA
    }

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
    static constexpr uint8_t kReleased = 1 << 0;
    static constexpr uint8_t kPressed = 1 << 1;
    static constexpr uint8_t kPowerKeyIrqs = kReleased | kPressed;

    bool HasBattery() { return (ReadReg(0x00) & (1 << 3)) != 0; }

    bool UsbPowered() {
        constexpr uint8_t status = 0x00;
        uint8_t value = 0;
        return i2c_master_transmit_receive(i2c_device_, &status, 1, &value, 1, 25) != ESP_OK ||
               (value & (1 << 5)) != 0;
    }

    uint8_t ReadPowerKeyIrqs() {
        constexpr uint8_t status = 0x49;
        uint8_t events = 0;
        if (i2c_master_transmit_receive(i2c_device_, &status, 1, &events, 1, 25) != ESP_OK) {
            return 0;
        }
        events &= kPowerKeyIrqs;
        if (events) {
            const uint8_t clear[] = {status, events};
            if (i2c_master_transmit(i2c_device_, clear, sizeof(clear), 25) != ESP_OK) {
                return 0;
            }
        }
        return events;
    }
#endif
};

#define LCD_OPCODE_WRITE_CMD (0x02ULL)
#define LCD_OPCODE_READ_CMD (0x03ULL)
#define LCD_OPCODE_WRITE_COLOR (0x32ULL)

static const co5300_lcd_init_cmd_t vendor_specific_init[] = {
    // set display to qspi mode
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},

    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x06, 0x01, 0xD7}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xD1}, 4, 600},
    {0x11, NULL, 0, 600},
    {0x29, NULL, 0, 0},
};

// 在waveshare_amoled_1_75类之前添加新的显示类
class CustomLcdDisplay : public SpiLcdDisplay {
    static void AlignPanelArea(lv_area_t& area) {
        area.x1 &= ~1;
        area.y1 &= ~1;
        area.x2 |= 1;
        area.y2 |= 1;
    }

public:
    static void rounder_event_cb(lv_event_t* event) {
        AlignPanelArea(*static_cast<lv_area_t*>(lv_event_get_param(event)));
    }

    void ApplyBrightness(uint8_t brightness) {
        DisplayLockGuard lock(this);
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        const std::lock_guard transfer_lock(panel_mutex_);
        brightness_ = brightness;
        dimmed_ = false;
#endif
        WriteBrightnessLocked(brightness);
    }

    void ApplyDimBrightness(uint8_t brightness) {
        const std::lock_guard transfer_lock(panel_mutex_);
        WriteBrightnessLocked(brightness);
    }

    void WriteBrightnessLocked(uint8_t brightness) {
        const uint8_t value = 255 * brightness / 100;
        constexpr int command = (LCD_OPCODE_WRITE_CMD << 24) | (0x51 << 8);
        esp_lcd_panel_io_tx_param(panel_io_, command, &value, sizeof(value));
    }

    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle,
                     esp_lcd_panel_handle_t panel_handle,
                     int width,
                     int height,
                     int offset_x,
                     int offset_y,
                     bool mirror_x,
                     bool mirror_y,
                     bool swap_xy)
        : SpiLcdDisplay(io_handle, panel_handle,
                        width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy) {
        // Note: UI customization should be done in SetupUI(), not in constructor
        // to ensure lvgl objects are created before accessing them
    }

    virtual void SetupUI() override {
        // Call parent SetupUI() first to create all lvgl objects
        SpiLcdDisplay::SetupUI();

        DisplayLockGuard lock(this);
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        if (!reply_view_) {
            SetupRoundStatus();
            SetupReply();
        }
#else
        lv_obj_set_style_pad_left(status_bar_, LV_HOR_RES*  0.1, 0);
        lv_obj_set_style_pad_right(status_bar_, LV_HOR_RES*  0.1, 0);
#endif
        lv_display_add_event_cb(display_, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    }

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
    void SetTheme(Theme* theme) override {
        DisplayLockGuard lock(this);
        SpiLcdDisplay::SetTheme(theme);
        if (clock_label_) {
            StyleRoundColors();
            InvalidateStatusOverlay();
            RefreshPageCache(MainPage::Assistant);
        }
    }

    void SetStatus(const char* status) override {
        if (!status) {
            return;
        }
        DisplayLockGuard lock(this);
        const std::string_view text(status);
        if (clock_label_ && text.size() == 5 && text[2] == ':' &&
            text[0] >= '0' && text[0] <= '2' && text[3] >= '0' && text[3] <= '5') {
            if (text != lv_label_get_text(clock_label_)) {
                lv_label_set_text(clock_label_, status);
                InvalidateStatusOverlay();
            }
            return;
        }
        if (dictation_state_ != MacBridge::DictationState::Idle &&
            (text == Lang::Strings::CONNECTING || text == Lang::Strings::LISTENING)) {
            return;
        }
        const bool idle = text == Lang::Strings::STANDBY;
        const bool listening = text == Lang::Strings::LISTENING;
        const bool speaking = text == Lang::Strings::SPEAKING;
        const bool thinking = text == "思考中";
        assistant_speaking_ = speaking;
        assistant_busy_ = listening || speaking || thinking;
        if (reply_timer_ && (idle || listening)) {
            if (listening) {
                HideReply();
            } else if (reply_is_assistant_ && !lv_obj_has_flag(reply_card_, LV_OBJ_FLAG_HIDDEN)) {
                lv_timer_reset(reply_timer_);
                lv_timer_resume(reply_timer_);
            }
        }
        if (assistant_hint_) {
            SetAssistantHint(listening  ? "松开发送"
                             : speaking ? "轻点打断 · 按住续问"
                                        : "按住说话");
            const auto expression = listening  ? Expression::Listening
                                    : thinking ? Expression::Thinking
                                    : speaking ? Expression::Speaking
                                               : Expression::Idle;
            if (assistant_expression_ != expression) {
                assistant_expression_ = expression;
                lv_obj_invalidate(assistant_pixels_);
                RefreshPageCache(MainPage::Assistant);
            }
        }
        const char* label = idle        ? "小智 · 语音就绪"
                            : listening ? "请说，我在听。"
                            : thinking  ? "小智 · 正在思考"
                            : speaking  ? "小智 · 正在回复"
                                        : status;
        if (status_label_ && std::strcmp(label, lv_label_get_text(status_label_)) != 0) {
            RefreshPageCache(MainPage::Assistant);
        }
        SpiLcdDisplay::SetStatus(label);
    }

    void UpdateStatusBar(bool update_all) override {
        if (!ScreenOn()) {
            return;
        }
        const auto* previous_network_icon = network_icon_;
        const bool was_muted = muted_;
        SpiLcdDisplay::UpdateStatusBar(update_all);
        if (!connectivity_ || !battery_percent_) {
            return;
        }
        const auto status = connectivity_->GetStatus();
        const auto* network_icon = Board::GetInstance().GetNetworkStateIcon();
        const int measured = connectivity_->BatteryLevel();
        const int level = measured >= 0 && measured <= 100 ? measured : -1;
        DisplayLockGuard lock(this);
        if (network_icon_ != network_icon) {
            network_icon_ = network_icon;
            lv_label_set_text(network_label_, network_icon_);
        }
        if (previous_network_icon != network_icon_ || muted_ != was_muted) {
            InvalidateStatusOverlay();
        }
        const auto bluetooth_opacity = !status.ble_enabled ? LV_OPA_30
                                       : status.ble_connected ? LV_OPA_COVER : LV_OPA_60;
        if (lv_obj_get_style_text_opa(bluetooth_label_, LV_PART_MAIN) != bluetooth_opacity) {
            lv_obj_set_style_text_opa(bluetooth_label_, bluetooth_opacity, 0);
            InvalidateStatusOverlay();
        }
        if (last_battery_percent_ == level) {
            return;
        }
        last_battery_percent_ = level;
        InvalidateStatusOverlay();
        lv_obj_set_flag(battery_percent_, LV_OBJ_FLAG_HIDDEN, level < 0);
        if (level >= 0) {
            lv_label_set_text_fmt(battery_percent_, "%d%%", level);
            lv_obj_set_style_text_color(battery_percent_, StatusInk(level <= 15), 0);
        } else {
            battery_icon_ = nullptr;
            lv_label_set_text(battery_label_, "");
        }
    }

    bool SetEmotion(const char* emotion) override {
        if (!emotion) {
            return false;
        }
        DisplayLockGuard lock(this);
        if (assistant_face_) {
            const std::string_view name(emotion);
            return name == "neutral" || name == "robot_2";
        }
        return SpiLcdDisplay::SetEmotion(emotion);
    }

    void SetChatMessage(const char* role, const char* content) override {
        DisplayLockGuard lock(this);
        if (!reply_view_) {
            SpiLcdDisplay::SetChatMessage(role, content);
            return;
        }

        SpiLcdDisplay::ClearChatMessages();
        if (!content || !*content) {
            HideReply();
            return;
        }
        lv_timer_pause(reply_timer_);
        reply_is_assistant_ = role && std::strcmp(role, "assistant") == 0;
        lv_label_set_text(reply_label_, content);
        if (!hide_subtitle_) {
            ShowReply();
        }
    }

    void RemoveChatMessage(const char* role, const char* content) override {
        DisplayLockGuard lock(this);
        if (reply_label_ && reply_is_assistant_ && role && std::strcmp(role, "assistant") == 0 &&
            content && std::strcmp(lv_label_get_text(reply_label_), content) == 0) {
            HideReply();
        }
        SpiLcdDisplay::RemoveChatMessage(role, content);
    }

    void ClearChatMessages() override {
        DisplayLockGuard lock(this);
        if (!reply_timer_ || lv_timer_get_paused(reply_timer_)) {
            HideReply();
        }
        SpiLcdDisplay::ClearChatMessages();
    }

    void SetHideSubtitle(bool hide) override {
        DisplayLockGuard lock(this);
        SpiLcdDisplay::SetHideSubtitle(hide);
        if (!reply_view_) {
            return;
        }
        RefreshPageCache(MainPage::Assistant);
        if (hide) {
            lv_obj_add_flag(reply_card_, LV_OBJ_FLAG_HIDDEN);
            SetAssistantFaceCompact(false);
        } else if (*lv_label_get_text(reply_label_)) {
            ShowReply();
        }
    }

    void SetupDashboard(i2c_master_bus_handle_t bus, BadgeConnectivity& connectivity,
                        std::function<void()> power_off,
                        std::function<void(bool)> on_screen,
                        std::function<bool()> keep_awake) {
        DisplayLockGuard lock(this);
        connectivity_ = &connectivity;
        screen_changed_ = std::move(on_screen);
        keep_awake_ = std::move(keep_awake);
#if CONFIG_PM_ENABLE
        esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "badge_swipe", &motion_lock_);
#endif
        SetupDisplayBuffers();
        auto* theme = static_cast<LvglTheme*>(GetTheme());
        auto* screen = lv_screen_active();
        const auto* font = theme->text_font()->font();
        SetupMainPages(screen, *theme);
        backdrop_.Setup(bus, dashboard_,
                        [this](const lv_draw_buf_t& background, std::span<const lv_area_t> damage) {
                            return FlushBackdrop(background, damage);
                        });
        settings_.Setup(screen, font, connectivity, backdrop_, std::move(power_off), [this] {
            if (slide_ == Slide::None) {
                StartSlide(Slide::CloseSettings);
                AnimateSlide(DISPLAY_HEIGHT);
            }
        });
        listening_.Setup(screen, font);
        SetupToast(font);
        if (status_overlay_) {
            settings_frame_ready_ = settings_.CacheOverview(settings_frame_);
            page_cache_timer_ = lv_timer_create([](lv_timer_t* timer) {
                static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer))->CachePages();
            }, kIdleCacheMs, this);
            landing_timer_ = lv_timer_create([](lv_timer_t* timer) {
                auto* ui = static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer));
                if (ui->presented_landing_ == ui->landing_id_ || ui->transition_failed_) {
                    ui->FinishSlide(ui->slide_target_);
                }
            }, 8, this);
            lv_timer_pause(landing_timer_);
            lv_display_add_event_cb(display_, [](lv_event_t* event) {
                auto* ui = static_cast<CustomLcdDisplay*>(lv_event_get_user_data(event));
                if (!ui->compositing_) {
                    ui->RefreshStatusOverlay();
                }
            }, LV_EVENT_REFR_START, this);
        }
        lvgl_port_stop();
        lv_tick_set_cb([]() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); });
        lv_timer_enable(true);
        constexpr uint32_t kMotionRefreshMs = 14;
        lv_timer_set_period(lv_display_get_refr_timer(display_), kMotionRefreshMs);
        lv_timer_set_period(lv_anim_get_timer(), 8);
        lv_display_trigger_activity(display_);
        screen_timeout_ = lv_timer_create([](lv_timer_t* timer) {
            auto* self = static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer));
            if (!self->screen_on_) {
                return;
            }
            if (self->slide_ == Slide::None && self->motion_boosted_ &&
                esp_timer_get_time() >= self->touch_boost_until_us_) {
                self->SetMotionBoost(false);
            }
            if (self->IsDictating() || (self->keep_awake_ && self->keep_awake_())) {
                if (self->dimmed_) {
                    self->dimmed_ = false;
                    self->ApplyDimBrightness(self->brightness_);
                }
                lv_display_trigger_activity(self->display_);
                return;
            }
            const uint32_t inactive_ms = lv_display_get_inactive_time(self->display_);
            if (inactive_ms >= 90000) {
                self->dimmed_ = false;
                self->SetPanelEnabled(false);
            } else if (inactive_ms >= 30000) {
                if (!self->dimmed_) {
                    self->dimmed_ = true;
                    const uint8_t target = std::min<uint8_t>(self->brightness_, 15);
                    self->ApplyDimBrightness(target);
                }
            } else if (self->dimmed_) {
                self->dimmed_ = false;
                self->ApplyDimBrightness(self->brightness_);
            }
        }, 250, this);
        backdrop_.SetScreenOn(screen_on_);
        UpdateBackdropScene();
    }

    void AttachTouch(lv_indev_t* touch) {
        if (!touch) {
            return;
        }
        DisplayLockGuard lock(this);
        touch_ = touch;
        touch_read_ = lv_indev_get_read_cb(touch);
        lv_timer_set_period(lv_indev_get_read_timer(touch), 8);
        lv_indev_set_user_data(touch, this);
        lv_indev_set_long_press_time(touch, 320);
        lv_indev_set_read_cb(touch, [](lv_indev_t* input, lv_indev_data_t* data) {
            auto* self = static_cast<CustomLcdDisplay*>(lv_indev_get_user_data(input));
            self->touch_read_(input, data);
            auto* timer = lv_indev_get_read_timer(input);
            // Keep sampling even when the swipe takes over LVGL's pointer handling.
            if (self->screen_on_ && data->state == LV_INDEV_STATE_PRESSED &&
                lv_timer_get_paused(timer)) {
                lv_timer_reset(timer);
                lv_timer_resume(timer);
            }
            self->HandleTouch(input, *data);
        });
    }

    enum class AssistantTouch { StartListening, StopListening, Interrupt };

    void EnableAssistantTouch(std::function<void(AssistantTouch)> on_touch) {
        DisplayLockGuard lock(this);
        assistant_touch_ = std::move(on_touch);
        lv_obj_add_flag(assistant_face_, LV_OBJ_FLAG_CLICKABLE);
        for (auto* target : {assistant_face_, reply_card_, reply_view_}) {
            lv_obj_add_flag(target, LV_OBJ_FLAG_PRESS_LOCK);
            lv_obj_add_event_cb(
                target,
                [](lv_event_t* event) {
                    auto* self = static_cast<CustomLcdDisplay*>(lv_event_get_user_data(event));
                    self->HandleAssistantTouch(event);
                },
                LV_EVENT_ALL, this);
        }
    }

    void UpdateDashboard(const DeepSeekBalance::Update& update) {
        DisplayLockGuard lock(this);
        if (update.balance) {
            dashboard_.UpdateBalance(update.balance->amount.c_str(), update.balance->caption);
        }
        if (update.usage_changed) {
            dashboard_.UpdateUsage(update.usage);
        }
        if (update.balance || update.usage_changed) {
            RefreshPageCache(MainPage::DeepSeek);
        }
    }

    void ShowNotification(const char* notice, int duration_ms) override {
        DisplayLockGuard lock(this);
        if (!toast_) {
            SpiLcdDisplay::ShowNotification(notice, duration_ms);
            return;
        }
        lv_label_set_text(toast_, notice);
        lv_obj_remove_flag(toast_, LV_OBJ_FLAG_HIDDEN);
        lv_timer_set_period(toast_timer_, duration_ms);
        lv_timer_reset(toast_timer_);
        lv_timer_resume(toast_timer_);
    }

    void ShowNotification(const std::string& notice, int duration_ms) override {
        ShowNotification(notice.c_str(), duration_ms);
    }

    void SetDictationState(MacBridge::DictationState state) {
        DisplayLockGuard lock(this);
        if (dictation_state_ == state) {
            return;
        }
        const bool was_dictating = IsDictating();
        dictation_state_ = state;
        const bool dictating = IsDictating();
        if (dictating) {
            listening_.SetConnecting(state == MacBridge::DictationState::Connecting);
        }
        if (!screen_on_ || was_dictating == dictating) {
            return;
        }
        if (dictating) {
            CancelSlide();
            if (swipe_ != Swipe::Ready && touch_) {
                swipe_ = Swipe::Ignored;
                lv_indev_wait_release(touch_);
            }
            if (assistant_press_ == AssistantPress::Pending) {
                assistant_press_ = AssistantPress::Idle;
            }
        }
        listening_.SetVisible(dictating);
        SetNavigationVisible(!dictating && !settings_.IsVisible());
        UpdateBackdropScene();
        lv_display_trigger_activity(display_);
    }

    void PushDictationPeaks(const AudioStreamPacket::MicrophonePeaks& peaks) {
        listening_.PushPeaks(peaks);
    }

    void ShowAssistantPage() {
        DisplayLockGuard lock(this);
        if (!screen_on_ || (main_page_ == MainPage::Assistant && slide_ == Slide::None &&
                            !settings_.IsVisible())) {
            return;
        }
        CancelSlide();
        if (touch_ && swipe_ != Swipe::Ready) {
            swipe_ = Swipe::Ignored;
            lv_indev_wait_release(touch_);
        }
        settings_.Hide();
        main_page_ = MainPage::Assistant;
        PlaceCarousel(CurrentPageOffset());
        dashboard_.SetMoving(false);
        SetNavigationVisible(!IsDictating());
        UpdateBackdropScene();
        lv_obj_invalidate(lv_screen_active());
        lv_timer_ready(lv_display_get_refr_timer(display_));
    }

    void ToggleScreen() {
        DisplayLockGuard lock(this);
        SetPanelEnabled(!screen_on_);
        lv_display_trigger_activity(display_);
    }

    void NoteActivity() {
        DisplayLockGuard lock(this);
        if (screen_on_) {
            if (dimmed_) {
                dimmed_ = false;
                ApplyDimBrightness(brightness_);
            }
            lv_display_trigger_activity(display_);
        }
    }

    bool ScreenOn() {
        DisplayLockGuard lock(this);
        return screen_on_;
    }

private:
    static constexpr uint32_t kNavigationTrack = 0x829cc7;
    static constexpr uint32_t kIdleCacheMs = 220;
    enum class MainPage { DeepSeek, Assistant };
    enum class Swipe { Ready, Tracking, Dragging, Ignored };
    enum class Slide { None, Horizontal, OpenSettings, CloseSettings };
    enum class AssistantPress { Idle, Pending, Listening };
    enum class Expression { Idle, Listening, Thinking, Speaking };
    struct TransitionFrame {
        Slide slide;
        int position;
        size_t page;
        uint32_t landing = 0;
    };
    static constexpr auto kReplyInputFlags =
        static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    bool IsDictating() const { return dictation_state_ != MacBridge::DictationState::Idle; }

    void SetupMainPages(lv_obj_t* screen, const LvglTheme& theme) {
        lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
        auto* viewport = lv_obj_create(screen);
        lv_obj_remove_style_all(viewport);
        lv_obj_remove_flag(viewport, kReplyInputFlags);
        lv_obj_set_size(viewport, DISPLAY_WIDTH, DISPLAY_HEIGHT);

        const auto* font = theme.text_font()->font();
        dashboard_.Setup(viewport, font);
        assistant_page_ = lv_obj_create(viewport);
        lv_obj_remove_style_all(assistant_page_);
        lv_obj_remove_flag(assistant_page_, kReplyInputFlags);
        lv_obj_set_size(assistant_page_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_x(assistant_page_, DISPLAY_WIDTH);

        auto* assistant = lv_obj_create(assistant_page_);
        assistant_content_ = assistant;
        lv_obj_remove_style_all(assistant);
        lv_obj_remove_flag(assistant, kReplyInputFlags);
        lv_obj_set_size(assistant, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_style_bg_color(assistant, lv_color_hex(BadgeTheme::kSky), 0);
        lv_obj_set_style_bg_grad_color(assistant, lv_color_hex(BadgeTheme::kLilac), 0);
        lv_obj_set_style_bg_grad_dir(assistant, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(assistant, LV_OPA_COVER, 0);
        for (auto* child : {container_, emoji_box_, preview_image_, status_bar_, bottom_bar_,
                            low_battery_popup_, reply_card_}) {
            if (child && lv_obj_get_parent(child) == screen) {
                lv_obj_set_parent(child, assistant);
            }
        }
        lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        SetupAssistantFace(container_);
        assistant_hint_ = lv_label_create(assistant);
        lv_obj_set_style_text_font(assistant_hint_, font, 0);
        lv_obj_set_style_text_color(assistant_hint_, lv_color_hex(BadgeTheme::kBlue), 0);
        lv_obj_set_style_text_align(assistant_hint_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(assistant_hint_, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(assistant_hint_, 258, 0);
        lv_obj_set_style_bg_color(assistant_hint_, lv_color_hex(0xeaf1ff), 0);
        lv_obj_set_style_bg_opa(assistant_hint_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(assistant_hint_, lv_color_hex(0xd3e1f7), 0);
        lv_obj_set_style_border_width(assistant_hint_, 1, 0);
        lv_obj_set_style_radius(assistant_hint_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_ver(assistant_hint_, 6, 0);
        lv_obj_set_style_pad_hor(assistant_hint_, 18, 0);
        SetAssistantHint("按住说话");
        lv_obj_align(assistant_hint_, LV_ALIGN_TOP_MID, 0, 348);
        auto* top_layer = lv_display_get_layer_top(display_);
        settings_handle_ = Indicator(top_layer, 0, 46, 29, 3, kNavigationTrack);
        page_dots_[0] = Indicator(top_layer, -13, 400, 20, 5, BadgeTheme::kBlue);
        page_dots_[1] = Indicator(top_layer, 13, 400, 6, 5, kNavigationTrack);
        if (page_frames_[0].data) {
            for (auto* indicator : {settings_handle_, page_dots_[0], page_dots_[1]}) {
                lv_obj_set_style_bg_opa(indicator, LV_OPA_TRANSP, 0);
            }
            auto* buffer = lv_draw_buf_create(200, 40, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
            if (buffer) {
                status_overlay_ = buffer;
                lv_obj_set_style_opa_layered(top_bar_, LV_OPA_TRANSP, 0);
                lv_display_add_event_cb(display_, [](lv_event_t* event) {
                    lv_draw_buf_destroy(static_cast<lv_draw_buf_t*>(lv_event_get_user_data(event)));
                }, LV_EVENT_DELETE, buffer);
            }
        }
        StyleRoundColors();
    }

    void SetupAssistantFace(lv_obj_t* parent) {
        assistant_face_ = lv_obj_create(parent);
        lv_obj_remove_style_all(assistant_face_);
        lv_obj_remove_flag(assistant_face_, kReplyInputFlags);
        lv_obj_set_style_bg_opa(assistant_face_, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(assistant_face_, lv_color_hex(BadgeTheme::kSurface), 0);
        lv_obj_set_style_bg_grad_color(assistant_face_, lv_color_hex(0xd8e4ff), 0);
        lv_obj_set_style_bg_grad_dir(assistant_face_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_color(assistant_face_, lv_color_hex(0xc4d5f2), 0);
        lv_obj_set_style_border_width(assistant_face_, 1, 0);
        lv_obj_set_style_shadow_width(assistant_face_, 16, 0);
        lv_obj_set_style_shadow_ofs_y(assistant_face_, 5, 0);
        lv_obj_set_style_shadow_color(assistant_face_, lv_color_hex(0x95aed9), 0);
        lv_obj_set_style_shadow_opa(assistant_face_, LV_OPA_30, 0);
        lv_obj_set_style_border_color(assistant_face_, lv_color_hex(BadgeTheme::kViolet),
                                       LV_STATE_PRESSED);

        assistant_pixels_ = lv_obj_create(assistant_face_);
        lv_obj_remove_style_all(assistant_pixels_);
        lv_obj_remove_flag(assistant_pixels_, kReplyInputFlags);
        lv_obj_set_style_bg_opa(assistant_pixels_, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(assistant_pixels_, lv_color_hex(0x203568), 0);
        lv_obj_set_style_bg_grad_color(assistant_pixels_, lv_color_hex(0x142143), 0);
        lv_obj_set_style_bg_grad_dir(assistant_pixels_, LV_GRAD_DIR_VER, 0);
        lv_obj_add_event_cb(
            assistant_pixels_,
            [](lv_event_t* event) {
                auto* self = static_cast<CustomLcdDisplay*>(lv_event_get_user_data(event));
                self->PaintAssistantFace(lv_event_get_layer(event));
            },
            LV_EVENT_DRAW_MAIN, this);
        SetAssistantFaceCompact(false);
    }

    void SetAssistantFaceCompact(bool compact) {
        if (!assistant_face_) {
            return;
        }
        lv_obj_set_size(assistant_face_, compact ? 108 : 254, compact ? 64 : 169);
        lv_obj_align(assistant_face_, LV_ALIGN_TOP_MID, 0, compact ? 115 : 134);
        lv_obj_set_style_radius(assistant_face_, compact ? 15 : 28, 0);
        lv_obj_set_size(assistant_pixels_, compact ? 98 : 238, compact ? 54 : 153);
        lv_obj_set_style_radius(assistant_pixels_, compact ? 11 : 20, 0);
        lv_obj_center(assistant_pixels_);
    }

    void PaintAssistantFace(lv_layer_t* layer) const {
        static constexpr const char* faces[][6] = {
            {"00000000000", "00100000100", "00100000100", "00000000000", "01000000010",
             "00111111100"},
            {"00000000000", "01000000010", "00100000100", "00000000000", "00001110000",
             "00011111000"},
            {"00000000000", "00100000100", "00000000000", "00000000000", "00101010100",
             "00000000000"},
            {"00000000000", "00100000100", "00100000100", "00011111000", "00110001100",
             "00011111000"},
        };
        const auto& face = faces[static_cast<size_t>(assistant_expression_)];
        constexpr uint32_t lights[] = {0xb7ebff, 0x9ff6d6, 0xcfbbff, 0xfccaff};
        const auto lit = lights[static_cast<size_t>(assistant_expression_)];
        lv_area_t bounds;
        lv_obj_get_coords(assistant_pixels_, &bounds);
        const int step = lv_area_get_width(&bounds) / 14;
        const int left = bounds.x1 + (lv_area_get_width(&bounds) - step * 11) / 2;
        const int top = bounds.y1 + (lv_area_get_height(&bounds) - step * 6) / 2 - step / 3;
        lv_draw_rect_dsc_t dot;
        lv_draw_rect_dsc_init(&dot);
        for (int row = 0; row < 6; ++row) {
            for (int column = 0; column < 11; ++column) {
                const bool on = face[row][column] == '1';
                const int cell = step * (on ? 82 : 71) / 100;
                const int x = left + step * column + (step - cell) / 2;
                const int y = top + step * row + (step - cell) / 2;
                const lv_area_t area{x, y, x + cell - 1, y + cell - 1};
                dot.radius = on ? 3 : 2;
                dot.bg_color = lv_color_hex(on ? lit : 0x496292);
                dot.bg_opa = on ? LV_OPA_COVER : LV_OPA_50;
                lv_draw_rect(layer, &dot, &area);
            }
        }
    }

    static lv_obj_t* Indicator(lv_obj_t* parent, int x, int y, int width, int height, uint32_t color) {
        auto* object = lv_obj_create(parent);
        lv_obj_remove_style_all(object);
        lv_obj_remove_flag(object, kReplyInputFlags);
        lv_obj_set_size(object, width, height);
        lv_obj_set_style_radius(object, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(object, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
        lv_obj_align(object, LV_ALIGN_TOP_MID, x, y);
        return object;
    }

    void SetupToast(const lv_font_t* font) {
        toast_ = lv_label_create(lv_display_get_layer_top(display_));
        lv_obj_set_width(toast_, 294);
        lv_obj_align(toast_, LV_ALIGN_BOTTOM_MID, 0, -62);
        lv_obj_set_height(toast_, font->line_height + 16);
        lv_label_set_long_mode(toast_, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_align(toast_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(toast_, font, 0);
        lv_obj_set_style_text_color(toast_, lv_color_hex(BadgeTheme::kInk), 0);
        lv_obj_set_style_bg_color(toast_, lv_color_hex(BadgeTheme::kSurface), 0);
        lv_obj_set_style_border_color(toast_, lv_color_hex(BadgeTheme::kDivider), 0);
        lv_obj_set_style_border_width(toast_, 1, 0);
        lv_obj_set_style_bg_opa(toast_, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(toast_, 8, 0);
        lv_obj_set_style_radius(toast_, 13, 0);
        lv_obj_add_flag(toast_, LV_OBJ_FLAG_HIDDEN);
        toast_timer_ = lv_timer_create([](lv_timer_t* timer) {
            lv_obj_add_flag(static_cast<lv_obj_t*>(lv_timer_get_user_data(timer)), LV_OBJ_FLAG_HIDDEN);
            lv_timer_pause(timer);
        }, 2700, toast_);
        lv_timer_pause(toast_timer_);
    }

    void SetAssistantHint(const char* hint) {
        if (std::strcmp(lv_label_get_text(assistant_hint_), hint) != 0) {
            lv_label_set_text(assistant_hint_, hint);
        }
    }

    void SetNavigationVisible(bool visible) {
        navigation_visible_ = visible;
        for (auto* object : {settings_handle_, page_dots_[0], page_dots_[1]}) {
            lv_obj_invalidate(object);
            lv_obj_set_flag(object, LV_OBJ_FLAG_HIDDEN, !visible);
        }
    }

    void UpdateBackdropScene() {
        backdrop_.SetVisible(screen_on_ && main_page_ == MainPage::DeepSeek &&
                             slide_ == Slide::None && !IsDictating() && !settings_.IsVisible());
    }

    void SetMotionBoost(bool enabled) {
        if (motion_lock_ && motion_boosted_ != enabled) {
            const auto result = enabled ? esp_pm_lock_acquire(motion_lock_)
                                        : esp_pm_lock_release(motion_lock_);
            if (result == ESP_OK) {
                motion_boosted_ = enabled;
            }
        }
    }

    void SetupDisplayBuffers() {
        constexpr size_t kRowBytes = DISPLAY_WIDTH * sizeof(uint16_t);
        auto* internal = lv_display_get_buf_active(display_);
        if (!internal || internal->data_size < 4 * kRowBytes) {
            return;
        }

        const auto frame_bytes = lv_draw_buf_width_to_stride(DISPLAY_WIDTH, LV_COLOR_FORMAT_RGB565) *
                                 DISPLAY_HEIGHT;
        auto* frame = heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!frame) {
            ESP_LOGW(TAG, "Could not allocate display render buffer");
            return;
        }

        // Finish the port's outstanding transfer before replacing its completion callback.
        const esp_lcd_panel_io_callbacks_t callbacks{};
        if (esp_lcd_panel_io_tx_param(panel_io_, -1, nullptr, 0) != ESP_OK ||
            esp_lcd_panel_io_register_event_callbacks(panel_io_, &callbacks, nullptr) != ESP_OK) {
            heap_caps_free(frame);
            ESP_LOGW(TAG, "Could not switch to buffered panel transfers");
            return;
        }

        // Render each LVGL damage rectangle once. Only the CO5300 transfers use SRAM strips.
        dma_strips_ = internal->data;
        dma_strip_bytes_ = (internal->data_size / 2) & ~size_t{3};
        auto* page_pixels = static_cast<uint8_t*>(
            heap_caps_malloc(3 * frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (page_pixels) {
            constexpr auto format = LV_COLOR_FORMAT_RGB565;
            const auto stride = lv_draw_buf_width_to_stride(DISPLAY_WIDTH, format);
            for (size_t i = 0; i < page_frames_.size(); ++i) {
                lv_draw_buf_init(&page_frames_[i], DISPLAY_WIDTH, DISPLAY_HEIGHT, format, stride,
                                 page_pixels + i * frame_bytes, frame_bytes);
            }
            lv_draw_buf_init(&settings_frame_, DISPLAY_WIDTH, DISPLAY_HEIGHT, format, stride,
                             page_pixels + 2 * frame_bytes, frame_bytes);
            lv_display_add_event_cb(display_, [](lv_event_t* event) {
                heap_caps_free(lv_event_get_user_data(event));
            }, LV_EVENT_DELETE, page_pixels);
            transition_queue_ = xQueueCreate(1, sizeof(TransitionFrame));
            if (transition_queue_ &&
                xTaskCreatePinnedToCore(
                    [](void* context) { static_cast<CustomLcdDisplay*>(context)->TransferTransitions(); },
                    "badge_lcd", 4096, this, 2, nullptr, 1) != pdPASS) {
                vQueueDelete(transition_queue_);
                transition_queue_ = nullptr;
            }
        }
        lv_display_set_buffers(display_, frame, nullptr, frame_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
        lv_display_add_event_cb(display_, [](lv_event_t* event) {
            heap_caps_free(lv_event_get_user_data(event));
        }, LV_EVENT_DELETE, frame);
        lv_display_set_user_data(display_, this);
        lv_display_set_flush_cb(display_, [](lv_display_t* display, const lv_area_t* area,
                                            uint8_t* pixels) {
            auto* self = static_cast<CustomLcdDisplay*>(lv_display_get_user_data(display));
            self->FlushToPanel(*area, pixels, lv_display_get_buf_active(display)->header.stride);
            lv_display_flush_ready(display);
        });
    }

    size_t PageIndex() const { return static_cast<size_t>(main_page_); }

    void RefreshPageCache(MainPage page) {
        page_cache_dirty_[static_cast<size_t>(page)] = true;
        if (screen_on_ && page_cache_timer_) {
            lv_timer_resume(page_cache_timer_);
        }
    }

    void CachePages() {
        if (!screen_on_ || swipe_ != Swipe::Ready || slide_ != Slide::None) {
            return;
        }
        if (std::exchange(repaint_after_carousel_, false)) {
            dashboard_.SetMoving(false);
            lv_obj_invalidate(lv_screen_active());
            lv_timer_set_period(page_cache_timer_, kIdleCacheMs);
            return;
        }
        if (IsDictating()) {
            return;
        }
        if (!settings_.IsVisible() && !assistant_busy_) {
            const size_t i = 1 - PageIndex();
            if (page_cache_dirty_[i] || !page_cache_ready_[i]) {
                auto* page = i == 0 ? dashboard_.BackgroundParent() : assistant_content_;
                if (lv_snapshot_take_to_draw_buf(page, LV_COLOR_FORMAT_RGB565, &page_frames_[i]) ==
                    LV_RESULT_OK) {
                    page_cache_ready_[i] = true;
                    page_cache_dirty_[i] = false;
                    return;
                }
            }
        }
        if (settings_.CacheOverview(settings_frame_)) {
            settings_frame_ready_ = true;
        }
    }

    void InvalidateStatusOverlay() {
        if (status_overlay_) {
            status_overlay_dirty_ = true;
            lv_obj_invalidate(top_bar_);
        }
    }

    void RefreshStatusOverlay() {
        if (!status_overlay_ || !std::exchange(status_overlay_dirty_, false)) {
            return;
        }
        if (lv_snapshot_take_to_draw_buf(top_bar_, LV_COLOR_FORMAT_ARGB8888, status_overlay_) !=
            LV_RESULT_OK) {
            lv_obj_set_style_opa_layered(top_bar_, LV_OPA_COVER, 0);
            status_overlay_ = nullptr;
            StyleStatusColors();
            return;
        }
        lv_obj_get_coords(top_bar_, &status_overlay_area_);
        const int margin = (status_overlay_->header.w - lv_area_get_width(&status_overlay_area_)) / 2;
        lv_area_increase(&status_overlay_area_, margin, margin);
    }

    void PaintStatusOverlay(uint16_t* row, int x1, int x2, int y) const {
        const auto& area = status_overlay_area_;
        if (!status_overlay_ || y < area.y1 || y > area.y2) {
            return;
        }
        const auto* source = reinterpret_cast<const lv_color32_t*>(
            status_overlay_->data + (y - area.y1) * status_overlay_->header.stride);
        const int left = std::max<int>(x1, area.x1);
        const int right = std::min<int>(x2, area.x2);
        for (int x = left; x <= right; ++x) {
            const auto pixel = source[x - area.x1];
            if (pixel.alpha) {
                auto& background = row[x - x1];
                const auto ink = lv_color_make(pixel.red, pixel.green, pixel.blue);
                background = lv_color_16_16_mix(lv_color_to_u16(ink), background, pixel.alpha);
            }
        }
    }

    static lv_color_t NavigationDotColor(size_t index, int progress) {
        const auto accent = lv_color_hex(BadgeTheme::kBlue);
        const auto dim = lv_color_hex(kNavigationTrack);
        const int active = index == 0 ? 14 - progress : progress;
        return lv_color_mix(accent, dim, active * 255 / 14);
    }

    void PaintNavigation(uint16_t* row, int x1, int x2, int y, int progress) const {
        if (!page_frames_[0].data || progress < 0) {
            return;
        }
        const auto pill = [row, x1, x2, y](int center, int top, int width, int height,
                                          lv_color_t ink) {
            if (y < top || y >= top + height) {
                return;
            }
            const int inset = (y == top || y == top + height - 1) ? 1 : 0;
            const int left = center - (width + 1) / 2;
            const int from = std::max(x1, left + inset);
            const int to = std::min(x2 + 1, left + width - inset);
            if (from < to) {
                std::fill(row + (from - x1), row + (to - x1), lv_color_to_u16(ink));
            }
        };
        constexpr int center = DISPLAY_WIDTH / 2;
        if (y >= 46 && y <= 48) {
            pill(center, 46, 29, 3, lv_color_hex(kNavigationTrack));
        } else if (y >= 400 && y <= 404) {
            pill(center - 13, 400, 20 - progress, 5, NavigationDotColor(0, progress));
            pill(center + 13, 400, 6 + progress, 5, NavigationDotColor(1, progress));
        }
    }

    int NavigationProgress() const { return navigation_visible_ ? page_dot_progress_ : -1; }

    void FlushToPanel(const lv_area_t& area, const uint8_t* pixels, size_t stride) {
        if (compositing_) {
            return;
        }
        const auto width = lv_area_get_width(&area);
        if (status_overlay_ && screen_on_ && slide_ == Slide::None && swipe_ == Swipe::Ready &&
            !IsDictating() && !settings_.IsVisible() &&
            (!toast_ || lv_obj_has_flag(toast_, LV_OBJ_FLAG_HIDDEN))) {
            auto& page = page_frames_[PageIndex()];
            for (int y = area.y1; y <= area.y2; ++y) {
                std::memcpy(page.data + y * page.header.stride + area.x1 * sizeof(uint16_t),
                            pixels + (y - area.y1) * stride, width * sizeof(uint16_t));
            }
            if (width == DISPLAY_WIDTH && lv_area_get_height(&area) == DISPLAY_HEIGHT) {
                page_cache_ready_[PageIndex()] = true;
            }
            page_cache_dirty_[PageIndex()] = false;
        }
        TransferArea(area, NavigationProgress(), [&](uint16_t* row, int y, int x, int count) {
            const auto* source = pixels + (y - area.y1) * stride + (x - area.x1) * sizeof(uint16_t);
            std::memcpy(row, source, count * sizeof(uint16_t));
        });
    }

    bool FlushBackdrop(const lv_draw_buf_t& background, std::span<const lv_area_t> damage) {
        constexpr size_t page = static_cast<size_t>(MainPage::DeepSeek);
        auto* foreground = dashboard_.ForegroundFrame();
        if (!foreground || foreground->header.w != DISPLAY_WIDTH ||
            foreground->header.h != DISPLAY_HEIGHT || !status_overlay_ || status_overlay_dirty_ ||
            !page_cache_ready_[page] || page_cache_dirty_[page] || repaint_after_carousel_ ||
            !screen_on_ || PageIndex() != page || swipe_ != Swipe::Ready || slide_ != Slide::None ||
            compositing_ || IsDictating() || settings_.IsVisible() ||
            !lv_obj_has_flag(toast_, LV_OBJ_FLAG_HIDDEN)) {
            return false;
        }
        auto& frame = page_frames_[page];
        for (auto area : damage) {
            AlignPanelArea(area);
            const bool sent = TransferArea(area, NavigationProgress(), [&](uint16_t* row, int y, int x, int count) {
                const auto* color = background.data + y * background.header.stride + x * sizeof(uint16_t);
                const auto* detail = reinterpret_cast<const lv_color32_t*>(
                                         foreground->data + y * foreground->header.stride) +
                                     x;
                const auto bytes = count * sizeof(uint16_t);
                std::memcpy(row, color, bytes);
                constexpr int block_width = DeepSeekHome::kForegroundBlockWidth;
                uint32_t blocks =
                    dashboard_.ForegroundBlocks(y) & (~uint32_t{0} << (x / block_width));
                for (; blocks; blocks &= blocks - 1) {
                    const int left = std::countr_zero(blocks) * block_width - x;
                    if (left >= count) {
                        break;
                    }
                    const int end = std::min(count, left + block_width);
                    for (int column = std::max(0, left); column < end; ++column) {
                        const auto pixel = detail[column];
                        if (!pixel.alpha) {
                            continue;
                        }
                        if (pixel.alpha == LV_OPA_COVER) {
                            row[column] =
                                lv_color_to_u16(lv_color_make(pixel.red, pixel.green, pixel.blue));
                            continue;
                        }
                        // Match LVGL's ARGB8888 to RGB565 rounding when it repaints the page.
                        const auto background = row[column];
                        const int alpha = pixel.alpha;
                        const int inverse = LV_OPA_COVER - alpha;
                        const int red =
                            ((pixel.red >> 3) * alpha + (background >> 11) * inverse) >> 8;
                        const int green =
                            ((pixel.green >> 2) * alpha + ((background >> 5) & 63) * inverse) >> 8;
                        const int blue =
                            ((pixel.blue >> 3) * alpha + (background & 31) * inverse) >> 8;
                        row[column] = (red << 11) | (green << 5) | blue;
                    }
                }
                std::memcpy(frame.data + y * frame.header.stride + x * sizeof(uint16_t), row,
                            bytes);
            });
            if (!sent) {
                return false;
            }
        }
        // Let the port service the next due sample without another RTOS tick of event wait.
        lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr);
        return true;
    }

    template <class CopyRow>
    bool TransferArea(const lv_area_t& area, int progress, CopyRow copy_row) {
        const size_t row_bytes = lv_area_get_width(&area) * sizeof(uint16_t);
        const int32_t rows_per_strip = (dma_strip_bytes_ / row_bytes) & ~size_t{1};
        for (int32_t y = area.y1; y <= area.y2;) {
            const int32_t rows = std::min(rows_per_strip, area.y2 - y + 1);
            constexpr int center = DISPLAY_HEIGHT / 2;
            constexpr int radius = DISPLAY_WIDTH / 2 + 2;
            const int dy = std::clamp<int32_t>(center, y, y + rows - 1) - center;
            const auto extent = std::ceil(std::sqrt(static_cast<float>(radius * radius - dy * dy)));
            const int trim = std::max(0, DISPLAY_WIDTH / 2 - static_cast<int>(extent)) & ~1;
            const int x = std::max<int>(area.x1, trim);
            const int right = std::min<int>(area.x2 + 1, DISPLAY_WIDTH - trim);
            if (right <= x) {
                y += rows;
                continue;
            }
            const int count = right - x;
            const size_t visible_bytes = count * sizeof(uint16_t);
            const size_t bytes = visible_bytes * rows;
            auto* strip = dma_strips_ + dma_strip_index_ * dma_strip_bytes_;
            for (int row = 0; row < rows; ++row) {
                auto* output = reinterpret_cast<uint16_t*>(strip + row * visible_bytes);
                copy_row(output, y + row, x, count);
                PaintStatusOverlay(output, x, x + count - 1, y + row);
                PaintNavigation(output, x, x + count - 1, y + row, progress);
            }
            const size_t pixels = bytes / sizeof(uint16_t);
            auto* words = reinterpret_cast<uint32_t*>(strip);
            const size_t pairs = pixels / 2;
            for (size_t i = 0; i < pairs; ++i) {
                const uint32_t v = words[i];
                words[i] = ((v & 0x00ff00ffu) << 8) | ((v & 0xff00ff00u) >> 8);
            }
            if (pixels & 1) {
                auto* tail = reinterpret_cast<uint16_t*>(strip) + pixels - 1;
                *tail = static_cast<uint16_t>((*tail << 8) | (*tail >> 8));
            }
            // The next address-window command drains the previous alternating strip's DMA.
            const auto result = esp_lcd_panel_draw_bitmap(panel_, x, y, right, y + rows, strip);
            if (result != ESP_OK) {
                ESP_LOGW(TAG, "Could not update panel: %s", esp_err_to_name(result));
                return false;
            }
            dma_strip_index_ ^= 1;
            y += rows;
        }
        return true;
    }

    void TransferTransitions() {
        TransitionFrame frame;
        for (;;) {
            xQueuePeek(transition_queue_, &frame, portMAX_DELAY);
            {
                const std::lock_guard lock(panel_mutex_);
                if (xQueueReceive(transition_queue_, &frame, 0) == pdTRUE) {
                    DrawTransition(frame);
                }
            }
            lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr);
        }
    }

    void DrawTransition(const TransitionFrame& frame) {
        if (frame.landing && panel_offset_ == frame.position) {
            presented_landing_ = frame.landing;
            return;
        }
        panel_offset_ = frame.position;
        constexpr lv_area_t area{0, 0, DISPLAY_WIDTH - 1, DISPLAY_HEIGHT - 1};
        bool sent;
        if (frame.slide == Slide::Horizontal) {
            const int phase = CarouselPhase(frame.position);
            const int distance = phase % DISPLAY_WIDTH;
            const int split = DISPLAY_WIDTH - distance;
            const size_t left_page = phase >= DISPLAY_WIDTH ? 1 : 0;
            const auto& left = page_frames_[left_page];
            const auto& right = page_frames_[1 - left_page];
            sent = TransferArea(area, CarouselProgress(phase), [&](uint16_t* row, int y, int x, int count) {
                const int first = std::clamp(split - x, 0, count);
                if (first > 0) {
                    const auto* source =
                        left.data + y * left.header.stride + (distance + x) * sizeof(uint16_t);
                    std::memcpy(row, source, first * sizeof(uint16_t));
                }
                if (count > first) {
                    const auto* source =
                        right.data + y * right.header.stride + (x + first - split) * sizeof(uint16_t);
                    std::memcpy(row + first, source, (count - first) * sizeof(uint16_t));
                }
            });
        } else {
            const int open = frame.slide == Slide::OpenSettings ? frame.position
                                                                : DISPLAY_HEIGHT - frame.position;
            const int progress = open == 0 ? static_cast<int>(frame.page) * 14 : -1;
            sent = TransferArea(area, progress, [&](uint16_t* row, int y, int x, int count) {
                const auto& buffer = y < open ? settings_frame_ : page_frames_[frame.page];
                const int sy = y < open ? y + DISPLAY_HEIGHT - open : y - open;
                const auto* source = buffer.data + sy * buffer.header.stride + x * sizeof(uint16_t);
                std::memcpy(row, source, count * sizeof(uint16_t));
            });
        }
        if (!sent) {
            transition_failed_ = true;
        }
        if (frame.landing) {
            presented_landing_ = frame.landing;
        }
    }

    void StopCompositing(bool repaint = true) {
        if (!compositing_) {
            return;
        }
        lv_timer_pause(landing_timer_);
        xQueueReset(transition_queue_);
        {
            // A frame already in flight must finish before LVGL reuses the strips.
            const std::lock_guard lock(panel_mutex_);
        }
        compositing_ = false;
        lv_display_enable_invalidation(display_, true);
        if (transition_failed_.exchange(false) || repaint) {
            lv_obj_invalidate(lv_screen_active());
        }
    }

    void HandleAssistantTouch(lv_event_t* event) {
        const auto code = lv_event_get_code(event);
        switch (code) {
            case LV_EVENT_PRESSED:
                lv_indev_get_point(lv_event_get_indev(event), &assistant_press_start_);
                assistant_press_ = AssistantPress::Pending;
                lv_obj_add_state(assistant_face_, LV_STATE_PRESSED);
                if (!lv_timer_get_paused(reply_timer_)) {
                    lv_timer_reset(reply_timer_);
                }
                break;
            case LV_EVENT_PRESSING: {
                if (assistant_press_ != AssistantPress::Pending) {
                    break;
                }
                constexpr int kTouchSlop = 24;
                lv_point_t point;
                lv_indev_get_point(lv_event_get_indev(event), &point);
                if (std::abs(point.x - assistant_press_start_.x) > kTouchSlop ||
                    std::abs(point.y - assistant_press_start_.y) > kTouchSlop) {
                    assistant_press_ = AssistantPress::Idle;
                    lv_obj_remove_state(assistant_face_, LV_STATE_PRESSED);
                }
                break;
            }
            case LV_EVENT_LONG_PRESSED:
            case LV_EVENT_RELEASED: {
                lv_obj_remove_state(assistant_face_, LV_STATE_PRESSED);
                if (assistant_press_ != AssistantPress::Pending) {
                    break;
                }
                assistant_press_ = AssistantPress::Idle;
                auto* input = lv_event_get_indev(event);
                if (!screen_on_ || IsDictating() || main_page_ != MainPage::Assistant ||
                    settings_.IsVisible() || slide_ != Slide::None ||
                    lv_indev_get_press_moved(input) || lv_indev_get_scroll_obj(input)) {
                    break;
                }
                if (code == LV_EVENT_LONG_PRESSED) {
                    assistant_press_ = AssistantPress::Listening;
                    // Keep tracking the finger when starting a new turn hides the reply card.
                    lv_indev_wait_release(input);
                    assistant_touch_(AssistantTouch::StartListening);
                } else if (assistant_speaking_) {
                    assistant_touch_(AssistantTouch::Interrupt);
                } else if (!lv_timer_get_paused(reply_timer_)) {
                    HideReply();
                }
                break;
            }
            case LV_EVENT_PRESS_LOST:
                lv_obj_remove_state(assistant_face_, LV_STATE_PRESSED);
                if (assistant_press_ == AssistantPress::Pending) {
                    assistant_press_ = AssistantPress::Idle;
                }
                break;
            case LV_EVENT_SCROLL:
                if (!lv_timer_get_paused(reply_timer_)) {
                    lv_timer_reset(reply_timer_);
                }
                break;
            default:
                break;
        }
    }

    Slide SelectSlide(int dx, int dy) const {
        constexpr int kDragSlopPx = 9;
        const int width = std::abs(dx);
        const int height = std::abs(dy);
        const bool vertical = height >= kDragSlopPx && 5 * height >= 6 * width;
        if (settings_.IsVisible()) {
            return settings_.IsOverview() && vertical && dy < 0 ? Slide::CloseSettings
                                                                : Slide::None;
        }
        if (vertical && dy > 0 && swipe_start_.y <= 104) {
            return Slide::OpenSettings;
        }
        if (width >= kDragSlopPx && 5 * width >= 6 * height) {
            return Slide::Horizontal;
        }
        return Slide::None;
    }

    bool SlidingPages() const { return slide_ == Slide::Horizontal; }

    static int CarouselPhase(int offset) {
        constexpr int cycle = 2 * DISPLAY_WIDTH;
        return ((offset % cycle) + cycle) % cycle;
    }

    static int CarouselProgress(int phase) {
        const int assistant_share = phase < DISPLAY_WIDTH ? phase : 2 * DISPLAY_WIDTH - phase;
        return assistant_share * 14 / DISPLAY_WIDTH;
    }

    void PlaceCarousel(int offset) {
        if (carousel_offset_ == offset) {
            return;
        }
        carousel_offset_ = offset;
        const int phase = CarouselPhase(offset);
        const int distance = phase % DISPLAY_WIDTH;
        const bool assistant_on_left = phase >= DISPLAY_WIDTH;
        lv_obj_set_x(dashboard_.Page(), assistant_on_left ? DISPLAY_WIDTH - distance : -distance);
        lv_obj_set_x(assistant_page_, assistant_on_left ? -distance : DISPLAY_WIDTH - distance);

        const int progress = CarouselProgress(phase);
        if (progress != page_dot_progress_) {
            page_dot_progress_ = progress;
            lv_obj_invalidate(page_dots_[0]);
            lv_obj_invalidate(page_dots_[1]);
            lv_obj_set_width(page_dots_[0], 20 - progress);
            lv_obj_set_width(page_dots_[1], 6 + progress);
            if (!page_frames_[0].data) {
                lv_obj_set_style_bg_color(page_dots_[0], NavigationDotColor(0, progress), 0);
                lv_obj_set_style_bg_color(page_dots_[1], NavigationDotColor(1, progress), 0);
            }
        }
    }

    void MoveSlide(int distance) {
        if (slide_distance_ == distance) {
            return;
        }
        slide_distance_ = distance;
        if (compositing_ && transition_failed_) {
            StopCompositing();
        }
        if (compositing_) {
            const TransitionFrame frame{slide_, distance, PageIndex()};
            xQueueOverwrite(transition_queue_, &frame);
            lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr);
        } else if (SlidingPages()) {
            PlaceCarousel(distance);
        } else {
            const int y = slide_ == Slide::OpenSettings ? distance - DISPLAY_HEIGHT : -distance;
            settings_.MoveToY(y);
        }
    }

    void StartSlide(Slide slide) {
        slide_ = slide;
        slide_distance_ = SlidingPages() ? carousel_offset_ : 0;
        slide_origin_ = slide_distance_;
        slide_target_ = slide_distance_;
        SetMotionBoost(true);
        dashboard_.SetMoving(true);
        UpdateBackdropScene();
        bool use_cache = transition_queue_ && status_overlay_ && page_cache_ready_[PageIndex()] &&
                         lv_obj_has_flag(toast_, LV_OBJ_FLAG_HIDDEN);
        use_cache = use_cache &&
                    (SlidingPages() ? page_cache_ready_[1 - PageIndex()] : settings_frame_ready_);
        if (use_cache) {
            RefreshStatusOverlay();
            if (status_overlay_) {
                compositing_ = true;
                panel_offset_ = slide_distance_;
                lv_display_enable_invalidation(display_, false);
                lv_timer_pause(lv_display_get_refr_timer(display_));
            }
        }
        if (!SlidingPages()) {
            SetNavigationVisible(false);
            settings_.MoveToY(slide == Slide::OpenSettings ? -DISPLAY_HEIGHT : 0);
            if (slide == Slide::OpenSettings) {
                settings_.Show();
            }
            settings_.SetMoving(true);
        }
    }

    int CurrentPageOffset() const { return main_page_ == MainPage::DeepSeek ? 0 : DISPLAY_WIDTH; }

    void LandSlide(int target) {
        if (!compositing_) {
            FinishSlide(target);
            return;
        }
        slide_distance_ = target;
        const TransitionFrame frame{slide_, target, PageIndex(), ++landing_id_};
        xQueueOverwrite(transition_queue_, &frame);
        lv_timer_reset(landing_timer_);
        lv_timer_resume(landing_timer_);
    }

    void FinishSlide(int target) {
        const bool repaint_later = compositing_ && !transition_failed_;
        if (compositing_) {
            slide_distance_ = target;
        } else {
            MoveSlide(target);
        }
        if (SlidingPages()) {
            main_page_ =
                (target / DISPLAY_WIDTH) % 2 == 0 ? MainPage::DeepSeek : MainPage::Assistant;
            PlaceCarousel(CurrentPageOffset());
        } else if ((target != 0) == (slide_ == Slide::CloseSettings)) {
            settings_.Hide();
            SetNavigationVisible(true);
            RefreshPageCache(MainPage::DeepSeek);
            RefreshPageCache(MainPage::Assistant);
        } else {
            settings_.MoveToY(0);
            settings_.SetMoving(false);
        }
        if (repaint_later) {
            // The panel already shows the landing frame; let touch run before refreshing widgets.
            repaint_after_carousel_ = true;
            lv_timer_set_period(page_cache_timer_, 38);
            lv_timer_reset(page_cache_timer_);
            lv_timer_resume(page_cache_timer_);
        } else {
            dashboard_.SetMoving(false);
        }
        StopCompositing(!repaint_later);
        slide_ = Slide::None;
        SetMotionBoost(false);
        UpdateBackdropScene();
    }

    void CancelSlide() {
        if (slide_ != Slide::None) {
            lv_anim_delete(this, nullptr);
            StopCompositing();
            FinishSlide(SlidingPages() ? CurrentPageOffset() : 0);
        }
    }

    void SettleSlide() {
        const int speed = esp_timer_get_time() - slide_moved_us_ <= 105000 ? slide_speed_ : 0;
        constexpr int kFlickSpeed = 320;
        if (SlidingPages()) {
            constexpr int kFlickDistancePx = 16;
            constexpr int kCommitDistancePx = 76;
            const int moved = slide_distance_ - slide_origin_;
            const int direction = moved >= 0 ? 1 : -1;
            const int projection =
                direction * moved + std::clamp(direction * speed * 90 / 1000, -70, 70);
            const bool advance =
                std::abs(moved) >= kFlickDistancePx &&
                (projection >= kCommitDistancePx || direction * speed >= kFlickSpeed);
            // A new flick advances from the page already selected by the preceding release.
            AnimateSlide(advance ? slide_target_ + direction * DISPLAY_WIDTH : slide_target_,
                         speed);
            return;
        }

        constexpr int kCommitDistancePx = 88;
        constexpr int kFlickDistancePx = 21;
        if (slide_origin_ > 0 && std::abs(slide_distance_ - slide_origin_) < 9) {
            AnimateSlide(slide_target_);
            return;
        }
        const int threshold = slide_origin_ == 0 ? kCommitDistancePx : DISPLAY_HEIGHT / 2;
        const int projected = slide_distance_ + std::clamp(speed * 90 / 1000, -72, 72);
        const bool commit =
            slide_distance_ >= kFlickDistancePx && (speed >= kFlickSpeed || projected >= threshold);
        AnimateSlide(commit ? DISPLAY_HEIGHT : 0, speed);
    }

    void AnimateSlide(int target, int speed = 0) {
        slide_target_ = target;
        if (slide_distance_ == target) {
            LandSlide(target);
            return;
        }
        const int delta = target - slide_distance_;
        const int travel = std::abs(delta);
        const int span = SlidingPages() ? DISPLAY_WIDTH : DISPLAY_HEIGHT;
        const int duration = std::min(365, 128 + 154 * travel / span);
        slide_launch_ = std::clamp(speed * duration / (1000.0f * delta), 0.95f, 2.8f);

        lv_anim_t animation;
        lv_anim_init(&animation);
        lv_anim_set_var(&animation, this);
        lv_anim_set_user_data(&animation, this);
        lv_anim_set_values(&animation, slide_distance_, target);
        lv_anim_set_duration(&animation, duration);
        lv_anim_set_path_cb(&animation, [](const lv_anim_t* animation) {
            const auto* self = static_cast<const CustomLcdDisplay*>(animation->var);
            const float time = std::clamp(
                animation->act_time / static_cast<float>(animation->duration), 0.0f, 1.0f);
            const float remaining = 1.0f - time;
            const float fraction = time * time * (3.0f - 2.0f * time) +
                                   self->slide_launch_ * time * remaining * remaining;
            return static_cast<int32_t>(
                std::lround(animation->start_value +
                            fraction * (animation->end_value - animation->start_value)));
        });
        lv_anim_set_exec_cb(&animation, [](void* object, int32_t distance) {
            static_cast<CustomLcdDisplay*>(object)->MoveSlide(distance);
        });
        lv_anim_set_completed_cb(&animation, [](lv_anim_t* animation) {
            auto* self = static_cast<CustomLcdDisplay*>(lv_anim_get_user_data(animation));
            self->LandSlide(self->slide_target_);
        });
        lv_anim_start(&animation);
    }

    void HandleTouch(lv_indev_t* input, lv_indev_data_t& data) {
        const bool pressed = data.state == LV_INDEV_STATE_PRESSED;
        if (!pressed && assistant_press_ == AssistantPress::Listening) {
            assistant_press_ = AssistantPress::Idle;
            assistant_touch_(AssistantTouch::StopListening);
        }
        if (!screen_on_) {
            HandleWakeTouch(data);
            data.state = LV_INDEV_STATE_RELEASED;
            return;
        }
        if (pressed) {
            if (dimmed_) {
                dimmed_ = false;
                ApplyDimBrightness(brightness_);
                lv_display_trigger_activity(display_);
            }
            touch_boost_until_us_ = esp_timer_get_time() + 500000;
            SetMotionBoost(true);
        }
        if (!pressed) {
            if (swipe_ == Swipe::Dragging) {
                SettleSlide();
            }
            if (swipe_ != Swipe::Ready) {
                swipe_ = Swipe::Ready;
                if (slide_ == Slide::None) {
                    dashboard_.SetMoving(false);
                }
                UpdateBackdropScene();
            }
            return;
        }
        if (swipe_ == Swipe::Ignored) {
            return;
        }
        if (swipe_ == Swipe::Ready) {
            swipe_start_ = data.point;
            slide_speed_ = 0;
            slide_moved_us_ = esp_timer_get_time();
            slide_origin_ = slide_ == Slide::None ? 0 : slide_distance_;
            if (IsDictating()) {
                swipe_ = Swipe::Ignored;
                lv_indev_wait_release(input);
            } else if (slide_ != Slide::None) {
                lv_anim_delete(this, nullptr);
                if (compositing_) {
                    lv_timer_pause(landing_timer_);
                    xQueueReset(transition_queue_);
                    slide_distance_ = slide_origin_ = panel_offset_.load();
                }
                swipe_ = Swipe::Dragging;
                lv_indev_wait_release(input);
            } else {
                swipe_ = Swipe::Tracking;
            }
            dashboard_.SetMoving(true);
            UpdateBackdropScene();
            return;
        }

        const auto now = esp_timer_get_time();
        const int dx = data.point.x - swipe_start_.x;
        const int dy = data.point.y - swipe_start_.y;
        if (swipe_ == Swipe::Tracking) {
            if (assistant_press_ == AssistantPress::Listening || lv_indev_get_scroll_obj(input)) {
                swipe_ = Swipe::Ignored;
                return;
            }
            const auto slide = SelectSlide(dx, dy);
            if (slide == Slide::None) {
                return;
            }
            swipe_ = Swipe::Dragging;
            assistant_press_ = AssistantPress::Idle;
            lv_obj_remove_state(assistant_face_, LV_STATE_PRESSED);
            lv_indev_wait_release(input);
            StartSlide(slide);
        }
        int position;
        if (SlidingPages()) {
            const int lower = std::min(slide_origin_, slide_target_ - DISPLAY_WIDTH);
            const int upper = std::max(slide_origin_, slide_target_ + DISPLAY_WIDTH);
            position = std::clamp(slide_origin_ - dx, lower, upper);
        } else {
            const int distance = slide_ == Slide::OpenSettings ? dy : -dy;
            position = std::clamp(slide_origin_ + distance, 0, DISPLAY_HEIGHT);
        }
        const int delta = position - slide_distance_;
        if (std::abs(delta) >= 2) {
            const int speed = std::clamp<int64_t>(
                delta * 1000000LL / std::max<int64_t>(now - slide_moved_us_, 8000), -4500, 4500);
            slide_speed_ = slide_speed_ == 0 || now - slide_moved_us_ > 75000
                               ? speed
                               : (slide_speed_ + 2 * speed) / 3;
            slide_moved_us_ = now;
        }
        MoveSlide(position);
    }

    void HandleWakeTouch(const lv_indev_data_t& data) {
        constexpr int64_t kTapDurationUs = 250000;
        constexpr int64_t kBetweenTapsUs = 350000;
        constexpr int kTapSlopPx = 24;
        const auto now = esp_timer_get_time();
        if (data.state == LV_INDEV_STATE_PRESSED) {
            if (!wake_touch_down_us_) {
                wake_touch_down_us_ = now;
                wake_touch_point_ = data.point;
                wake_touch_moved_ = false;
            } else if (std::abs(data.point.x - wake_touch_point_.x) > kTapSlopPx ||
                       std::abs(data.point.y - wake_touch_point_.y) > kTapSlopPx) {
                wake_touch_moved_ = true;
            }
            return;
        }
        if (!wake_touch_down_us_) {
            return;
        }
        const auto began = wake_touch_down_us_;
        wake_touch_down_us_ = 0;
        if (wake_touch_moved_ || now - began > kTapDurationUs) {
            last_wake_tap_us_ = 0;
        } else if (last_wake_tap_us_ && began - last_wake_tap_us_ <= kBetweenTapsUs) {
            SetPanelEnabled(true);
            lv_display_trigger_activity(display_);
        } else {
            last_wake_tap_us_ = now;
        }
    }

    void SetupReply() {
        reply_card_ = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(reply_card_);
        lv_obj_set_size(reply_card_, 326, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_hor(reply_card_, 16, 0);
        lv_obj_set_style_pad_ver(reply_card_, 11, 0);
        lv_obj_set_style_radius(reply_card_, 20, 0);
        lv_obj_set_style_bg_color(reply_card_, lv_color_hex(BadgeTheme::kSurface), 0);
        lv_obj_set_style_bg_opa(reply_card_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(reply_card_, lv_color_hex(0xd5e2f6), 0);
        lv_obj_set_style_border_width(reply_card_, 1, 0);
        lv_obj_set_style_shadow_width(reply_card_, 14, 0);
        lv_obj_set_style_shadow_ofs_y(reply_card_, 4, 0);
        lv_obj_set_style_shadow_color(reply_card_, lv_color_hex(0x9bb3dc), 0);
        lv_obj_set_style_shadow_opa(reply_card_, LV_OPA_30, 0);
        lv_obj_remove_flag(reply_card_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(reply_card_, LV_ALIGN_CENTER, 0, 32);

        reply_view_ = lv_obj_create(reply_card_);
        lv_obj_remove_style_all(reply_view_);
        lv_obj_set_size(reply_view_, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(reply_view_, lv_color_hex(kNavigationTrack), LV_PART_SCROLLBAR);
        lv_obj_set_style_bg_opa(reply_view_, LV_OPA_70, LV_PART_SCROLLBAR);
        lv_obj_set_style_width(reply_view_, 3, LV_PART_SCROLLBAR);
        lv_obj_set_scroll_dir(reply_view_, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(reply_view_, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_remove_flag(reply_view_, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(reply_view_, LV_OBJ_FLAG_GESTURE_BUBBLE);

        reply_label_ = lv_label_create(reply_view_);
        lv_obj_set_width(reply_label_, lv_pct(96));
        lv_obj_set_align(reply_label_, LV_ALIGN_TOP_MID);
        lv_label_set_long_mode(reply_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(reply_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(reply_label_, lv_color_hex(BadgeTheme::kInk), 0);
        lv_obj_set_style_text_line_space(reply_label_, 6, 0);
        reply_timer_ = lv_timer_create(
            [](lv_timer_t* timer) {
                auto* self = static_cast<CustomLcdDisplay*>(lv_timer_get_user_data(timer));
                self->HideReply();
            },
            4000, this);
        HideReply();
    }

    void SetupRoundStatus() {
        constexpr auto interactive =
            static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_parent(top_bar_, lv_display_get_layer_top(display_));
        lv_obj_remove_flag(top_bar_, interactive);
        lv_obj_set_width(top_bar_, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(top_bar_, 0, 0);
        lv_obj_set_style_pad_column(top_bar_, 4, 0);
        lv_obj_set_style_border_width(top_bar_, 0, 0);
        lv_obj_set_style_bg_opa(top_bar_, LV_OPA_TRANSP, 0);
        lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_align(top_bar_, LV_ALIGN_TOP_MID, 0, 18);

        clock_label_ = lv_label_create(top_bar_);
        lv_obj_move_to_index(clock_label_, 0);
        lv_obj_set_style_text_font(clock_label_, &lv_font_montserrat_16, 0);
        lv_obj_set_style_pad_right(clock_label_, 5, 0);
        lv_label_set_text(clock_label_, "--:--");

        auto* right_icons = lv_obj_get_parent(battery_label_);
        lv_obj_remove_flag(right_icons, interactive);
        lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
        lv_obj_set_style_pad_column(right_icons, 2, 0);
        lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
        bluetooth_label_ = lv_label_create(right_icons);
        lv_label_set_text(bluetooth_label_, MATERIAL_SYMBOLS_BLUETOOTH);
        lv_obj_set_style_text_font(bluetooth_label_, &font_material_symbols_20_4, 0);
        lv_obj_set_style_text_opa(bluetooth_label_, LV_OPA_50, 0);
        battery_percent_ = lv_label_create(right_icons);
        lv_obj_set_style_text_font(battery_percent_, &lv_font_montserrat_16, 0);
        for (auto* label : {clock_label_, network_label_, mute_label_, bluetooth_label_, battery_percent_}) {
            lv_obj_set_style_bg_opa(label, LV_OPA_TRANSP, 0);
        }
        lv_obj_add_flag(battery_percent_, LV_OBJ_FLAG_HIDDEN);

        lv_obj_remove_flag(status_bar_, interactive);
        lv_obj_set_size(status_bar_, 276, 32);
        lv_obj_set_style_pad_all(status_bar_, 1, 0);
        lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);
        lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 77);
        for (auto* label : {status_label_, notification_label_}) {
            lv_obj_set_size(label, 264,
                            lv_obj_get_style_text_font(label, LV_PART_MAIN)->line_height);
            lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        }
        StyleRoundColors();
    }

    void StyleRoundColors() {
        lv_obj_set_style_bg_opa(top_bar_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_image_src(container_, nullptr, 0);
        lv_obj_set_style_bg_opa(container_, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(container_, LV_OBJ_FLAG_SCROLLABLE);
        for (auto* label : {status_label_, notification_label_, emoji_label_, chat_message_label_}) {
            if (label) {
                lv_obj_set_style_text_color(label, lv_color_hex(BadgeTheme::kInk), 0);
            }
        }
        for (auto* icon : {network_label_, mute_label_, bluetooth_label_}) {
            lv_obj_set_style_text_font(icon, &font_material_symbols_20_4, 0);
        }
        StyleStatusColors();
    }

    lv_color_t StatusInk(bool warning) const {
        return lv_color_hex(warning ? BadgeTheme::kCoral : BadgeTheme::kInk);
    }

    void StyleStatusColors() {
        for (auto* label : {clock_label_, network_label_, mute_label_, bluetooth_label_}) {
            lv_obj_set_style_text_color(label, StatusInk(false), 0);
        }
        lv_obj_set_style_text_color(battery_percent_,
                                    StatusInk(last_battery_percent_ >= 0 && last_battery_percent_ <= 15), 0);
    }

    void ShowReply() {
        constexpr int kMaxLines = 5;
        const int height = lv_obj_get_style_text_font(reply_label_, LV_PART_MAIN)->line_height;
        const int spacing = lv_obj_get_style_text_line_space(reply_label_, LV_PART_MAIN);
        const int max_height = height * kMaxLines + spacing * (kMaxLines - 1);
        lv_obj_set_style_max_height(reply_view_, std::min(148, max_height), 0);
        SetAssistantFaceCompact(true);
        lv_obj_remove_flag(reply_card_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_update_layout(reply_view_);
        lv_obj_scroll_to_y(reply_view_, 0, LV_ANIM_OFF);
        RefreshPageCache(MainPage::Assistant);
        if (screen_on_) {
            lv_display_trigger_activity(display_);
        }
    }

    void HideReply() {
        if (reply_card_) {
            if (!lv_obj_has_flag(reply_card_, LV_OBJ_FLAG_HIDDEN)) {
                RefreshPageCache(MainPage::Assistant);
            }
            lv_timer_pause(reply_timer_);
            lv_obj_add_flag(reply_card_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(reply_label_, "");
            SetAssistantFaceCompact(false);
        }
    }

    void SetPanelEnabled(bool enabled) {
        if (screen_on_ == enabled) {
            return;
        }
        CancelSlide();
        constexpr int kSleepInCmd = (LCD_OPCODE_WRITE_CMD << 24) | (0x10 << 8);
        constexpr int kSleepOutCmd = (LCD_OPCODE_WRITE_CMD << 24) | (0x11 << 8);
        esp_err_t result = ESP_OK;
        {
            const std::lock_guard transfer_lock(panel_mutex_);
            if (enabled) {
                result = esp_lcd_panel_io_tx_param(panel_io_, kSleepOutCmd, nullptr, 0);
                if (result == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(120));
                    result = esp_lcd_panel_disp_on_off(panel_, true);
                    if (result == ESP_OK) {
                        WriteBrightnessLocked(brightness_);
                    }
                }
            } else {
                result = esp_lcd_panel_disp_on_off(panel_, false);
                if (result == ESP_OK) {
                    esp_lcd_panel_io_tx_param(panel_io_, kSleepInCmd, nullptr, 0);
                    vTaskDelay(pdMS_TO_TICKS(5));
                }
            }
        }
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "Could not change panel state: %s", esp_err_to_name(result));
            return;
        }
        screen_on_ = enabled;
        dimmed_ = false;
        if (enabled) {
            screen_changed_(true);
        }
        swipe_ = Swipe::Ready;
        repaint_after_carousel_ = false;
        dashboard_.SetMoving(false);
        lv_display_enable_invalidation(display_, enabled);
        backdrop_.SetScreenOn(enabled);
        auto* refresh = lv_display_get_refr_timer(display_);
        if (enabled) {
            main_page_ = MainPage::DeepSeek;
            PlaceCarousel(0);
            RefreshPageCache(MainPage::Assistant);
            listening_.SetVisible(IsDictating());
            SetNavigationVisible(!IsDictating());
            lv_timer_reset(screen_timeout_);
            lv_timer_resume(screen_timeout_);
            if (refresh) {
                lv_timer_resume(refresh);
                lv_timer_ready(refresh);
            }
            lv_obj_invalidate(lv_screen_active());
            Application::GetInstance().Schedule([this] { UpdateStatusBar(true); });
        } else {
            if (std::exchange(assistant_press_, AssistantPress::Idle) == AssistantPress::Listening) {
                assistant_touch_(AssistantTouch::StopListening);
            }
            lv_obj_remove_state(assistant_face_, LV_STATE_PRESSED);
            SetMotionBoost(false);
            settings_.Hide();
            listening_.SetVisible(false);
            lv_obj_add_flag(toast_, LV_OBJ_FLAG_HIDDEN);
            lv_timer_pause(toast_timer_);
            if (reply_timer_) {
                lv_timer_pause(reply_timer_);
            }
            lv_timer_pause(screen_timeout_);
            if (page_cache_timer_) {
                lv_timer_pause(page_cache_timer_);
            }
            if (refresh) {
                lv_timer_pause(refresh);
            }
        }
        UpdateBackdropScene();
        last_wake_tap_us_ = 0;
        wake_touch_down_us_ = 0;
        if (!enabled) {
            screen_changed_(false);
        }
    }

    DeepSeekHome dashboard_;
    BadgeSettings settings_;
    BadgeListening listening_;
    BadgeMotion backdrop_;
    BadgeConnectivity* connectivity_ = nullptr;
    uint8_t* dma_strips_ = nullptr;
    size_t dma_strip_bytes_ = 0;
    size_t dma_strip_index_ = 0;
    std::array<lv_draw_buf_t, 2> page_frames_{};
    lv_draw_buf_t settings_frame_{};
    bool settings_frame_ready_ = false;
    std::array<bool, 2> page_cache_ready_{};
    std::array<bool, 2> page_cache_dirty_{};
    lv_timer_t* page_cache_timer_ = nullptr;
    lv_timer_t* landing_timer_ = nullptr;
    lv_draw_buf_t* status_overlay_ = nullptr;
    lv_area_t status_overlay_area_{0, 0, -1, -1};
    bool status_overlay_dirty_ = true;
    bool compositing_ = false;
    bool repaint_after_carousel_ = false;
    bool navigation_visible_ = true;
    QueueHandle_t transition_queue_ = nullptr;
    std::mutex panel_mutex_;
    std::atomic<int> panel_offset_{0};
    std::atomic<bool> transition_failed_{false};
    std::atomic<uint32_t> presented_landing_{0};
    uint32_t landing_id_ = 0;
    esp_pm_lock_handle_t motion_lock_ = nullptr;
    bool motion_boosted_ = false;
    lv_obj_t* clock_label_ = nullptr;
    lv_obj_t* bluetooth_label_ = nullptr;
    lv_obj_t* battery_percent_ = nullptr;
    int last_battery_percent_ = -1;
    lv_obj_t* reply_card_ = nullptr;
    lv_obj_t* reply_view_ = nullptr;
    lv_obj_t* reply_label_ = nullptr;
    lv_timer_t* reply_timer_ = nullptr;
    bool reply_is_assistant_ = false;
    lv_obj_t* assistant_page_ = nullptr;
    lv_obj_t* assistant_content_ = nullptr;
    lv_obj_t* assistant_hint_ = nullptr;
    lv_obj_t* assistant_face_ = nullptr;
    lv_obj_t* assistant_pixels_ = nullptr;
    lv_obj_t* settings_handle_ = nullptr;
    std::array<lv_obj_t*, 2> page_dots_{};
    lv_obj_t* toast_ = nullptr;
    lv_timer_t* toast_timer_ = nullptr;
    lv_indev_t* touch_ = nullptr;
    lv_indev_read_cb_t touch_read_ = nullptr;
    std::function<void(AssistantTouch)> assistant_touch_;
    AssistantPress assistant_press_ = AssistantPress::Idle;
    Expression assistant_expression_ = Expression::Idle;
    bool assistant_speaking_ = false;
    bool assistant_busy_ = false;
    lv_point_t assistant_press_start_ = {};
    MainPage main_page_ = MainPage::DeepSeek;
    Swipe swipe_ = Swipe::Ready;
    Slide slide_ = Slide::None;
    lv_point_t swipe_start_ = {};
    int64_t slide_moved_us_ = 0;
    int slide_origin_ = 0;
    int slide_speed_ = 0;
    int slide_distance_ = 0;
    int slide_target_ = 0;
    float slide_launch_ = 0;
    int carousel_offset_ = 0;
    int page_dot_progress_ = 0;
    MacBridge::DictationState dictation_state_ = MacBridge::DictationState::Idle;
    lv_point_t wake_touch_point_ = {};
    int64_t wake_touch_down_us_ = 0;
    int64_t last_wake_tap_us_ = 0;
    bool wake_touch_moved_ = false;
    bool screen_on_ = true;
    bool dimmed_ = false;
    uint8_t brightness_ = 100;
    int64_t touch_boost_until_us_ = 0;
    lv_timer_t* screen_timeout_ = nullptr;
    std::function<void(bool)> screen_changed_;
    std::function<bool()> keep_awake_;
#endif
};

class CustomBacklight : public Backlight {
public:
    explicit CustomBacklight(CustomLcdDisplay& display) : display_(display) {}

private:
    void SetBrightnessImpl(uint8_t brightness) override { display_.ApplyBrightness(brightness); }

    CustomLcdDisplay& display_;
};

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
class BadgeAudioCodec : public BoxAudioCodec {
public:
    using BoxAudioCodec::BoxAudioCodec;

    void Start() override {
        BoxAudioCodec::Start();
        if (Settings("audio", false).GetInt("output_volume", -1) == 0) {
            output_volume_ = 0;
        }
    }

    void SetClocksSuspended(bool suspended) {
        if (suspended) {
            if (input_enabled()) {
                EnableInput(false);
            }
            if (output_enabled()) {
                EnableOutput(false);
            }
            resume_rx_ = StopClock(rx_handle_);
            resume_tx_ = StopClock(tx_handle_);
        } else {
            if (std::exchange(resume_tx_, false)) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_enable(tx_handle_));
            }
            if (std::exchange(resume_rx_, false)) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_channel_enable(rx_handle_));
            }
        }
    }

private:
    static bool StopClock(i2s_chan_handle_t channel) {
        i2s_chan_info_t info = {};
        return i2s_channel_get_info(channel, &info) == ESP_OK && info.is_enabled &&
               i2s_channel_disable(channel) == ESP_OK;
    }

    bool resume_tx_ = false;
    bool resume_rx_ = false;
};
#endif

class WaveshareEsp32s3TouchAMOLED1inch75 : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    CustomLcdDisplay* display_;
    CustomBacklight* backlight_;
    esp_io_expander_handle_t io_expander = NULL;
    PowerSaveTimer* power_save_timer_;

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
    std::optional<PowerSaveButton> boot_button_;
    BadgeConnectivity connectivity_;
    MacBridge* bridge_ = nullptr;
    uint32_t power_talk_session_ = 0;
    uint32_t touch_talk_session_ = 0;
    uint32_t boot_dictation_session_ = 0;
    std::atomic<bool> suspended_{false};
    std::atomic<bool> usb_powered_{false};
    esp_pm_lock_handle_t awake_lock_ = nullptr;

    void SetAssistantPressed(bool pressed, uint32_t& session) {
        if (pressed) {
            session = bridge_->Begin(MacBridge::Mode::Assistant);
            if (session) {
                display_->ShowAssistantPage();
            }
        } else {
            bridge_->ReleaseAssistant(std::exchange(session, 0));
        }
        display_->NoteActivity();
    }

    void PowerOff() {
        if (bridge_) {
            bridge_->CloseAudioChannel();
        }
        pmic_->PowerOff();
    }

    void PollPowerKey() {
        constexpr int64_t kListenHoldUs = 450000;
        constexpr int64_t kShutdownHoldUs = 5000000;
        int64_t pressed_at = 0;
        bool listening = false;
        bool sleep_locked = true;
        auto& app = Application::GetInstance();
        while (true) {
            const auto keys = pmic_->ReadPowerKeyIrqs();
            const auto now = esp_timer_get_time();
            if ((keys & Pmic::kPressed) && !pressed_at) {
                pressed_at = now;
            }
            if (pressed_at && now - pressed_at >= kShutdownHoldUs) {
                app.Schedule([this] { PowerOff(); });
                pressed_at = 0;
                listening = false;
                continue;
            }
            if (keys & Pmic::kReleased) {
                if (listening) {
                    app.Schedule([this] { SetAssistantPressed(false, power_talk_session_); });
                } else if (pressed_at) {
                    app.Schedule([this] { display_->ToggleScreen(); });
                }
                listening = false;
                pressed_at = 0;
            } else if (pressed_at && !listening && now - pressed_at >= kListenHoldUs) {
                listening = true;
                app.Schedule([this] { SetAssistantPressed(true, power_talk_session_); });
            }
            const bool usb_powered = pmic_->UsbPowered();
            usb_powered_.store(usb_powered, std::memory_order_relaxed);
            if (awake_lock_) {
                const bool stay_awake = !suspended_ || pressed_at || usb_powered;
                if (stay_awake != sleep_locked) {
                    if (stay_awake) {
                        esp_pm_lock_acquire(awake_lock_);
                    } else {
                        esp_pm_lock_release(awake_lock_);
                    }
                    sleep_locked = stay_awake;
                }
            }
            const int poll_ms = pressed_at || display_->ScreenOn() ? 20
                                : suspended_                        ? 400
                                                                    : 100;
            vTaskDelay(pdMS_TO_TICKS(poll_ms));
        }
    }
#else
    Button boot_button_{BOOT_BUTTON_GPIO};
#endif

    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, 60, 300);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(20); });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness(); });
        power_save_timer_->OnShutdownRequest([this](){
            pmic_->PowerOff(); });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeCodecI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeTca9554(void) {
        esp_err_t ret = esp_io_expander_new_i2c_tca9554(i2c_bus_, I2C_ADDRESS, &io_expander);
        if (ret != ESP_OK)
            ESP_LOGE(TAG, "TCA9554 create returned error");
        ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_4, IO_EXPANDER_INPUT);
        ESP_ERROR_CHECK(ret);
    }

    void InitializeAxp2101() {
        ESP_LOGI(TAG, "Init AXP2101");
        pmic_ = new Pmic(i2c_bus_, 0x34);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.sclk_io_num = EXAMPLE_PIN_NUM_LCD_PCLK;
        buscfg.data0_io_num = EXAMPLE_PIN_NUM_LCD_DATA0;
        buscfg.data1_io_num = EXAMPLE_PIN_NUM_LCD_DATA1;
        buscfg.data2_io_num = EXAMPLE_PIN_NUM_LCD_DATA2;
        buscfg.data3_io_num = EXAMPLE_PIN_NUM_LCD_DATA3;
        buscfg.max_transfer_sz = DISPLAY_WIDTH*  DISPLAY_HEIGHT*  sizeof(uint16_t);
        buscfg.flags = SPICOMMON_BUSFLAG_QUAD;
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

#if !CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

#if CONFIG_USE_DEVICE_AEC
        boot_button_.OnDoubleClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.SetAecMode(app.GetAecMode() == kAecOff ? kAecOnDeviceSide : kAecOff);
            }
        });
#endif
    }
#endif

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = EXAMPLE_PIN_NUM_LCD_CS;
        io_config.dc_gpio_num = GPIO_NUM_NC;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 32;
        io_config.lcd_param_bits = 8;
        io_config.flags.quad_mode = true;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");
        const co5300_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(co5300_lcd_init_cmd_t),
            .flags = {
                .use_qspi_interface = 1,
            }};

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = EXAMPLE_PIN_NUM_LCD_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void* )&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(panel_io, &panel_config, &panel));
        esp_lcd_panel_set_gap(panel, 0x06, 0);
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, false);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new CustomLcdDisplay(panel_io, panel,
                                        DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
        backlight_ = new CustomBacklight(*display_);
        backlight_->RestoreBrightness();
    }

    void InitializeTouch() {
        esp_lcd_touch_handle_t tp;
        esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH - 1,
            .y_max = DISPLAY_HEIGHT - 1,
            .rst_gpio_num = PIN_NUM_TOUCH_RST,
            .int_gpio_num = PIN_NUM_TOUCH_INT,
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy = 0,
                .mirror_x = 1,
                .mirror_y = 1,
            },
        };
        esp_lcd_panel_io_handle_t tp_io_handle = NULL;
        esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_CST9217_CONFIG();
        tp_io_config.scl_speed_hz = 400*  1000;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io_handle));
        ESP_LOGI(TAG, "Initialize touch controller");
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_cst9217(tp_io_handle, &tp_cfg, &tp));
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        display_->AttachTouch(lvgl_port_add_touch(&touch_cfg));
#else
        lvgl_port_add_touch(&touch_cfg);
#endif
        ESP_LOGI(TAG, "Touch panel initialized successfully");
    }

    // 初始化工具
    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.system.reconfigure_wifi",
            "End this conversation and enter WiFi configuration mode.\n"
            "**CAUTION** You must ask the user to confirm this action.",
            PropertyList(), [this](const PropertyList& properties) {
                EnterWifiConfigMode();
                return true;
            });
    }

public:
    WaveshareEsp32s3TouchAMOLED1inch75() {
#if !CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        InitializePowerSaveTimer();
#endif
        InitializeCodecI2c();
#if CONFIG_BOARD_TYPE_WAVESHARE_ESP32_S3_TOUCH_AMOLED_1_75
        InitializeTca9554();
#endif
        InitializeAxp2101();
        InitializeSpi();
        InitializeDisplay();
        InitializeTouch();
#if !CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        InitializeButtons();
        InitializeTools();
#endif
    }

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
    std::unique_ptr<Protocol> CreateLocalProtocol() override {
#if CONFIG_PM_ENABLE
        const bool can_sleep = gpio_wakeup_enable(PIN_NUM_TOUCH_INT, GPIO_INTR_LOW_LEVEL) == ESP_OK &&
                               esp_sleep_enable_gpio_wakeup() == ESP_OK &&
                               esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "badge_awake",
                                                  &awake_lock_) == ESP_OK;
        if (can_sleep) {
            ESP_ERROR_CHECK(esp_pm_lock_acquire(awake_lock_));
        }
        const esp_pm_config_t power = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = 40,
            .light_sleep_enable = can_sleep,
        };
        const auto pm_result = esp_pm_configure(&power);
        if (pm_result != ESP_OK) {
            ESP_LOGW(TAG, "Could not enable CPU frequency scaling: %s", esp_err_to_name(pm_result));
        }
#endif
        connectivity_.Start();
        auto protocol = std::make_unique<MacBridge>(
            [this](const DeepSeekBalance::Update& update) {
                display_->UpdateDashboard(update);
            },
            [this](const char* notice, int duration_ms) {
                display_->ShowNotification(notice, duration_ms);
            },
            [this](MacBridge::DictationState state) { display_->SetDictationState(state); },
            [this](const AudioStreamPacket::MicrophonePeaks& peaks) {
                display_->PushDictationPeaks(peaks);
            },
            [this](bool suspended) {
                static_cast<BadgeAudioCodec*>(GetAudioCodec())->SetClocksSuspended(suspended);
                suspended_ = suspended;
            },
            connectivity_);
        bridge_ = protocol.get();
        usb_powered_.store(pmic_->UsbPowered(), std::memory_order_relaxed);
        display_->SetupDashboard(
            i2c_bus_, connectivity_, [this] { PowerOff(); },
            [this](bool on) {
                Application::GetInstance().Schedule([this, on] { bridge_->SetScreenOn(on); });
            },
            [this] { return usb_powered_.load(std::memory_order_relaxed); });
        display_->EnableAssistantTouch([this](CustomLcdDisplay::AssistantTouch action) {
            Application::GetInstance().Schedule([this, action] {
                using Touch = CustomLcdDisplay::AssistantTouch;
                if (action == Touch::Interrupt) {
                    bridge_->InterruptAssistantPlayback();
                } else {
                    SetAssistantPressed(action == Touch::StartListening, touch_talk_session_);
                }
            });
        });
        auto& boot = boot_button_.emplace(BOOT_BUTTON_GPIO);
        boot.OnPressDown([this] {
            Application::GetInstance().Schedule([this] {
                boot_dictation_session_ = bridge_->Begin(MacBridge::Mode::Dictation);
                display_->NoteActivity();
            });
        });
        boot.OnPressUp([this] {
            Application::GetInstance().Schedule([this] {
                bridge_->ReleaseDictation(boot_dictation_session_);
            });
        });
        const auto task = xTaskCreate([](void* arg) {
            static_cast<WaveshareEsp32s3TouchAMOLED1inch75*>(arg)->PollPowerKey();
        }, "power_key", 3072, this, 5, nullptr);
        ESP_ERROR_CHECK(task == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
        return protocol;
    }

    const char* GetNetworkStateIcon() override {
        return connectivity_.WifiConnected() ? MATERIAL_SYMBOLS_WIFI : MATERIAL_SYMBOLS_WIFI_OFF;
    }
#endif

    virtual AudioCodec* GetAudioCodec() override {
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        static BadgeAudioCodec audio_codec(
#else
        static BoxAudioCodec audio_codec(
#endif
            i2c_bus_,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN,
            AUDIO_CODEC_ES8311_ADDR,
            AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        return backlight_;
    }

    virtual bool GetBatteryLevel(int &level, bool &charging, bool &discharging) override {
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        if (!pmic_->HasBattery()) {
            connectivity_.SetBatteryLevel(-1);
            return false;
        }
#endif
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
#if !CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        static bool last_discharging = false;
        if (discharging != last_discharging)
        {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
#endif

        level = pmic_->GetBatteryLevel();
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        connectivity_.SetBatteryLevel(level);
#endif
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
        (void)level;
#else
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
#endif
    }
};

DECLARE_BOARD(WaveshareEsp32s3TouchAMOLED1inch75);
