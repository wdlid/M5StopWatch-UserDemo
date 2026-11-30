/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include <mooncake.h>
#include <mooncake_log.h>
#include <cstdint>
#include <functional>
#include <smooth_ui_toolkit.hpp>
#include <smooth_lvgl.hpp>
#include <assets/assets.h>
#include <fmt/chrono.h>
#include <hal/hal.h>
#include <memory>
#include <vector>
#include <lvgl.h>

using namespace smooth_ui_toolkit;
using namespace smooth_ui_toolkit::lvgl_cpp;

/**
 * @brief Detects top-down swipe to open Quick Settings and upward swipe to close it.
 */
class StatuBarGesture {
public:
    std::function<void(void)> onGesture;
    std::function<void(void)> onSwipeUp;

    StatuBarGesture() : _is_tracking_down(false), _is_tracking_up(false), _last_state(LV_INDEV_STATE_REL)
    {
    }

    void init()
    {
        _is_tracking_down = false;
        _is_tracking_up   = false;
        _last_state       = LV_INDEV_STATE_REL;
        _top_threshold    = 46;  // Trigger within top 46px bezel zone
        _swipe_min_dist   = 45;
    }

    void update(bool isDropdownOpen)
    {
        lv_indev_t* indev = GetHAL().lvTouchpad;
        if (!indev) {
            return;
        }

        lv_indev_state_t state = lv_indev_get_state(indev);
        lv_point_t curr_point;
        lv_indev_get_point(indev, &curr_point);

        if (state == LV_INDEV_STATE_PR && _last_state == LV_INDEV_STATE_REL) {
            if (!isDropdownOpen && curr_point.y <= _top_threshold && curr_point.y >= 0) {
                _start_point      = curr_point;
                _is_tracking_down = true;
                _is_tracking_up   = false;
            } else if (isDropdownOpen) {
                _start_point      = curr_point;
                _is_tracking_up   = true;
                _is_tracking_down = false;
            } else {
                _is_tracking_down = false;
                _is_tracking_up   = false;
            }
        } else if (state == LV_INDEV_STATE_REL && _last_state == LV_INDEV_STATE_PR) {
            int delta_y = curr_point.y - _start_point.y;
            int delta_x = abs(curr_point.x - _start_point.x);

            if (_is_tracking_down && delta_y > _swipe_min_dist && delta_y > delta_x) {
                if (onGesture) {
                    onGesture();
                }
            } else if (_is_tracking_up && (-delta_y) > _swipe_min_dist && (-delta_y) > delta_x) {
                if (onSwipeUp) {
                    onSwipeUp();
                }
            }
            _is_tracking_down = false;
            _is_tracking_up   = false;
        }

        _last_state = state;
    }

private:
    bool _is_tracking_down;
    bool _is_tracking_up;
    lv_indev_state_t _last_state;
    lv_point_t _start_point;
    int _top_threshold;
    int _swipe_min_dist;
};

namespace status_bar_view {

constexpr uint32_t _brightness_dark  = 0xF5B041;  // Warm sunlit amber
constexpr uint32_t _brightness_light = 0xF59E0B;
constexpr uint32_t _volume_dark      = 0x38BDF8;  // Crisp sky cyan
constexpr uint32_t _volume_light     = 0x0EA5E9;

class QuickSliderPill {
public:
    QuickSliderPill(lv_obj_t* parent, int y, const char* symbol, int minVal, int maxVal, uint32_t darkAccent,
                    uint32_t lightAccent, std::function<void(int, bool)> onChanged)
        : _dark_accent(darkAccent), _light_accent(lightAccent), _on_changed(std::move(onChanged))
    {
        _slider = std::make_unique<Slider>(parent);
        _slider->setSize(280, 56);
        _slider->align(LV_ALIGN_TOP_MID, 0, y);
        _slider->setRange(minVal, maxVal, false);
        _slider->setBgOpa(LV_OPA_COVER, LV_PART_MAIN);
        _slider->setBorderWidth(0, LV_PART_MAIN);
        _slider->setRadius(LV_RADIUS_CIRCLE, LV_PART_MAIN);

        _slider->setBgOpa(LV_OPA_COVER, LV_PART_INDICATOR);
        _slider->setBorderWidth(0, LV_PART_INDICATOR);
        _slider->setRadius(LV_RADIUS_CIRCLE, LV_PART_INDICATOR);

        // Hide knob for clean iOS/WatchOS-style pill bar
        lv_obj_set_style_bg_opa(_slider->get(), LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_border_width(_slider->get(), 0, LV_PART_KNOB);
        lv_obj_set_style_pad_all(_slider->get(), 0, LV_PART_KNOB);
        lv_obj_set_ext_click_area(_slider->get(), 10);

        _icon = std::make_unique<Label>(_slider->get());
        _icon->setText(symbol);
        _icon->setTextFont(&lv_font_montserrat_20);
        _icon->align(LV_ALIGN_LEFT_MID, 20, 0);
        _icon->removeFlag(LV_OBJ_FLAG_CLICKABLE);

        _value_label = std::make_unique<Label>(_slider->get());
        _value_label->setText("0%");
        _value_label->setTextFont(&MontserratSemiBold18);
        _value_label->align(LV_ALIGN_RIGHT_MID, -20, 0);
        _value_label->removeFlag(LV_OBJ_FLAG_CLICKABLE);

        applyTheme();

        _slider->onValueChanged().connect([this](int32_t val) {
            if (_syncing) {
                return;
            }
            updateLabel(static_cast<int>(val));
            if (_on_changed) {
                _on_changed(static_cast<int>(val), false);
            }
        });

        lv_obj_add_event_cb(
            _slider->get(),
            [](lv_event_t* e) {
                auto* self = static_cast<QuickSliderPill*>(lv_event_get_user_data(e));
                if (self && self->_on_changed) {
                    int val = lv_slider_get_value(self->_slider->get());
                    self->_on_changed(val, true);
                }
            },
            LV_EVENT_RELEASED, this);
    }

    void setValue(int val)
    {
        _syncing = true;
        _slider->setValue(val);
        _syncing = false;
        updateLabel(val);
    }

    void applyTheme()
    {
        const bool is_light = (GetHAL().getThemeMode() == Hal::ThemeMode::Light);
        const uint32_t track_col  = is_light ? 0xE2E8F0 : 0x222730;
        const uint32_t accent_col = is_light ? _light_accent : _dark_accent;
        const uint32_t fg_col     = is_light ? 0x1E293B : 0xFFFFFF;

        _slider->setBgColor(lv_color_hex(track_col), LV_PART_MAIN);
        _slider->setBgColor(lv_color_hex(accent_col), LV_PART_INDICATOR);
        _icon->setTextColor(lv_color_hex(fg_col));
        _value_label->setTextColor(lv_color_hex(fg_col));
    }

    bool isSliderPressed() const
    {
        return _slider && lv_obj_has_state(_slider->get(), LV_STATE_PRESSED);
    }

private:
    void updateLabel(int val)
    {
        _value_label->setText(fmt::format("{}%", val));
    }

    uint32_t _dark_accent  = 0;
    uint32_t _light_accent = 0;
    std::unique_ptr<Slider> _slider;
    std::unique_ptr<Label> _icon;
    std::unique_ptr<Label> _value_label;
    std::function<void(int, bool)> _on_changed;
    bool _syncing = false;
};

class QuickThemePill {
public:
    QuickThemePill(lv_obj_t* parent, int y, std::function<void(Hal::ThemeMode)> onChanged)
        : _on_changed(std::move(onChanged))
    {
        _btn = std::make_unique<Container>(parent);
        _btn->setSize(164, 48);
        _btn->align(LV_ALIGN_TOP_MID, 0, y);
        _btn->setRadius(LV_RADIUS_CIRCLE);
        _btn->setBgOpa(LV_OPA_COVER);
        _btn->setBorderWidth(1);
        _btn->setPaddingAll(0);
        _btn->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(_btn->get(), LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(_btn->get(), LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(_btn->get(), 10, 0);

        _icon = std::make_unique<Label>(_btn->get());
        _icon->setText(LV_SYMBOL_TINT);
        _icon->setTextFont(&lv_font_montserrat_20);
        _icon->removeFlag(LV_OBJ_FLAG_CLICKABLE);

        _label = std::make_unique<Label>(_btn->get());
        _label->setText("Dark");
        _label->setTextFont(&MontserratSemiBold18);
        _label->removeFlag(LV_OBJ_FLAG_CLICKABLE);

        applyTheme();

        _btn->onClick().connect([this]() {
            Hal::ThemeMode next =
                (GetHAL().getThemeMode() == Hal::ThemeMode::Light) ? Hal::ThemeMode::Dark : Hal::ThemeMode::Light;
            setTheme(next);
            if (_on_changed) {
                _on_changed(next);
            }
        });
    }

    void setTheme(Hal::ThemeMode mode)
    {
        _label->setText(mode == Hal::ThemeMode::Light ? "Light" : "Dark");
    }

    void applyTheme()
    {
        const bool is_light    = (GetHAL().getThemeMode() == Hal::ThemeMode::Light);
        const uint32_t bg      = is_light ? 0xFFFFFF : 0x222730;
        const uint32_t pressed = is_light ? 0xE2E8F0 : 0x303744;
        const uint32_t border  = is_light ? 0xCBD5E1 : 0x353D4B;
        const uint32_t fg      = is_light ? 0x1E293B : 0xF8FAFC;
        const uint32_t accent  = is_light ? 0x6366F1 : 0x818CF8;

        _btn->setBgColor(lv_color_hex(bg));
        lv_obj_set_style_bg_color(_btn->get(), lv_color_hex(pressed), LV_STATE_PRESSED);
        _btn->setBorderColor(lv_color_hex(border));
        _icon->setTextColor(lv_color_hex(accent));
        _label->setTextColor(lv_color_hex(fg));
    }

private:
    std::unique_ptr<Container> _btn;
    std::unique_ptr<Label> _icon;
    std::unique_ptr<Label> _label;
    std::function<void(Hal::ThemeMode)> _on_changed;
};

class StatusBarView {
public:
    StatusBarView(lv_obj_t* parent, uint32_t /*colorSecondary*/, uint32_t /*colorPrimary*/)
    {
        _last_theme = GetHAL().getThemeMode();

        // Full-screen dimmed backdrop (tap outside to dismiss)
        _backdrop = std::make_unique<Container>(parent);
        _backdrop->setSize(466, 466);
        _backdrop->align(LV_ALIGN_CENTER, 0, 0);
        _backdrop->setRadius(0);
        _backdrop->setBorderWidth(0);
        _backdrop->setPaddingAll(0);
        _backdrop->setBgOpa(LV_OPA_80);
        _backdrop->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
        _backdrop->onClick().connect([this]() { hide(); });

        // Borderless floating control stack centered in the circular dial
        _card = std::make_unique<Container>(_backdrop->get());
        _card->setSize(300, 232);
        _card->align(LV_ALIGN_CENTER, 0, _pos_y_show);
        _card->setRadius(0);
        _card->setBgOpa(LV_OPA_TRANSP);
        _card->setBorderWidth(0);
        _card->setPaddingAll(0);
        _card->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
        _card->removeFlag(LV_OBJ_FLAG_CLICKABLE);

        // Brightness pill slider (5% - 100%)
        _brightness_row = std::make_unique<QuickSliderPill>(
            _card->get(), 0, LV_SYMBOL_EYE_OPEN, 5, 100, _brightness_dark, _brightness_light,
            [](int val, bool save) { GetHAL().setBackLightBrightness(val, save); });

        // Volume pill slider (0% - 100%)
        _volume_row = std::make_unique<QuickSliderPill>(
            _card->get(), 72, LV_SYMBOL_VOLUME_MAX, 0, 100, _volume_dark, _volume_light,
            [](int val, bool save) { GetHAL().setSpeakerVolume(val, save); });

        // Theme toggle pill (Dark / Light)
        _theme_row = std::make_unique<QuickThemePill>(_card->get(), 148, [this](Hal::ThemeMode mode) {
            GetHAL().setThemeMode(mode, true);
            applyTheme();
        });

        // Minimal bottom handle pill (tap or swipe up to close)
        _handle = std::make_unique<Container>(_card->get());
        _handle->setSize(48, 5);
        _handle->align(LV_ALIGN_BOTTOM_MID, 0, -4);
        _handle->setRadius(LV_RADIUS_CIRCLE);
        _handle->setBorderWidth(0);
        _handle->setBgOpa(LV_OPA_70);
        lv_obj_set_ext_click_area(_handle->get(), 16);
        _handle->onClick().connect([this]() { hide(); });

        applyTheme();

        _backdrop->setHidden(true);
        _is_hidden = true;
        _pos_y_anim.springOptions().bounce         = 0.08;
        _pos_y_anim.springOptions().visualDuration = 0.25;
        _pos_y_anim.teleport(_pos_y_hide);
        _card->setPos(0, _pos_y_hide);
    }

    void update()
    {
        _pos_y_anim.update();
        if (!_pos_y_anim.done()) {
            _card->setPos(0, _pos_y_anim.directValue());
        } else {
            _card->setPos(0, _is_hidden ? _pos_y_hide : _pos_y_show);
            if (_hide_panel_flag) {
                _hide_panel_flag = false;
                _backdrop->setHidden(true);
            }
        }
    }

    void show()
    {
        if (GetHAL().getThemeMode() != _last_theme) {
            applyTheme();
        }
        _brightness_row->setValue(GetHAL().getBackLightBrightness());
        _volume_row->setValue(GetHAL().getSpeakerVolume());
        _theme_row->setTheme(GetHAL().getThemeMode());
        _backdrop->moveForeground();
        _backdrop->setHidden(false);
        _hide_panel_flag = false;
        _pos_y_anim      = _pos_y_show;
        _is_hidden       = false;
    }

    void hide()
    {
        _pos_y_anim      = _pos_y_hide;
        _is_hidden       = true;
        _hide_panel_flag = true;
    }

    bool isHidden() const
    {
        return _is_hidden;
    }

    bool isSliderDragging() const
    {
        return (_brightness_row && _brightness_row->isSliderPressed()) ||
               (_volume_row && _volume_row->isSliderPressed());
    }

private:
    void applyTheme()
    {
        const auto mode  = GetHAL().getThemeMode();
        const bool light = (mode == Hal::ThemeMode::Light);
        _last_theme      = mode;

        _backdrop->setBgColor(lv_color_hex(light ? 0xF1F5F9 : 0x05070A));
        _handle->setBgColor(lv_color_hex(light ? 0x64748B : 0x94A3B8));

        if (_brightness_row) {
            _brightness_row->applyTheme();
        }
        if (_volume_row) {
            _volume_row->applyTheme();
        }
        if (_theme_row) {
            _theme_row->applyTheme();
        }
    }

    const int _pos_y_show = 8;
    const int _pos_y_hide = -360;

    std::unique_ptr<Container> _backdrop;
    std::unique_ptr<Container> _card;
    std::unique_ptr<Container> _handle;
    std::unique_ptr<QuickSliderPill> _brightness_row;
    std::unique_ptr<QuickSliderPill> _volume_row;
    std::unique_ptr<QuickThemePill> _theme_row;

    Hal::ThemeMode _last_theme = Hal::ThemeMode::Dark;
    AnimateValue _pos_y_anim;
    bool _is_hidden       = true;
    bool _hide_panel_flag = false;
};

}  // namespace status_bar_view

/**
 * @brief Quick Settings dropdown controller (replaces legacy status bar pill).
 */
class StatusBar {
public:
    void init(lv_obj_t* parent, uint32_t colorSecondary, uint32_t colorPrimary, bool silent)
    {
        _status_bar_gesture            = std::make_unique<StatuBarGesture>();
        _status_bar_gesture->onGesture = [&]() { handle_gesture(); };
        _status_bar_gesture->onSwipeUp = [&]() {
            if (_status_bar_view && !_status_bar_view->isHidden() && !_status_bar_view->isSliderDragging()) {
                _status_bar_view->hide();
            }
        };
        _status_bar_gesture->init();

        _status_bar_view = std::make_unique<status_bar_view::StatusBarView>(parent, colorSecondary, colorPrimary);

        if (!silent) {
            _status_bar_view->show();
        }
    }

    void update()
    {
        bool open = _status_bar_view && !_status_bar_view->isHidden();
        _status_bar_gesture->update(open);
        _status_bar_view->update();
    }

    void show()
    {
        handle_gesture();
    }

    bool isHidden() const
    {
        return _status_bar_view == nullptr ? true : _status_bar_view->isHidden();
    }

private:
    std::unique_ptr<StatuBarGesture> _status_bar_gesture;
    std::unique_ptr<status_bar_view::StatusBarView> _status_bar_view;

    void handle_gesture()
    {
        if (_status_bar_view) {
            _status_bar_view->show();
        }
    }
};

namespace view {

static std::unique_ptr<StatusBar> _status_bar;

void create_status_bar(uint32_t colorSecondary, uint32_t colorPrimary, bool silent, lv_obj_t* parent)
{
    if (colorSecondary == 0xEDF4FF && colorPrimary == 0x385179) {
        colorSecondary = GetHAL().getTheme().statusBarSecondary;
        colorPrimary   = GetHAL().getTheme().statusBarPrimary;
    }
    _status_bar = std::make_unique<StatusBar>();
    _status_bar->init(parent, colorSecondary, colorPrimary, silent);
}

void update_status_bar()
{
    if (_status_bar) {
        _status_bar->update();
    }
}

void show_status_bar()
{
    if (_status_bar) {
        _status_bar->show();
    }
}

bool is_status_bar_hidden()
{
    return _status_bar == nullptr ? true : _status_bar->isHidden();
}

bool is_status_bar_created()
{
    return _status_bar != nullptr;
}

void destroy_status_bar()
{
    _status_bar.reset();
}

}  // namespace view
