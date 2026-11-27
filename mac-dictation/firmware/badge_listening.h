#pragma once

#include "protocol.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <lvgl.h>

class BadgeListening {
public:
    void Setup(lv_obj_t* screen, const lv_font_t* font);
    void SetVisible(bool visible);
    void SetConnecting(bool connecting);
    void PushPeaks(const AudioStreamPacket::MicrophonePeaks& peaks);

private:
    void RefreshWaveform(const AudioStreamPacket::MicrophonePeaks& peaks);

    static constexpr size_t kPoints = 96;
    lv_obj_t* page_ = nullptr;
    lv_obj_t* prompt_ = nullptr;
    lv_obj_t* upper_ = nullptr;
    lv_obj_t* lower_ = nullptr;
    lv_obj_t* level_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    std::array<lv_point_precise_t, kPoints> upper_points_{};
    std::array<lv_point_precise_t, kPoints> lower_points_{};
    QueueHandle_t peaks_ = nullptr;
    StaticQueue_t queue_{};
    uint8_t queue_storage_[sizeof(AudioStreamPacket::MicrophonePeaks)]{};
};
