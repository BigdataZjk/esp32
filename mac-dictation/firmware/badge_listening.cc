#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "badge_listening.h"

#include "badge_theme.h"
#include "config.h"

#include <material_symbols.h>

#include <algorithm>
#include <cmath>

LV_FONT_DECLARE(font_material_symbols_20_4);

namespace {
constexpr int kPlotWidth = 314;
constexpr int kPlotHeight = 126;
constexpr int kMidline = kPlotHeight / 2;

lv_obj_t* Box(lv_obj_t* parent, int width, int height, uint32_t color) {
    auto* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_size(box, width, height);
    lv_obj_set_style_bg_color(box, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    return box;
}

lv_obj_t* Label(lv_obj_t* parent, const lv_font_t* font, const char* text, int x, int y, uint32_t color) {
    auto* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    lv_obj_align(label, LV_ALIGN_TOP_MID, x, y);
    return label;
}
}  // namespace

void BadgeListening::Setup(lv_obj_t* screen, const lv_font_t* font) {
    page_ = Box(screen, DISPLAY_WIDTH, DISPLAY_HEIGHT, BadgeTheme::kBackground);
    lv_obj_set_style_bg_grad_color(page_, lv_color_hex(BadgeTheme::kSky), 0);
    lv_obj_set_style_bg_grad_dir(page_, LV_GRAD_DIR_VER, 0);
    lv_obj_add_flag(page_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN));

    Label(page_, font, "Mac 听写", 0, 73, BadgeTheme::kMuted);
    prompt_ = Label(page_, font, "正在连接 Mac", 0, 113, BadgeTheme::kInk);
    auto* chart = Box(page_, 334, 152, BadgeTheme::kSurface);
    lv_obj_align(chart, LV_ALIGN_TOP_MID, 0, 172);
    lv_obj_set_style_radius(chart, 18, 0);
    lv_obj_set_style_border_width(chart, 1, 0);
    lv_obj_set_style_border_color(chart, lv_color_hex(BadgeTheme::kDivider), 0);

    auto* plot = Box(chart, kPlotWidth, kPlotHeight, BadgeTheme::kSurface);
    lv_obj_center(plot);
    for (int i = 1; i < 8; ++i) {
        lv_obj_set_pos(Box(plot, 1, kPlotHeight, BadgeTheme::kBackground), i * kPlotWidth / 8, 0);
    }
    for (int i = 1; i < 4; ++i) {
        lv_obj_set_pos(Box(plot, kPlotWidth, 1,
                          i == 2 ? BadgeTheme::kDivider : BadgeTheme::kBackground), 0,
                       i * kPlotHeight / 4);
    }

    const auto trace = [plot](auto& points, uint32_t color) {
        for (size_t i = 0; i < points.size(); ++i) {
            points[i] = {static_cast<int32_t>(i * (kPlotWidth - 3) / (points.size() - 1)), kMidline};
        }
        auto* line = lv_line_create(plot);
        lv_obj_set_pos(line, 1, 0);
        lv_obj_set_size(line, kPlotWidth - 1, kPlotHeight);
        lv_obj_set_style_line_width(line, 2, 0);
        lv_obj_set_style_line_rounded(line, true, 0);
        lv_obj_set_style_line_color(line, lv_color_hex(color), 0);
        lv_line_set_points_mutable(line, points.data(), points.size());
        return line;
    };
    upper_ = trace(upper_points_, BadgeTheme::kBlue);
    lower_ = trace(lower_points_, BadgeTheme::kMint);
    Label(page_, &lv_font_montserrat_14, "-0.48 s", -127, 331, BadgeTheme::kMuted);
    Label(page_, &lv_font_montserrat_14, "0 s", 133, 331, BadgeTheme::kMuted);
    Label(page_, &font_material_symbols_20_4, MATERIAL_SYMBOLS_MIC, -49, 378, BadgeTheme::kBlue);
    level_ = Label(page_, &lv_font_montserrat_16, "-- dBFS", 13, 380, BadgeTheme::kMuted);

    using Peaks = AudioStreamPacket::MicrophonePeaks;
    peaks_ = xQueueCreateStatic(1, sizeof(Peaks), queue_storage_, &queue_);
    timer_ = lv_timer_create([](lv_timer_t* timer) {
        auto* self = static_cast<BadgeListening*>(lv_timer_get_user_data(timer));
        Peaks peaks;
        if (xQueueReceive(self->peaks_, &peaks, 0) == pdTRUE) {
            self->RefreshWaveform(peaks);
        }
    }, 33, this);
    lv_timer_pause(timer_);
}

void BadgeListening::SetVisible(bool visible) {
    lv_obj_set_flag(page_, LV_OBJ_FLAG_HIDDEN, !visible);
    if (visible) {
        xQueueReset(peaks_);
        lv_label_set_text(level_, "-- dBFS");
        for (size_t i = 0; i < kPoints; ++i) {
            upper_points_[i].y = kMidline;
            lower_points_[i].y = kMidline;
        }
        lv_obj_move_foreground(page_);
        lv_timer_reset(timer_);
        lv_timer_resume(timer_);
    } else {
        lv_timer_pause(timer_);
    }
}

void BadgeListening::SetConnecting(bool connecting) {
    lv_label_set_text_static(prompt_, connecting ? "正在连接 Mac" : "请说，我在听。");
}

void BadgeListening::PushPeaks(const AudioStreamPacket::MicrophonePeaks& peaks) {
    xQueueOverwrite(peaks_, &peaks);
}

void BadgeListening::RefreshWaveform(const AudioStreamPacket::MicrophonePeaks& peaks) {
    const size_t history = kPoints - peaks.size();
    for (size_t i = 0; i < history; ++i) {
        upper_points_[i].y = upper_points_[i + peaks.size()].y;
        lower_points_[i].y = lower_points_[i + peaks.size()].y;
    }
    for (size_t i = 0; i < peaks.size(); ++i) {
        const float level = std::min(peaks[i] / 16000.0f, 1.0f);
        const int amplitude = static_cast<int>(std::sqrt(level) * (kMidline - 3));
        upper_points_[history + i].y = kMidline - amplitude;
        lower_points_[history + i].y = kMidline + amplitude;
    }
    const auto peak = *std::max_element(peaks.begin(), peaks.end());
    const int db = static_cast<int>(std::lround(20.0f * std::log10(std::max(peak, uint16_t{1}) / 32768.0f)));
    lv_label_set_text_fmt(level_, "%d dBFS", db);
    lv_obj_invalidate(upper_);
    lv_obj_invalidate(lower_);
}
#endif
