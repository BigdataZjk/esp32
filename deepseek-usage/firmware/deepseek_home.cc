#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "deepseek_home.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <numbers>
#include <numeric>
#include <vector>

#include <esp_heap_caps.h>
#include <src/misc/cache/instance/lv_image_cache.h>

namespace {
constexpr int kCenter = 233;
constexpr int kPlotX = 154;
constexpr int kPlotY = 299;
constexpr int kPlotWidth = 166;
constexpr int kPlotHeight = 62;
constexpr int kRingRadius = 219;
constexpr uint32_t kText = BadgeTheme::kInk;
constexpr uint32_t kMuted = BadgeTheme::kMuted;
constexpr uint32_t kBlue = BadgeTheme::kBlue;
constexpr uint32_t kGrid = 0xb2c4e0;
constexpr uint32_t kRingTrack = BadgeTheme::kDivider;
constexpr uint32_t kAmountInk = BadgeTheme::kInk;
constexpr uint32_t kAmountOnColor = 0xffffff;
constexpr uint32_t kUnavailableSpend = BadgeTheme::kSky;
constexpr std::array<uint32_t, 3> kSpendColors{0x1ba97f, 0xe59d24, 0xe24d68};
constexpr const char* kUsagePending = "官方用量未同步";

int TextWidth(const char* text, const lv_font_t* font) {
    lv_point_t size{};
    lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x;
}

lv_obj_t* Label(lv_obj_t* parent, const lv_font_t* font, const char* text, int x, int y,
                uint32_t color = kText) {
    auto* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    lv_obj_align(label, LV_ALIGN_TOP_MID, x - kCenter, y);
    return label;
}

lv_obj_t* Rectangle(lv_obj_t* parent, int width, int height, uint32_t color, int radius = 0) {
    auto* object = lv_obj_create(parent);
    lv_obj_remove_style_all(object);
    lv_obj_remove_flag(object, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(object, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(object, width, height);
    lv_obj_set_style_bg_color(object, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(object, radius, 0);
    return object;
}

void SetTokenLabel(lv_obj_t* label, int64_t value) {
    char text[24];
    if (value >= 1'000'000'000'000) {
        std::snprintf(text, sizeof(text), "%.1fT", value / 1e12);
    } else if (value >= 1'000'000'000) {
        std::snprintf(text, sizeof(text), "%.1fB", value / 1e9);
    } else if (value >= 1'000'000) {
        std::snprintf(text, sizeof(text), "%.1fM", value / 1e6);
    } else if (value >= 1'000) {
        std::snprintf(text, sizeof(text), "%.1fK", value / 1e3);
    } else {
        std::snprintf(text, sizeof(text), "%lld", value);
    }
    lv_label_set_text(label, text);
}

void SetExactTokenLabel(lv_obj_t* label, int64_t value) {
    char digits[24];
    const int length = std::snprintf(digits, sizeof(digits), "%lld", value);
    char text[32];
    int position = 0;
    for (int i = 0; i < length; ++i) {
        if (i > 0 && (length - i) % 3 == 0) {
            text[position++] = ',';
        }
        text[position++] = digits[i];
    }
    text[position] = '\0';
    const auto* font = &lv_font_montserrat_26;
    if (position > 9) {
        font = position <= 16 ? &lv_font_montserrat_16 : &lv_font_montserrat_14;
    }
    lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, text);
}

}  // namespace

void DeepSeekHome::Setup(lv_obj_t* screen, const lv_font_t* text_font) {
    page_ = lv_obj_create(screen);
    lv_obj_remove_style_all(page_);
    lv_obj_set_size(page_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    lv_obj_remove_flag(page_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(page_, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(page_, LV_OBJ_FLAG_CLICKABLE);
    home_ = Rectangle(page_, DISPLAY_WIDTH, DISPLAY_HEIGHT, kBackgroundColor);
    lv_obj_set_pos(home_, 0, 0);

    details_ = Rectangle(home_, DISPLAY_WIDTH, DISPLAY_HEIGHT, kBackgroundColor);
    lv_obj_set_style_bg_opa(details_, LV_OPA_TRANSP, 0);

    ring_ = lv_arc_create(details_);
    lv_obj_remove_flag(ring_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_style(ring_, nullptr, LV_PART_KNOB);
    lv_obj_set_size(ring_, 450, 450);
    lv_obj_center(ring_);
    lv_obj_set_style_pad_all(ring_, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring_, 11, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring_, lv_color_hex(kRingTrack), LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring_, 11, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(ring_, false, LV_PART_INDICATOR);
    lv_arc_set_rotation(ring_, 90);
    lv_arc_set_bg_angles(ring_, 0, 360);
    lv_arc_set_range(ring_, 0, DeepSeekUsage::kRingSteps);
    lv_arc_set_value(ring_, 0);

    balance_font_ = lv_font_montserrat_48;
    balance_font_.fallback = text_font;
    compact_balance_font_ = lv_font_montserrat_26;
    compact_balance_font_.fallback = text_font;
    compact_spend_font_ = lv_font_montserrat_16;
    compact_spend_font_.fallback = text_font;
    Label(details_, &lv_font_montserrat_26, "DeepSeek", kCenter, 57);
    balance_caption_ = Label(details_, text_font, "可用余额", kCenter, 91, kMuted);
    balance_ = Label(details_, &balance_font_, "--", kCenter, 123);
    usage_title_ = Label(details_, text_font, kUsagePending, kCenter, 188, kMuted);

    lv_obj_set_pos(Rectangle(details_, 1, 50, kGrid), kCenter, 226);
    Label(details_, text_font, "当日 Token", 151, 225, kMuted);
    Label(details_, text_font, "近 7 日 Token", 315, 225, kMuted);
    today_ = Label(details_, &lv_font_montserrat_26, "--", 151, 257);
    week_ = Label(details_, &lv_font_montserrat_26, "--", 315, 257);

    for (int i = 0; i < 3; ++i) {
        const int y = kPlotY + i * (kPlotHeight / 2);
        lv_obj_set_pos(Rectangle(details_, kPlotWidth + 1, 1, kGrid), kPlotX, y);
        y_ticks_[i] = Label(details_, &lv_font_montserrat_16, "--", 121, y - 9, kMuted);
        dates_[i] = Label(details_, &lv_font_montserrat_16, "--", kPlotX + i * (kPlotWidth / 2),
                          kPlotY + kPlotHeight + 10, kMuted);
    }
    chart_ = lv_line_create(details_);
    lv_obj_remove_flag(chart_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(chart_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(chart_, kPlotWidth + 3, kPlotHeight + 3);
    lv_obj_set_pos(chart_, kPlotX, kPlotY);
    lv_obj_set_style_line_color(chart_, lv_color_hex(kBlue), 0);
    lv_obj_set_style_line_width(chart_, 3, 0);
    lv_obj_set_style_line_rounded(chart_, true, 0);
    lv_obj_add_event_cb(
        chart_,
        [](lv_event_t* event) {
            auto* self = static_cast<DeepSeekHome*>(lv_event_get_user_data(event));
            auto* layer = lv_event_get_layer(event);
            lv_area_t coords{};
            lv_obj_get_coords(self->chart_, &coords);
            const int bottom = coords.y1 + kPlotHeight;
            lv_draw_rect_dsc_t fill;
            lv_draw_rect_dsc_init(&fill);
            fill.bg_color = lv_color_hex(kBlue);
            fill.bg_opa = LV_OPA_20;
            fill.bg_grad.dir = LV_GRAD_DIR_VER;
            fill.bg_grad.stops_count = 2;
            fill.bg_grad.stops[0].color = lv_color_hex(kBlue);
            fill.bg_grad.stops[0].opa = LV_OPA_20;
            fill.bg_grad.stops[0].frac = 0;
            fill.bg_grad.stops[1].color = lv_color_hex(kBlue);
            fill.bg_grad.stops[1].opa = LV_OPA_TRANSP;
            fill.bg_grad.stops[1].frac = 255;
            constexpr int kStep = 2;
            for (size_t seg = 0; seg + 1 < self->plot_.size(); ++seg) {
                const float x0 = static_cast<float>(self->plot_[seg].x);
                const float y0 = static_cast<float>(self->plot_[seg].y);
                const float x1 = static_cast<float>(self->plot_[seg + 1].x);
                const float y1 = static_cast<float>(self->plot_[seg + 1].y);
                const float dx = std::max(1.0f, x1 - x0);
                for (int x = static_cast<int>(x0); x < static_cast<int>(x1); x += kStep) {
                    const float t = (x - x0) / dx;
                    const int top = coords.y1 + static_cast<int>(std::lround(y0 + (y1 - y0) * t));
                    if (top < bottom) {
                        const lv_area_t col{coords.x1 + x, top,
                                            coords.x1 + std::min<int>(x + kStep - 1, static_cast<int>(x1)),
                                            bottom};
                        lv_draw_rect(layer, &fill, &col);
                    }
                }
            }
        },
        LV_EVENT_DRAW_MAIN_BEGIN, this);
    for (auto*& dot : dots_) {
        dot = Rectangle(details_, 9, 9, kBlue, LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_color(dot, lv_color_hex(BadgeTheme::kSurface), 0);
        lv_obj_set_style_border_width(dot, 2, 0);
        lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
    }

    leader_ = lv_line_create(details_);
    lv_obj_remove_flag(leader_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(leader_, 466, 466);
    lv_obj_set_pos(leader_, 0, 0);
    lv_obj_set_style_line_width(leader_, 1, 0);
    lv_obj_add_flag(leader_, LV_OBJ_FLAG_HIDDEN);
    marker_ = Rectangle(details_, 14, 14, kBlue, LV_RADIUS_CIRCLE);
    lv_obj_add_flag(marker_, LV_OBJ_FLAG_HIDDEN);
    amount_ = Label(details_, text_font, "", kCenter, 0, kAmountInk);
    lv_obj_set_style_max_width(amount_, 180, 0);
    lv_label_set_long_mode(amount_, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_pad_ver(amount_, 5, 0);
    lv_obj_set_style_pad_hor(amount_, 11, 0);
    lv_obj_set_style_radius(amount_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(amount_, LV_OPA_COVER, 0);
    lv_obj_add_flag(amount_, LV_OBJ_FLAG_HIDDEN);

    frame_image_ = lv_image_create(home_);
    lv_obj_remove_style_all(frame_image_);
    lv_obj_remove_flag(frame_image_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(frame_image_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(
        frame_image_,
        [](lv_event_t* event) {
            auto* self = static_cast<DeepSeekHome*>(lv_event_get_user_data(event));
            if (self->frame_buffer_.data) {
                lv_image_cache_drop(&self->frame_buffer_);
                heap_caps_free(self->frame_buffer_.unaligned_data);
                self->frame_buffer_ = {};
            }
        },
        LV_EVENT_DELETE, this);
    lv_display_add_event_cb(
        lv_obj_get_display(screen),
        [](lv_event_t* event) {
            static_cast<DeepSeekHome*>(lv_event_get_user_data(event))->RefreshFrame();
        },
        LV_EVENT_REFR_START, this);
}

void DeepSeekHome::SetMoving(bool moving) {
    moving_ = moving;
    if (!moving_ && frame_dirty_) {
        InvalidateFrame();
    }
}

const lv_draw_buf_t* DeepSeekHome::ForegroundFrame() const {
    if (frame_dirty_ || lv_obj_has_flag(frame_image_, LV_OBJ_FLAG_HIDDEN)) {
        return nullptr;
    }
    return &frame_buffer_;
}

void DeepSeekHome::InvalidateFrame() {
    frame_dirty_ = true;
    auto* display = lv_obj_get_display(page_);
    if (!moving_ && lv_display_is_invalidation_enabled(display)) {
        lv_timer_resume(lv_display_get_refr_timer(display));
    }
}

void DeepSeekHome::RefreshFrame() {
    if (!frame_dirty_ || moving_) {
        return;
    }
    frame_dirty_ = false;
    constexpr auto format = LV_COLOR_FORMAT_ARGB8888;
    if (!frame_buffer_.data) {
        const auto stride = lv_draw_buf_width_to_stride(DISPLAY_WIDTH, format);
        const auto size = stride * DISPLAY_HEIGHT;
        auto* pixels = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pixels) {
            if (lv_draw_buf_init(&frame_buffer_, DISPLAY_WIDTH, DISPLAY_HEIGHT, format, stride,
                                 pixels, size) == LV_RESULT_OK) {
                lv_draw_buf_set_flag(&frame_buffer_, LV_IMAGE_FLAGS_MODIFIABLE);
            } else {
                heap_caps_free(pixels);
            }
        }
    }
    const bool ready = frame_buffer_.data && lv_snapshot_take_to_draw_buf(
                                                 details_, format, &frame_buffer_) == LV_RESULT_OK;
    lv_obj_set_flag(details_, LV_OBJ_FLAG_HIDDEN, ready);
    lv_obj_set_flag(frame_image_, LV_OBJ_FLAG_HIDDEN, !ready);
    if (ready) {
        static_assert(DISPLAY_WIDTH <= 32 * kForegroundBlockWidth);
        for (int y = 0; y < DISPLAY_HEIGHT; ++y) {
            const auto* row = reinterpret_cast<const lv_color32_t*>(
                frame_buffer_.data + y * frame_buffer_.header.stride);
            uint32_t blocks = 0;
            for (int x = 0; x < DISPLAY_WIDTH; ++x) {
                if (row[x].alpha) {
                    blocks |= uint32_t{1} << (x / kForegroundBlockWidth);
                }
            }
            foreground_blocks_[y] = blocks;
        }
        if (lv_image_get_src(frame_image_) != &frame_buffer_) {
            lv_image_set_src(frame_image_, &frame_buffer_);
        }
        lv_obj_invalidate(frame_image_);
    }
}

void DeepSeekHome::UpdateBalance(const char* amount, const char* caption) {
    const char* balance_text = amount && *amount && std::strlen(amount) <= 24 ? amount : "--";
    const auto* font = &balance_font_;
    if (TextWidth(balance_text, font) > 304) {
        font = &compact_balance_font_;
    }
    if (TextWidth(balance_text, font) > 304) {
        font = &compact_spend_font_;
    }
    lv_obj_set_style_text_font(balance_, font, 0);
    lv_label_set_text(balance_, balance_text);
    lv_label_set_text(balance_caption_, caption);
    if (!lv_obj_has_flag(amount_, LV_OBJ_FLAG_HIDDEN)) {
        PlaceSpendLabel();
    }
    InvalidateFrame();
}

void DeepSeekHome::UpdateUsage(const std::optional<DeepSeekUsage>& usage) {
    if (!usage) {
        ClearUsage();
        return;
    }
    lv_label_set_text_fmt(usage_title_, "账号用量 · %s", usage->dates.back().data());
    SetExactTokenLabel(today_, usage->today_tokens);
    SetExactTokenLabel(week_,
                       std::accumulate(usage->tokens.begin(), usage->tokens.end(), int64_t{0}));
    UpdateChart(*usage);
    UpdateSpend(usage->spend);
    InvalidateFrame();
}

void DeepSeekHome::ClearUsage() {
    lv_label_set_text(usage_title_, kUsagePending);
    lv_label_set_text(today_, "--");
    lv_label_set_text(week_, "--");
    lv_obj_add_flag(chart_, LV_OBJ_FLAG_HIDDEN);
    for (auto* dot : dots_) {
        lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
    }
    for (auto* tick : y_ticks_) {
        lv_label_set_text(tick, "--");
    }
    for (auto* date : dates_) {
        lv_label_set_text(date, "--");
    }
    ClearSpend();
    InvalidateFrame();
}

void DeepSeekHome::UpdateChart(const DeepSeekUsage& usage) {
    const auto& tokens = usage.tokens;
    const int64_t peak = *std::max_element(tokens.begin(), tokens.end());
    const double decade = std::pow(10, std::floor(std::log10(std::max(peak / 2.0, 1.0))));
    const double half = peak / (2 * decade);
    const double step = half <= 1 ? 1 : half <= 2.5 ? 2.5 : half <= 5 ? 5 : 10;
    const int64_t top = static_cast<int64_t>(2 * step * decade);
    for (size_t i = 0; i < tokens.size(); ++i) {
        const int x = kPlotWidth * i / 6;
        const int y = kPlotHeight - tokens[i] * kPlotHeight / top;
        plot_[i] = {x, y};
        lv_obj_set_pos(dots_[i], kPlotX + x - 4, kPlotY + y - 4);
        lv_obj_remove_flag(dots_[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_line_set_points_mutable(chart_, plot_.data(), plot_.size());
    lv_obj_remove_flag(chart_, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 3; ++i) {
        SetTokenLabel(y_ticks_[i], (2 - i) * top / 2);
        lv_label_set_text(dates_[i], usage.dates[i * 3].data());
    }
}

void DeepSeekHome::ClearSpend() {
    lv_arc_set_value(ring_, 0);
    lv_obj_add_flag(amount_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(marker_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(leader_, LV_OBJ_FLAG_HIDDEN);
}

void DeepSeekHome::UpdateSpend(const DeepSeekUsage::Spend& spend) {
    if (spend.text.front() == '\0') {
        ClearSpend();
        return;
    }
    const auto* font = balance_font_.fallback;
    lv_obj_set_style_text_font(
        amount_, TextWidth(spend.text.data(), font) > 103 ? &compact_spend_font_ : font, 0);
    if (spend.progress < 0) {
        ClearSpend();
        lv_label_set_text(amount_, spend.text.data());
        lv_obj_set_style_text_color(amount_, lv_color_hex(kAmountInk), 0);
        lv_obj_set_style_bg_color(amount_, lv_color_hex(kUnavailableSpend), 0);
        lv_obj_remove_flag(amount_, LV_OBJ_FLAG_HIDDEN);
        PlaceSpendLabel();
        return;
    }

    const auto color = lv_color_hex(kSpendColors[spend.level]);
    lv_arc_set_value(ring_, spend.progress);
    lv_obj_set_style_arc_color(ring_, color, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(marker_, color, 0);
    lv_obj_set_style_text_color(amount_, lv_color_hex(kAmountOnColor), 0);
    lv_obj_set_style_bg_color(amount_, color, 0);
    lv_obj_set_style_line_color(leader_, color, 0);
    lv_label_set_text(amount_, spend.text.data());
    lv_obj_remove_flag(amount_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(marker_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(leader_, LV_OBJ_FLAG_HIDDEN);
    PlaceSpendLabel();
}

void DeepSeekHome::PlaceSpendLabel() {
    constexpr double kSafeRadius = 209;
    const bool has_progress = !lv_obj_has_flag(marker_, LV_OBJ_FLAG_HIDDEN);
    const double angle =
        (0.5 + 2.0 * lv_arc_get_value(ring_) / DeepSeekUsage::kRingSteps) * std::numbers::pi;
    const lv_point_precise_t head{
        kCenter + static_cast<int>(std::lround(kRingRadius * std::cos(angle))),
        kCenter + static_cast<int>(std::lround(kRingRadius * std::sin(angle))),
    };
    lv_obj_set_pos(marker_, head.x - 7, head.y - 7);
    lv_obj_update_layout(amount_);
    const int half_width = (lv_obj_get_width(amount_) + 1) / 2;
    const int half_height = (lv_obj_get_height(amount_) + 1) / 2;
    const int radius_squared =
        kSafeRadius * kSafeRadius - half_width * half_width - half_height * half_height;
    std::vector<lv_area_t> occupied{
        {153, 14, 313, 52},
        {201, 396, 266, 408},
        {kPlotX - 4, kPlotY - 4, kPlotX + kPlotWidth + 4, kPlotY + kPlotHeight + 4},
    };
    occupied.reserve(17);
    lv_area_t origin;
    lv_obj_get_coords(details_, &origin);
    for (uint32_t i = 0; i < lv_obj_get_child_count(details_); ++i) {
        auto* child = lv_obj_get_child(details_, i);
        if (child != amount_ && lv_obj_check_type(child, &lv_label_class)) {
            lv_area_t bounds;
            lv_obj_get_coords(child, &bounds);
            lv_area_move(&bounds, -origin.x1, -origin.y1);
            lv_area_increase(&bounds, 4, 4);
            occupied.push_back(bounds);
        }
    }
    const auto intersects_ink = [&occupied](const lv_area_t& area) {
        return std::ranges::any_of(occupied, [&area](const lv_area_t& item) {
            return area.x1 <= item.x2 && area.x2 >= item.x1 && area.y1 <= item.y2 &&
                   area.y2 >= item.y1;
        });
    };
    lv_point_precise_t center{
        kCenter, kCenter + static_cast<int>(std::sqrt(radius_squared + half_height * half_height)) -
                     half_height};
    for (int step = 0; step < 180; ++step) {
        // Find the closest clear position on the inside of the ring.
        const int turn = (step + 1) / 2 * (step % 2 == 0 ? 2 : -2);
        const double direction = angle + turn * std::numbers::pi / 180;
        const double dx = std::cos(direction);
        const double dy = std::sin(direction);
        const double inset = std::abs(dx) * half_width + std::abs(dy) * half_height;
        const double radius = std::sqrt(radius_squared + inset * inset) - inset;
        const int x = kCenter + static_cast<int>(std::lround(dx * radius));
        const int y = kCenter + static_cast<int>(std::lround(dy * radius));
        if (!intersects_ink({x - half_width, y - half_height, x + half_width, y + half_height})) {
            center = {x, y};
            break;
        }
    }
    lv_obj_align(amount_, LV_ALIGN_TOP_MID, center.x - kCenter, center.y - half_height);
    leader_points_ = {head, center};
    lv_line_set_points_mutable(leader_, leader_points_.data(), leader_points_.size());
    const lv_area_t leader_bounds{std::min(head.x, center.x), std::min(head.y, center.y),
                                  std::max(head.x, center.x), std::max(head.y, center.y)};
    lv_obj_set_flag(leader_, LV_OBJ_FLAG_HIDDEN, !has_progress || intersects_ink(leader_bounds));
}
#endif
