#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "badge_settings.h"

#include "badge_motion.h"
#include "badge_phone.h"
#include "badge_theme.h"
#include "application.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "config.h"
#include "display.h"

#include <algorithm>
#include <esp_app_desc.h>
#include <esp_system.h>
#include <material_symbols.h>

LV_FONT_DECLARE(font_material_symbols_30_4);
LV_FONT_DECLARE(font_material_symbols_20_4);

namespace {
constexpr uint32_t kText = BadgeTheme::kInk;
constexpr uint32_t kMuted = BadgeTheme::kMuted;
constexpr uint32_t kAccent = BadgeTheme::kBlue;
constexpr uint32_t kBackground = BadgeTheme::kBackground;
constexpr uint32_t kCard = BadgeTheme::kSurface;
constexpr uint32_t kFocusedCard = BadgeTheme::kSelected;
constexpr int kContentWidth = 336;

constexpr const char* kWifiSymbols[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", LV_SYMBOL_BACKSPACE, "\n",
    "abc", "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "\n",
    "~", "`", "|", "\\", "/", "?", "+", "=", "<", ">", "\n",
    "{", "}", "[", "]", ";", "\"", "'", LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, "",
};
constexpr auto kSymbolKey = static_cast<lv_buttonmatrix_ctrl_t>(1);
constexpr auto kWideKey = static_cast<lv_buttonmatrix_ctrl_t>(2);
constexpr auto kSpaceKey = static_cast<lv_buttonmatrix_ctrl_t>(3);
constexpr auto kActionKey = static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_NO_REPEAT | 2);
constexpr lv_buttonmatrix_ctrl_t kWifiSymbolButtons[] = {
    kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey,
    kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kWideKey,
    kActionKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey,
    kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey,
    kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey,
    kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey,
    kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey, kSymbolKey,
    kSymbolKey, kWideKey, kSpaceKey, kWideKey, kActionKey,
};

lv_obj_t* Label(lv_obj_t* parent, const lv_font_t* font, const char* text, lv_align_t align,
                int x, int y, uint32_t color = kText) {
    auto* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    lv_obj_align(label, align, x, y);
    return label;
}

void ClipLabel(lv_obj_t* label, int width, lv_text_align_t alignment = LV_TEXT_ALIGN_LEFT) {
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_align(label, alignment, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
}

lv_obj_t* Box(lv_obj_t* parent, int x, int y, int width, int height, uint32_t color) {
    auto* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, width, height);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_style_bg_color(box, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 18, 0);
    if (color == kCard) {
        lv_obj_set_style_border_color(box, lv_color_hex(0xd8e4f8), 0);
        lv_obj_set_style_border_width(box, 1, 0);
    }
    return box;
}

lv_obj_t* Action(lv_obj_t* parent, const lv_font_t* font, const char* text, int x, int y,
                 int width, int height, lv_event_cb_t callback, void* context,
                 lv_event_code_t event = LV_EVENT_CLICKED) {
    auto* button = Box(parent, x, y, width, height, kCard);
    lv_obj_set_style_bg_color(button, lv_color_hex(kFocusedCard), LV_STATE_PRESSED);
    Label(button, font, text, LV_ALIGN_CENTER, 0, 0, kAccent);
    lv_obj_add_event_cb(button, callback, event, context);
    return button;
}

lv_obj_t* Toggle(lv_obj_t* parent, const lv_font_t* font, const char* text,
                 lv_event_cb_t callback, void* context, int y = 10) {
    auto* row = Box(parent, 0, y, kContentWidth, 52, kCard);
    Label(row, font, text, LV_ALIGN_LEFT_MID, 15, 0);
    auto* toggle = lv_switch_create(row);
    lv_obj_set_size(toggle, 54, 27);
    lv_obj_align(toggle, LV_ALIGN_RIGHT_MID, -13, 0);
    const auto checked = static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | LV_STATE_CHECKED;
    lv_obj_set_style_bg_color(toggle, lv_color_hex(BadgeTheme::kDivider), LV_PART_MAIN);
    lv_obj_set_style_bg_color(toggle, lv_color_hex(kAccent), checked);
    lv_obj_set_style_bg_color(toggle, lv_color_hex(kCard), LV_PART_KNOB);
    lv_obj_add_event_cb(toggle, callback, LV_EVENT_VALUE_CHANGED, context);
    return toggle;
}

bool SetText(lv_obj_t* label, const std::string& text) {
    if (text == lv_label_get_text(label)) {
        return false;
    }
    lv_label_set_text(label, text.c_str());
    return true;
}

void SetToggle(lv_obj_t* toggle, bool enabled) {
    if (enabled != lv_obj_has_state(toggle, LV_STATE_CHECKED)) {
        lv_obj_set_state(toggle, LV_STATE_CHECKED, enabled);
    }
}

const char* BluetoothStatus(const BadgeConnectivity::Status& status) {
    if (!status.ble_enabled) {
        return "已关闭";
    }
    if (!status.ble_available) {
        return "初始化中";
    }
    return status.ble_connected ? "已连接" : "可被发现";
}

std::string BatteryStatus() {
    int level = 0;
    bool charging = false;
    bool discharging = false;
    return Board::GetInstance().GetBatteryLevel(level, charging, discharging)
        ? std::to_string(level) + "%" + (charging ? " · 充电中" : "")
        : "USB 供电";
}
}  // namespace

void BadgeSettings::Setup(lv_obj_t* screen, const lv_font_t* font, BadgeConnectivity& connectivity,
                          BadgeMotion& backdrop, std::function<void()> power_off,
                          std::function<void()> close) {
    connectivity_ = &connectivity;
    backdrop_ = &backdrop;
    font_ = font;
    power_off_ = std::move(power_off);
    close_ = std::move(close);
    overlay_ = Box(screen, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, kBackground);
    lv_obj_set_style_radius(overlay_, 0, 0);
    lv_obj_set_style_bg_grad_color(overlay_, lv_color_hex(BadgeTheme::kSky), 0);
    lv_obj_set_style_bg_grad_dir(overlay_, LV_GRAD_DIR_VER, 0);
    lv_obj_remove_flag(overlay_, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(overlay_, LV_OBJ_FLAG_HIDDEN);
    content_ = Box(overlay_, (DISPLAY_WIDTH - kContentWidth) / 2, 113, kContentWidth, 286, kBackground);
    lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);
    title_ = Label(overlay_, font_, "设置", LV_ALIGN_TOP_MID, 0, 66);
    auto* back = Action(overlay_, &font_material_symbols_20_4, MATERIAL_SYMBOLS_CLOSE,
           102, 53, 46, 46, [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        if (self->page_ == Page::Overview) {
            self->close_();
        } else if (self->page_ == Page::JoinWiFi || self->page_ == Page::EnterpriseWiFi) {
            self->Open(Page::WiFi, false);
        } else {
            self->Open(Page::Overview);
        }
    }, this);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    back_icon_ = lv_obj_get_child(back, 0);
    BuildOverview();
    refresh_timer_ = lv_timer_create([](lv_timer_t* timer) {
        static_cast<BadgeSettings*>(lv_timer_get_user_data(timer))->Refresh();
    }, 350, this);
    lv_timer_pause(refresh_timer_);
}

void BadgeSettings::Show() {
    if (!IsOverview()) {
        BuildPage(Page::Overview);
    }
    Activate();
}

void BadgeSettings::Activate() {
    Refresh();
    lv_obj_move_foreground(overlay_);
    lv_obj_remove_flag(overlay_, LV_OBJ_FLAG_HIDDEN);
    lv_timer_reset(refresh_timer_);
    lv_timer_resume(refresh_timer_);
}

void BadgeSettings::Hide() {
    lv_obj_add_flag(overlay_, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(refresh_timer_);
}

void BadgeSettings::MoveToY(int32_t y) { lv_obj_set_y(overlay_, y); }

bool BadgeSettings::CacheOverview(lv_draw_buf_t& frame) {
    if (!IsOverview()) {
        if (IsVisible()) {
            return false;
        }
        BuildPage(Page::Overview);
    }
    if (!IsVisible()) {
        Refresh();
    }
    if (overview_dirty_) {
        overview_dirty_ =
            lv_snapshot_take_to_draw_buf(overlay_, LV_COLOR_FORMAT_RGB565, &frame) != LV_RESULT_OK;
    }
    return !overview_dirty_;
}

void BadgeSettings::SetMoving(bool moving) {
    if (moving) {
        lv_timer_pause(refresh_timer_);
    } else if (IsVisible()) {
        lv_timer_reset(refresh_timer_);
        lv_timer_resume(refresh_timer_);
    }
}

void BadgeSettings::Open(Page page, bool scan) {
    BuildPage(page);
    if (page == Page::WiFi && scan) {
        connectivity_->ScanWifi();
    }
    Activate();
}

void BadgeSettings::BuildPage(Page page) {
    lv_obj_clean(content_);
    page_ = page;
    lv_label_set_text(back_icon_, page == Page::Overview ? MATERIAL_SYMBOLS_CLOSE
                                                         : MATERIAL_SYMBOLS_KEYBOARD_ARROW_LEFT);
    switch (page) {
        case Page::Overview:
            lv_label_set_text(title_, "设置");
            BuildOverview();
            break;
        case Page::AudioDisplay:
            lv_label_set_text(title_, "显示与声音");
            BuildAudioDisplay();
            break;
        case Page::WiFi:
            lv_label_set_text(title_, "Wi-Fi");
            BuildWiFi();
            break;
        case Page::Bluetooth:
            lv_label_set_text(title_, "蓝牙");
            BuildBluetooth();
            break;
        case Page::Device:
            lv_label_set_text(title_, "设备");
            BuildDevice();
            break;
        case Page::JoinWiFi:
            lv_label_set_text(title_, "加入 Wi-Fi");
            BuildJoinWiFi();
            break;
        case Page::EnterpriseWiFi:
            lv_label_set_text(title_, "企业 Wi-Fi");
            BuildEnterpriseWiFi();
            break;
    }
}

void BadgeSettings::BuildOverview() {
    overview_dirty_ = true;
    auto row = [this](int y, const char* icon, const char* title, uint32_t color, uint32_t surface) {
        auto* item = Box(content_, 0, y, kContentWidth, 54, kCard);
        lv_obj_set_style_bg_color(item, lv_color_hex(kFocusedCard), LV_STATE_PRESSED);
        auto* tile = Box(item, 10, 9, 36, 36, surface);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(tile, 10, 0);
        Label(tile, &font_material_symbols_20_4, icon, LV_ALIGN_CENTER, 0, 0, color);
        Label(item, font_, title, LV_ALIGN_LEFT_MID, 57, 0);
        Label(item, &font_material_symbols_20_4, MATERIAL_SYMBOLS_KEYBOARD_ARROW_RIGHT,
              LV_ALIGN_RIGHT_MID, -12, 0, kMuted);
        lv_obj_add_event_cb(item, [](lv_event_t* event) {
            constexpr Page pages[] = {Page::AudioDisplay, Page::WiFi, Page::Bluetooth, Page::Device};
            auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
            self->Open(pages[lv_obj_get_index(lv_event_get_current_target_obj(event))]);
        }, LV_EVENT_CLICKED, this);
        auto* value = Label(item, font_, "", LV_ALIGN_RIGHT_MID, -41, 0, kMuted);
        ClipLabel(value, 119, LV_TEXT_ALIGN_RIGHT);
        return value;
    };

    row(8, MATERIAL_SYMBOLS_BRIGHTNESS_6, "显示与声音", BadgeTheme::kViolet, BadgeTheme::kLilac);
    wifi_summary_ = row(70, MATERIAL_SYMBOLS_WIFI, "Wi-Fi", BadgeTheme::kMint, 0xd7f6ed);
    ble_summary_ = row(132, MATERIAL_SYMBOLS_BLUETOOTH, "蓝牙", BadgeTheme::kBlue, 0xdceaff);
    battery_ = row(194, MATERIAL_SYMBOLS_INFO, "设备", BadgeTheme::kCoral, 0xffe4ee);
}

void BadgeSettings::BuildAudioDisplay() {
    auto& board = Board::GetInstance();
    AddSlider("亮度", 15, 5, board.GetBacklight()->brightness(), true);
    AddSlider("音量", 94, 0, board.GetAudioCodec()->output_volume(), false);

    auto* row = Box(content_, 0, 174, kContentWidth, 49, kCard);
    Label(row, font_, "自动息屏", LV_ALIGN_LEFT_MID, 15, 0);
    Label(row, font_, "30秒暗/1分息", LV_ALIGN_RIGHT_MID, -15, 0, kAccent);

    if (backdrop_->Available()) {
        auto* toggle = Toggle(content_, font_, "光谱气泡", [](lv_event_t* event) {
            auto* backdrop = static_cast<BadgeMotion*>(lv_event_get_user_data(event));
            backdrop->SetEnabled(lv_obj_has_state(lv_event_get_target_obj(event), LV_STATE_CHECKED));
        }, backdrop_, 231);
        lv_obj_set_style_radius(lv_obj_get_parent(toggle), 22, 0);
        SetToggle(toggle, backdrop_->Enabled());
    }
}

void BadgeSettings::AddSlider(const char* title, int y, int minimum, int value, bool brightness) {
    auto* row = Box(content_, 0, y, kContentWidth, 69, kCard);
    Label(row, font_, title, LV_ALIGN_TOP_LEFT, 15, 7);
    auto* amount = Label(row, font_, "", LV_ALIGN_TOP_RIGHT, -15, 7, kAccent);
    auto* slider = lv_slider_create(row);
    lv_obj_set_size(slider, 275, 10);
    lv_obj_align(slider, LV_ALIGN_TOP_MID, 0, 46);
    lv_obj_set_style_bg_color(slider, lv_color_hex(BadgeTheme::kDivider), LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, lv_color_hex(kAccent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_hex(kAccent), LV_PART_KNOB);
    lv_slider_set_range(slider, minimum, 100);
    lv_slider_set_value(slider, std::clamp(value, minimum, 100), LV_ANIM_OFF);
    lv_label_set_text_fmt(amount, "%ld%%", static_cast<long>(lv_slider_get_value(slider)));
    lv_obj_add_event_cb(slider, [](lv_event_t* event) {
        auto* slider = lv_event_get_target_obj(event);
        auto* label = static_cast<lv_obj_t*>(lv_event_get_user_data(event));
        lv_label_set_text_fmt(label, "%ld%%", static_cast<long>(lv_slider_get_value(slider)));
    }, LV_EVENT_VALUE_CHANGED, amount);

    const auto apply = brightness ? +[](lv_event_t* event) {
        const int value = lv_slider_get_value(lv_event_get_target_obj(event));
        Application::GetInstance().Schedule([value] {
            Board::GetInstance().GetBacklight()->SetBrightness(value, true);
        });
    } : +[](lv_event_t* event) {
        const int value = lv_slider_get_value(lv_event_get_target_obj(event));
        Application::GetInstance().Schedule([value] {
            Board::GetInstance().GetAudioCodec()->SetOutputVolume(value);
        });
    };
    lv_obj_add_event_cb(slider, apply, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(slider, apply, LV_EVENT_PRESS_LOST, nullptr);
}

void BadgeSettings::BuildWiFi() {
    wifi_ = Toggle(content_, font_, "Wi-Fi", [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        const bool enabled = lv_obj_has_state(lv_event_get_target_obj(event), LV_STATE_CHECKED);
        self->connectivity_->SetWifiEnabled(enabled);
        if (enabled) {
            self->connectivity_->ScanWifi();
        }
    }, this);
    wifi_status_ = Label(content_, font_, "", LV_ALIGN_TOP_LEFT, 8, 70);
    ClipLabel(wifi_status_, kContentWidth - 16);
    wifi_detail_ = Label(content_, font_, "", LV_ALIGN_TOP_LEFT, 8, 97, kMuted);
    ClipLabel(wifi_detail_, kContentWidth - 16);

    wifi_list_ = Box(content_, 0, 127, kContentWidth, 107, kBackground);
    lv_obj_add_flag(wifi_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(wifi_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(wifi_list_, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_flex_flow(wifi_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(wifi_list_, 5, 0);
    scan_revision_ = UINT32_MAX;
    connected_ssid_.clear();
    wifi_scan_ = Action(content_, font_, "重新扫描", 48, 239, 115, 44, [](lv_event_t* event) {
        static_cast<BadgeSettings*>(lv_event_get_user_data(event))->connectivity_->ScanWifi();
    }, this);
    wifi_add_ = Action(content_, font_, "手动添加", 173, 239, 115, 44, [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        self->selected_ssid_.clear();
        self->Open(Page::JoinWiFi);
    }, this);
}

void BadgeSettings::RefreshWiFiList(const BadgeConnectivity::Status& status) {
    const std::string connected = status.wifi_connected ? status.network : "";
    if (scan_revision_ == status.scan_revision && connected_ssid_ == connected) {
        return;
    }
    scan_revision_ = status.scan_revision;
    connected_ssid_ = connected;
    visible_networks_ = connectivity_->GetWifiNetworks();
    lv_obj_clean(wifi_list_);
    if (visible_networks_.empty()) {
        Label(wifi_list_, font_, status.scan_revision ? "未发现附近网络" : "附近网络", LV_ALIGN_CENTER, 0, 15, kMuted);
    }
    for (const auto& network : visible_networks_) {
        auto* row = Box(wifi_list_, 0, 0, kContentWidth - 7, 43, kCard);
        lv_obj_set_style_bg_color(row, lv_color_hex(kFocusedCard), LV_STATE_PRESSED);
        const auto* signal = network.rssi >= -58 ? MATERIAL_SYMBOLS_WIFI :
                             network.rssi >= -72 ? MATERIAL_SYMBOLS_WIFI_2_BAR : MATERIAL_SYMBOLS_WIFI_1_BAR;
        Label(row, &font_material_symbols_30_4, signal, LV_ALIGN_LEFT_MID, 8, 0, kAccent);
        auto* name = Label(row, font_, network.ssid.c_str(), LV_ALIGN_LEFT_MID, 45, 0);
        const bool show_saved = network.saved && network.ssid != connected;
        const char* tag = network.enterprise && show_saved ? "企业·已存"
                          : network.enterprise             ? "企业"
                          : show_saved                     ? "已存"
                                                           : nullptr;
        ClipLabel(name, kContentWidth - (tag ? (network.enterprise && show_saved ? 202 : 162) : 110));
        if (tag) {
            auto* badge = Label(row, font_, tag, LV_ALIGN_RIGHT_MID, -48, 0,
                                show_saved ? kAccent : kMuted);
            if (show_saved) {
                lv_obj_set_style_bg_color(badge, lv_color_hex(0xe7f0ff), 0);
                lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
                lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_pad_ver(badge, 2, 0);
                lv_obj_set_style_pad_hor(badge, 7, 0);
            }
        }
        const auto* icon = network.ssid == connected ? MATERIAL_SYMBOLS_CHECK :
                           network.secured ? MATERIAL_SYMBOLS_LOCK : MATERIAL_SYMBOLS_LOCK_OPEN;
        Label(row, &font_material_symbols_30_4, icon, LV_ALIGN_RIGHT_MID, -9, 0, kMuted);
        lv_obj_add_event_cb(row, [](lv_event_t* event) {
            auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
            const auto index = lv_obj_get_index(lv_event_get_current_target_obj(event));
            self->SelectNetwork(self->visible_networks_.at(index), false);
        }, LV_EVENT_CLICKED, this);
        lv_obj_add_event_cb(row, [](lv_event_t* event) {
            auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
            const auto index = lv_obj_get_index(lv_event_get_current_target_obj(event));
            if (auto* indev = lv_indev_active()) {
                lv_indev_wait_release(indev);
            }
            self->SelectNetwork(self->visible_networks_.at(index), true);
        }, LV_EVENT_LONG_PRESSED, this);
    }
}

void BadgeSettings::SelectNetwork(const BadgeConnectivity::Network& network, bool force_prompt) {
    if (!network.supported) {
        Application::GetInstance().Schedule([] {
            Board::GetInstance().GetDisplay()->ShowNotification("此网络认证方式暂不可用", 3000);
        });
        return;
    }
    if (!force_prompt && network.ssid == connected_ssid_) {
        return;
    }
    const auto status = connectivity_->GetStatus();
    const bool previous_failed = !status.wifi_setup.connecting && !status.wifi_setup.connected &&
                                 status.wifi_setup.network == network.ssid &&
                                 !status.wifi_setup.error.empty();
    if (!force_prompt && !previous_failed && network.saved &&
        connectivity_->ConnectSavedWifi(network.ssid.c_str(), network.enterprise, network.channel,
                                        &network.bssid)) {
        Refresh();
        return;
    }
    if (network.enterprise) {
        selected_ssid_ = network.ssid;
        Open(Page::EnterpriseWiFi);
    } else if (network.secured) {
        selected_ssid_ = network.ssid;
        Open(Page::JoinWiFi);
    } else if (connectivity_->ConfigureWifi(network.ssid.c_str(), "")) {
        Refresh();
    }
}

void BadgeSettings::BuildEnterpriseWiFi() {
    if (connectivity_->HasEnterpriseProfile(selected_ssid_)) {
        BuildJoinWiFi(true);
        return;
    }
    auto* card = Box(content_, 0, 20, kContentWidth, 72, kCard);
    Label(card, font_, "网络名称", LV_ALIGN_TOP_LEFT, 16, 9, kMuted);
    auto* name = Label(card, font_, selected_ssid_.c_str(), LV_ALIGN_BOTTOM_LEFT, 16, -10);
    ClipLabel(name, kContentWidth - 32);
    Label(content_, font_, "需要企业认证配置", LV_ALIGN_TOP_MID, 0, 120);
    Label(content_, font_, "通过小智 Mac 助手配网一次", LV_ALIGN_TOP_MID, 0, 153, kAccent);
    Label(content_, font_, "之后可直接在板子上登录", LV_ALIGN_TOP_MID, 0, 185, kMuted);
}

void BadgeSettings::BuildJoinWiFi(bool enterprise) {
    ssid_field_ = nullptr;
    username_field_ = nullptr;
    auto field = [this](const char* hint, int y, uint32_t max_length, bool concealed) {
        auto* input = lv_textarea_create(content_);
        lv_obj_set_pos(input, 0, y);
        lv_obj_set_size(input, kContentWidth, 42);
        lv_obj_set_style_text_font(input, font_, 0);
        lv_obj_set_style_bg_color(input, lv_color_hex(kCard), 0);
        lv_obj_set_style_text_color(input, lv_color_hex(kText), 0);
        lv_obj_set_style_border_color(input, lv_color_hex(BadgeTheme::kDivider), 0);
        lv_obj_set_style_border_color(input, lv_color_hex(kAccent), LV_STATE_FOCUSED);
        lv_obj_set_style_border_width(input, 1, 0);
        lv_textarea_set_one_line(input, true);
        lv_textarea_set_max_length(input, max_length);
        lv_textarea_set_password_mode(input, concealed);
        lv_textarea_set_placeholder_text(input, hint);
        lv_obj_add_event_cb(input, [](lv_event_t* event) {
            auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
            lv_keyboard_set_textarea(self->keyboard_, lv_event_get_target_obj(event));
        }, LV_EVENT_CLICKED, this);
        return input;
    };
    if (selected_ssid_.empty()) {
        ssid_field_ = field("网络名称 SSID", 3, 32, false);
    } else {
        auto* name = Label(content_, font_, selected_ssid_.c_str(), LV_ALIGN_TOP_LEFT, 5, enterprise ? 2 : 14);
        ClipLabel(name, kContentWidth - 10);
    }
    if (enterprise) {
        username_field_ = field("公司账号", 30, 127, false);
    }
    password_field_ = field(ssid_field_ ? "密码（开放网络可留空）" : "Wi-Fi 密码",
                            enterprise ? 75 : 50, enterprise ? 128 : 64, true);
    join_status_ = Label(content_, font_, "", LV_ALIGN_TOP_MID, 0, enterprise ? 118 : 98,
                         BadgeTheme::kWarning);
    keyboard_ = lv_keyboard_create(content_);
    lv_keyboard_set_map(keyboard_, LV_KEYBOARD_MODE_SPECIAL, kWifiSymbols, kWifiSymbolButtons);
    lv_obj_set_size(keyboard_, kContentWidth, enterprise ? 106 : 112);
    lv_obj_align(keyboard_, LV_ALIGN_TOP_MID, 0, enterprise ? 139 : 126);
    lv_obj_set_style_pad_all(keyboard_, 3, LV_PART_MAIN);
    lv_obj_set_style_pad_gap(keyboard_, 2, LV_PART_MAIN);
    lv_obj_set_style_text_font(keyboard_, &lv_font_montserrat_16, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(keyboard_, lv_color_hex(kCard), LV_PART_ITEMS);
    const auto pressed_key = static_cast<lv_style_selector_t>(LV_PART_ITEMS) | LV_STATE_PRESSED;
    lv_obj_set_style_bg_color(keyboard_, lv_color_hex(kFocusedCard), pressed_key);
    lv_obj_set_style_text_color(keyboard_, lv_color_hex(kText), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(keyboard_, lv_color_hex(kBackground), LV_PART_MAIN);
    lv_keyboard_set_textarea(keyboard_, enterprise ? username_field_ : ssid_field_ ? ssid_field_ : password_field_);
    lv_obj_add_event_cb(keyboard_, [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        if (lv_event_get_code(event) == LV_EVENT_READY) {
            if (lv_keyboard_get_textarea(self->keyboard_) != self->password_field_) {
                lv_keyboard_set_textarea(self->keyboard_, self->password_field_);
            } else {
                self->JoinWiFi();
            }
        } else if (lv_event_get_code(event) == LV_EVENT_CANCEL) {
            self->Open(Page::WiFi, false);
        }
    }, LV_EVENT_ALL, this);
    Action(
        content_, font_, "连接", 110, 248, 116, 34,
        [](lv_event_t* event) {
            static_cast<BadgeSettings*>(lv_event_get_user_data(event))->JoinWiFi();
        },
        this);
}

void BadgeSettings::JoinWiFi() {
    const char* ssid = ssid_field_ ? lv_textarea_get_text(ssid_field_) : selected_ssid_.c_str();
    const char* password = lv_textarea_get_text(password_field_);
    const bool queued = username_field_
        ? connectivity_->JoinEnterpriseWifi(ssid, lv_textarea_get_text(username_field_), password)
        : (ssid_field_ || password[0]) && connectivity_->ConfigureWifi(ssid, password);
    if (!queued) {
        lv_label_set_text(join_status_, username_field_ ? "请检查账号和密码" : "请检查网络名称和密码");
        return;
    }
    Open(Page::WiFi, false);
}

void BadgeSettings::BuildBluetooth() {
    ble_ = Toggle(content_, font_, "蓝牙", [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        self->connectivity_->SetBleEnabled(lv_obj_has_state(lv_event_get_target_obj(event), LV_STATE_CHECKED));
    }, this);
    ble_status_ = Label(content_, font_, "", LV_ALIGN_TOP_LEFT, 8, 75, kAccent);
    Label(content_, font_, connectivity_->DeviceName(), LV_ALIGN_TOP_LEFT, 8, 109, kMuted);
    phone_pair_ = Action(content_, font_, "配对 iPhone", 0, 151, kContentWidth, 49, [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        BadgePhone::AllowPairing();
        self->Refresh();
    }, this);
    phone_code_ = Label(content_, font_, "", LV_ALIGN_TOP_MID, 0, 217, kText);
}

void BadgeSettings::BuildDevice() {
    auto* row = Box(content_, 0, 10, kContentWidth, 52, kCard);
    Label(row, font_, "电量与供电", LV_ALIGN_LEFT_MID, 15, 0);
    battery_ = Label(row, font_, "", LV_ALIGN_RIGHT_MID, -15, 0, kAccent);
    Label(content_, font_, "Waveshare AMOLED 1.75C", LV_ALIGN_TOP_MID, 0, 81);
    const std::string version = std::string("小智 ") + esp_app_get_description()->version;
    Label(content_, font_, version.c_str(), LV_ALIGN_TOP_MID, 0, 112, kMuted);
    Action(content_, font_, "长按重启", 44, 177, 118, 47, [](lv_event_t*) {
        Application::GetInstance().Schedule([] { esp_restart(); });
    }, this, LV_EVENT_LONG_PRESSED);
    Action(content_, font_, "长按关机", 174, 177, 118, 47, [](lv_event_t* event) {
        auto* self = static_cast<BadgeSettings*>(lv_event_get_user_data(event));
        Application::GetInstance().Schedule([self] { self->power_off_(); });
    }, this, LV_EVENT_LONG_PRESSED);
}

void BadgeSettings::Refresh() {
    const auto status = connectivity_->GetStatus();
    switch (page_) {
        case Page::Overview: {
            const auto network = !status.wifi_enabled ? "已关闭"
                                 : status.wifi_connected ? status.network
                                                         : "未连接";
            overview_dirty_ |= SetText(wifi_summary_, network);
            overview_dirty_ |= SetText(ble_summary_, BluetoothStatus(status));
            overview_dirty_ |= SetText(battery_, BatteryStatus());
            break;
        }
        case Page::WiFi: {
            SetToggle(wifi_, status.wifi_enabled);
            const auto& setup = status.wifi_setup;
            if (setup.connecting) {
                SetText(wifi_status_, "连接中 · " + setup.network);
                SetText(wifi_detail_, "");
            } else if (!status.wifi_enabled) {
                SetText(wifi_status_, "无线网络已关闭");
                SetText(wifi_detail_, "");
            } else if (!setup.connected && !setup.network.empty() && !setup.error.empty()) {
                SetText(wifi_status_, "连接失败 · " + setup.network);
                SetText(wifi_detail_, setup.error);
            } else {
                SetText(wifi_status_, !status.wifi_available   ? "Wi-Fi 暂不可用"
                                      : status.wifi_connected  ? "已连接 · " + status.network
                                      : status.wifi_connecting ? "连接中 · " + status.network
                                                               : "未连接");
                const bool show_save_error = status.wifi_connected && setup.connected &&
                                             status.network == setup.network &&
                                             !setup.error.empty();
                SetText(wifi_detail_, status.wifi_scanning         ? "正在扫描附近网络…"
                                      : show_save_error            ? setup.error
                                      : status.wifi_connected      ? status.address
                                      : !status.wifi_error.empty() ? status.wifi_error
                                                                   : "附近的 2.4 GHz 网络");
            }
            lv_obj_set_flag(wifi_list_, LV_OBJ_FLAG_HIDDEN, !status.wifi_enabled);
            lv_obj_set_flag(wifi_scan_, LV_OBJ_FLAG_HIDDEN, !status.wifi_enabled);
            lv_obj_set_flag(wifi_add_, LV_OBJ_FLAG_HIDDEN, !status.wifi_enabled);
            RefreshWiFiList(status);
            break;
        }
        case Page::Bluetooth:
            SetToggle(ble_, status.ble_enabled);
            SetText(ble_status_, BluetoothStatus(status));
            lv_obj_set_flag(phone_pair_, LV_OBJ_FLAG_HIDDEN, !status.ble_enabled || !status.ble_available);
            if (const auto code = BadgePhone::PairingCode(); code && status.ble_enabled) {
                SetText(phone_code_, "配对码 " + std::to_string(*code));
            } else {
                SetText(phone_code_, "");
            }
            break;
        case Page::Device:
            SetText(battery_, BatteryStatus());
            break;
        case Page::AudioDisplay:
        case Page::JoinWiFi:
        case Page::EnterpriseWiFi:
            break;
    }
}
#endif
