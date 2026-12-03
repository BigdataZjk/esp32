#pragma once

#include <functional>

#include <lvgl.h>

#include "badge_connectivity.h"

class BadgeMotion;

class BadgeSettings {
public:
    void Setup(lv_obj_t* screen, const lv_font_t* font, BadgeConnectivity& connectivity,
               BadgeMotion& backdrop, std::function<void()> power_off, std::function<void()> close);
    void Show();
    void Hide();
    void MoveToY(int32_t y);
    bool CacheOverview(lv_draw_buf_t& frame);
    void SetMoving(bool moving);
    bool IsVisible() const { return overlay_ && !lv_obj_has_flag(overlay_, LV_OBJ_FLAG_HIDDEN); }
    bool IsOverview() const { return page_ == Page::Overview; }

private:
    enum class Page { Overview, AudioDisplay, WiFi, Bluetooth, Device, JoinWiFi, EnterpriseWiFi };

    void Open(Page page, bool scan = true);
    void BuildPage(Page page);
    void Activate();
    void Refresh();
    void BuildOverview();
    void BuildAudioDisplay();
    void BuildWiFi();
    void BuildBluetooth();
    void BuildDevice();
    void BuildJoinWiFi(bool enterprise = false);
    void BuildEnterpriseWiFi();
    void RefreshWiFiList(const BadgeConnectivity::Status& status);
    void SelectNetwork(const BadgeConnectivity::Network& network, bool force_prompt = false);
    void JoinWiFi();
    void AddSlider(const char* title, int y, int minimum, int value, bool brightness);

    BadgeConnectivity* connectivity_ = nullptr;
    BadgeMotion* backdrop_ = nullptr;
    std::function<void()> power_off_;
    std::function<void()> close_;
    const lv_font_t* font_ = nullptr;
    lv_obj_t* overlay_ = nullptr;
    lv_obj_t* title_ = nullptr;
    lv_obj_t* back_icon_ = nullptr;
    lv_obj_t* content_ = nullptr;
    lv_timer_t* refresh_timer_ = nullptr;
    lv_obj_t* battery_ = nullptr;
    lv_obj_t* wifi_summary_ = nullptr;
    lv_obj_t* ble_summary_ = nullptr;
    lv_obj_t* wifi_ = nullptr;
    lv_obj_t* wifi_status_ = nullptr;
    lv_obj_t* wifi_detail_ = nullptr;
    lv_obj_t* wifi_list_ = nullptr;
    lv_obj_t* wifi_scan_ = nullptr;
    lv_obj_t* wifi_add_ = nullptr;
    lv_obj_t* ble_ = nullptr;
    lv_obj_t* ble_status_ = nullptr;
    lv_obj_t* phone_pair_ = nullptr;
    lv_obj_t* phone_code_ = nullptr;
    lv_obj_t* ssid_field_ = nullptr;
    lv_obj_t* username_field_ = nullptr;
    lv_obj_t* password_field_ = nullptr;
    lv_obj_t* keyboard_ = nullptr;
    lv_obj_t* join_status_ = nullptr;
    std::vector<BadgeConnectivity::Network> visible_networks_;
    std::string selected_ssid_;
    std::string connected_ssid_;
    uint32_t scan_revision_ = 0;
    Page page_ = Page::Overview;
    bool overview_dirty_ = true;
};
