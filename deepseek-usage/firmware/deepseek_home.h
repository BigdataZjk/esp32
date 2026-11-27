#pragma once

#include "config.h"
#include "badge_theme.h"
#include "deepseek_usage.h"

#include <lvgl.h>
#include <array>

class DeepSeekHome {
public:
    static constexpr uint32_t kBackgroundColor = BadgeTheme::kBackground;
    static constexpr int kForegroundBlockWidth = 16;

    void Setup(lv_obj_t* screen, const lv_font_t* text_font);
    void SetMoving(bool moving);
    lv_obj_t* Page() const { return page_; }
    lv_obj_t* BackgroundParent() const { return home_; }
    const lv_draw_buf_t* ForegroundFrame() const;
    uint32_t ForegroundBlocks(int y) const { return foreground_blocks_[y]; }
    void UpdateUsage(const std::optional<DeepSeekUsage>& usage);
    void UpdateBalance(const char* amount, const char* caption);

private:
    void UpdateSpend(const DeepSeekUsage::Spend& spend);
    void ClearUsage();
    void ClearSpend();
    void UpdateChart(const DeepSeekUsage& usage);
    void PlaceSpendLabel();
    void InvalidateFrame();
    void RefreshFrame();

    lv_obj_t* page_ = nullptr;
    lv_obj_t* home_ = nullptr;
    lv_obj_t* details_ = nullptr;
    lv_obj_t* frame_image_ = nullptr;
    lv_draw_buf_t frame_buffer_{};
    std::array<uint32_t, DISPLAY_HEIGHT> foreground_blocks_{};
    bool frame_dirty_ = true;
    bool moving_ = false;
    lv_obj_t* ring_ = nullptr;
    lv_obj_t* marker_ = nullptr;
    lv_obj_t* leader_ = nullptr;
    lv_obj_t* amount_ = nullptr;
    lv_obj_t* balance_ = nullptr;
    lv_obj_t* balance_caption_ = nullptr;
    lv_obj_t* usage_title_ = nullptr;
    lv_obj_t* today_ = nullptr;
    lv_obj_t* week_ = nullptr;
    lv_obj_t* chart_ = nullptr;
    std::array<lv_obj_t*, 3> y_ticks_{};
    std::array<lv_obj_t*, 3> dates_{};
    std::array<lv_obj_t*, 7> dots_{};
    std::array<lv_point_precise_t, 7> plot_{};
    std::array<lv_point_precise_t, 2> leader_points_{};
    lv_font_t balance_font_{};
    lv_font_t compact_balance_font_{};
    lv_font_t compact_spend_font_{};
};
