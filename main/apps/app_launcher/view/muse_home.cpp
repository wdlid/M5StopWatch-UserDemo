/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "muse_home.h"

#include "muse_avatar.h"

#include <assets/assets.h>
#include <hal/hal.h>
#include <mooncake_log.h>
#include <fmt/format.h>
#include <algorithm>
#include <cstdlib>

using namespace uitk;
using namespace uitk::lvgl_cpp;

namespace {

constexpr int kScreen   = 466;
constexpr int kOpenY    = 128;
constexpr int kClosedY  = 408;
constexpr uint32_t kStage = 0x100E14;
constexpr uint32_t kSheet = 0x1C1726;
constexpr uint32_t kInk   = 0xE8E2EE;

struct Swatch {
    uint32_t bg;
    uint32_t border;
};

constexpr Swatch kSwatches[] = {
    {0xC88CA6, 0xDBA4BC}, {0xCFA082, 0xE2B79B}, {0x82AFCB, 0x9BC4DE},
    {0xA190BE, 0xB8A8D3}, {0x7EBAA2, 0x97CEB8}, {0xD1BE74, 0xE3D28E},
};

int swatchForIcon(const void* icon)
{
    if (icon == &icon_clock) {
        return 1;
    }
    if (icon == &icon_stopwatch) {
        return 2;
    }
    if (icon == &icon_badge) {
        return 3;
    }
    if (icon == &icon_imu) {
        return 4;
    }
    if (icon == &icon_setup) {
        return 5;
    }
    return 0;
}

std::string friendlyName(const std::string& name)
{
    if (name == "AlarmClock") {
        return "闹钟";
    }
    if (name == "Stopwatch") {
        return "秒表";
    }
    if (name == "Badge") {
        return "徽章";
    }
    if (name == "IMU") {
        return "姿态";
    }
    if (name == "Settings") {
        return "设置";
    }
    return name;
}

}  // namespace

namespace view {

void MuseHomeView::sheetExec(void* var, int32_t value)
{
    static_cast<MuseHomeView*>(var)->applySheetY(static_cast<int>(value));
}

MuseHomeView::MuseHomeView() = default;

MuseHomeView::~MuseHomeView()
{
    lv_anim_delete(this, MuseHomeView::sheetExec);
}

void MuseHomeView::refreshTalkBlock()
{
    _block_talk.store(_web_active || _drawer_t > 0.12f || _gesture, std::memory_order_relaxed);
}

void MuseHomeView::applySheetY(int y)
{
    y        = std::clamp(y, kOpenY, kClosedY);
    _sheet_y = y;
    if (_sheet) {
        lv_obj_set_y(_sheet->get(), y);
    }
    const float span = static_cast<float>(kClosedY - kOpenY);
    _drawer_t        = (span > 1.0f) ? static_cast<float>(kClosedY - y) / span : 0.0f;
    _drawer_t        = std::clamp(_drawer_t, 0.0f, 1.0f);

    if (_dim) {
        const auto opa = static_cast<lv_opa_t>(_drawer_t * 150.0f);
        _dim->setBgOpa(opa);
        if (_drawer_t > 0.18f) {
            _dim->addFlag(LV_OBJ_FLAG_CLICKABLE);
        } else {
            _dim->removeFlag(LV_OBJ_FLAG_CLICKABLE);
        }
    }
    if (_hint) {
        _hint->setHidden(_drawer_t > 0.22f);
    }
    if (_bubble) {
        _bubble->setHidden(!_transcript_on || _drawer_t > 0.08f || _web_active);
    }
    refreshTalkBlock();
}

void MuseHomeView::snapSheet(int target_y)
{
    target_y = std::clamp(target_y, kOpenY, kClosedY);
    if (target_y == _sheet_y) {
        return;
    }
    lv_anim_delete(this, MuseHomeView::sheetExec);
    if (target_y == kOpenY && _drawer_t < 0.45f) {
        _want_haptic.store(true, std::memory_order_relaxed);
    }

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, this);
    lv_anim_set_exec_cb(&anim, MuseHomeView::sheetExec);
    lv_anim_set_values(&anim, _sheet_y, target_y);
    const int dist = std::abs(target_y - _sheet_y);
    const int span = std::max(1, kClosedY - kOpenY);
    const int ms   = std::clamp(dist * 340 / span, 180, 380);
    lv_anim_set_duration(&anim, static_cast<uint32_t>(ms));
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_start(&anim);
}

void MuseHomeView::closeDrawer()
{
    if (_sheet_y < kClosedY - 1) {
        snapSheet(kClosedY);
    }
}

void MuseHomeView::toggleDrawer()
{
    if (_web_active) {
        return;
    }
    snapSheet(_drawer_t > 0.5f ? kClosedY : kOpenY);
}

void MuseHomeView::bindGesture(lv_obj_t* obj)
{
    lv_obj_add_event_cb(
        obj,
        [](lv_event_t* e) {
            auto* self = static_cast<MuseHomeView*>(lv_event_get_user_data(e));
            if (self != nullptr) {
                self->handleGesture(e);
            }
        },
        LV_EVENT_ALL, this);
}

void MuseHomeView::handleGesture(lv_event_t* e)
{
    if (_web_active || _dim == nullptr) {
        return;
    }

    const auto code   = lv_event_get_code(e);
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr && code != LV_EVENT_CLICKED) {
        return;
    }
    lv_point_t point{0, 0};
    if (indev != nullptr) {
        lv_indev_get_point(indev, &point);
    }

    if (code == LV_EVENT_PRESSED) {
        lv_anim_delete(this, MuseHomeView::sheetExec);
        _gesture         = true;
        _gest_moved      = false;
        _suppress_click  = false;
        _gest_x0         = point.x;
        _gest_y0         = point.y;
        _gest_y1         = point.y;
        _gest_sheet0     = _sheet_y;
        _vel_y           = 0;
        refreshTalkBlock();
    } else if (code == LV_EVENT_PRESSING && _gesture) {
        const int dy = point.y - _gest_y0;
        const int dx = point.x - _gest_x0;
        _vel_y       = point.y - _gest_y1;
        _gest_y1     = point.y;
        if (!_gest_moved && std::abs(dy) > 10 && std::abs(dy) > std::abs(dx)) {
            _gest_moved     = true;
            _suppress_click = true;
        }
        if (_gest_moved) {
            applySheetY(_gest_sheet0 + dy);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const bool moved = _gesture && _gest_moved;
        _gesture          = false;
        refreshTalkBlock();
        if (moved) {
            int target = (_drawer_t > 0.22f) ? kOpenY : kClosedY;
            if (_vel_y <= -10) {
                target = kOpenY;
            } else if (_vel_y >= 10) {
                target = kClosedY;
            }
            snapSheet(target);
        }
    } else if (code == LV_EVENT_CLICKED) {
        if (lv_event_get_target(e) == _dim->get() && !_suppress_click) {
            closeDrawer();
        }
    }
}

void MuseHomeView::init(std::vector<mooncake::AppProps_t> appProps)
{
    mclog::tagInfo("MuseHome", "init");
    _key_manager = std::make_unique<input::KeyManager>();
    lv_obj_remove_flag(lv_screen_active(), LV_OBJ_FLAG_SCROLLABLE);

    _panel = std::make_unique<Container>(lv_screen_active());
    _panel->align(LV_ALIGN_CENTER, 0, 0);
    _panel->setSize(kScreen, kScreen);
    _panel->setRadius(0);
    _panel->setBorderWidth(0);
    _panel->setPaddingAll(0);
    _panel->setBgColor(lv_color_hex(kStage));
    _panel->setBgOpa(LV_OPA_COVER);
    _panel->removeFlag(LV_OBJ_FLAG_SCROLLABLE);

    _avatar = std::make_unique<MuseAvatar>();
    _avatar->mount(_panel->get(), -28, kStage);

    _pattern = std::make_unique<Container>(_panel->get());
    lv_obj_set_pos(_pattern->get(), 78, 48);
    _pattern->setSize(310, 230);
    _pattern->setRadius(115);
    _pattern->setBgOpa(LV_OPA_TRANSP);
    _pattern->setBorderWidth(0);
    _pattern->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _pattern->addFlag(LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        _pattern->get(),
        [](lv_event_t* e) {
            auto* self = static_cast<MuseHomeView*>(lv_event_get_user_data(e));
            if (self == nullptr) {
                return;
            }
            const auto code = lv_event_get_code(e);
            if (code == LV_EVENT_PRESSED) {
                if (self->_web_active) {
                    self->_web_request.store(true, std::memory_order_relaxed);
                    return;
                }
                if (self->blocksTalk()) {
                    return;
                }
                self->_pattern_pressed.store(true, std::memory_order_relaxed);
            } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                self->_pattern_pressed.store(false, std::memory_order_relaxed);
            }
        },
        LV_EVENT_ALL, this);

    _time_label = std::make_unique<Label>(_panel->get());
    _time_label->setTextFont(&MontserratSemiBold26);
    _time_label->setTextColor(lv_color_hex(0xD5CED6));
    _time_label->setText("--:--");
    _time_label->align(LV_ALIGN_TOP_MID, 0, 18);
    _time_label->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _status_label = std::make_unique<Label>(_panel->get());
    _status_label->setTextFont(&lv_font_misans_18);
    _status_label->setTextColor(lv_color_hex(0xE4D3C6));
    _status_label->setWidth(280);
    _status_label->setTextAlign(LV_TEXT_ALIGN_CENTER);
    _status_label->setLongMode(LV_LABEL_LONG_MODE_DOTS);
    _status_label->setText("");
    _status_label->align(LV_ALIGN_TOP_MID, 0, 52);
    _status_label->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _bubble = std::make_unique<Container>(_panel->get());
    lv_obj_set_width(_bubble->get(), 318);
    lv_obj_set_height(_bubble->get(), LV_SIZE_CONTENT);
    _bubble->align(LV_ALIGN_BOTTOM_MID, 0, -68);
    _bubble->setRadius(22);
    _bubble->setBgColor(lv_color_hex(0x2A2436));
    _bubble->setBgOpa(230);
    _bubble->setBorderWidth(0);
    _bubble->setPaddingAll(12);
    _bubble->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _bubble->removeFlag(LV_OBJ_FLAG_CLICKABLE);
    _bubble->setHidden(true);

    _transcript = std::make_unique<Label>(_bubble->get());
    _transcript->setWidth(294);
    _transcript->setTextFont(&lv_font_misans_18);
    _transcript->setTextColor(lv_color_hex(0xF7F2F8));
    _transcript->setTextAlign(LV_TEXT_ALIGN_CENTER);
    _transcript->setLongMode(LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(_transcript->get(), 48);
    _transcript->setText("");
    _transcript->align(LV_ALIGN_CENTER, 0, 0);
    _transcript->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _dim = std::make_unique<Container>(_panel->get());
    _dim->setSize(kScreen, kScreen);
    _dim->setPos(0, 0);
    _dim->setRadius(0);
    _dim->setBgColor(lv_color_hex(0x000000));
    _dim->setBgOpa(LV_OPA_TRANSP);
    _dim->setBorderWidth(0);
    _dim->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _dim->removeFlag(LV_OBJ_FLAG_CLICKABLE);
    bindGesture(_dim->get());

    _catcher = std::make_unique<Container>(_panel->get());
    lv_obj_set_pos(_catcher->get(), 0, 286);
    _catcher->setSize(kScreen, 180);
    _catcher->setBgOpa(LV_OPA_TRANSP);
    _catcher->setBorderWidth(0);
    _catcher->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _catcher->addFlag(LV_OBJ_FLAG_CLICKABLE);
    bindGesture(_catcher->get());

    _sheet = std::make_unique<Container>(_panel->get());
    _sheet->setSize(kScreen, 460);
    lv_obj_set_pos(_sheet->get(), 0, kClosedY);
    _sheet->setRadius(42);
    _sheet->setBgColor(lv_color_hex(kSheet));
    _sheet->setBgOpa(LV_OPA_COVER);
    _sheet->setBorderWidth(0);
    _sheet->setPaddingAll(0);
    _sheet->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _sheet->addFlag(LV_OBJ_FLAG_CLICKABLE);
    bindGesture(_sheet->get());

    _handle = std::make_unique<Container>(_sheet->get());
    _handle->setSize(52, 5);
    _handle->align(LV_ALIGN_TOP_MID, 0, 14);
    _handle->setRadius(3);
    _handle->setBgColor(lv_color_hex(0xE4DEEA));
    _handle->setBgOpa(LV_OPA_50);
    _handle->setBorderWidth(0);
    _handle->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _hint = std::make_unique<Label>(_sheet->get());
    _hint->setText("上滑");
    _hint->setTextFont(&lv_font_misans_18);
    _hint->setTextColor(lv_color_hex(0xB7AFC2));
    _hint->align(LV_ALIGN_TOP_MID, 0, 28);
    _hint->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _sheet_title = std::make_unique<Label>(_sheet->get());
    _sheet_title->setText("应用");
    _sheet_title->setTextFont(&lv_font_misans_18);
    _sheet_title->setTextColor(lv_color_hex(kInk));
    _sheet_title->align(LV_ALIGN_TOP_MID, 0, 58);
    _sheet_title->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _grid = std::make_unique<Container>(_sheet->get());
    _grid->setSize(372, 268);
    _grid->align(LV_ALIGN_TOP_MID, 0, 96);
    _grid->setBgOpa(LV_OPA_TRANSP);
    _grid->setBorderWidth(0);
    _grid->setPaddingAll(0);
    _grid->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _grid->removeFlag(LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(_grid->get(), LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(_grid->get(), LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(_grid->get(), 6, LV_PART_MAIN);
    lv_obj_set_style_pad_column(_grid->get(), 0, LV_PART_MAIN);

    auto add_cell = [&](const char* name, int swatch, const void* icon, int app_id, bool web_cell) {
        const Swatch& tone = kSwatches[swatch % 6];
        auto cell          = std::make_unique<Container>(_grid->get());
        cell->setSize(116, 122);
        cell->setBgOpa(LV_OPA_TRANSP);
        cell->setBorderWidth(0);
        cell->setPaddingAll(0);
        cell->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
        cell->addFlag(LV_OBJ_FLAG_EVENT_BUBBLE);
        cell->onClick().connect([this, app_id, web_cell]() {
            if (_suppress_click || _drawer_t < 0.8f) {
                return;
            }
            if (web_cell) {
                _web_request.store(true, std::memory_order_relaxed);
                return;
            }
            _clicked_app_id.store(app_id, std::memory_order_relaxed);
        });

        auto badge = std::make_unique<Container>(cell->get());
        badge->setSize(76, 76);
        badge->align(LV_ALIGN_TOP_MID, 0, 0);
        badge->setRadius(38);
        badge->setBgColor(lv_color_hex(tone.bg));
        badge->setBgOpa(LV_OPA_COVER);
        badge->setBorderColor(lv_color_hex(tone.border));
        badge->setBorderWidth(1);
        badge->removeFlag(LV_OBJ_FLAG_CLICKABLE);
        badge->removeFlag(LV_OBJ_FLAG_SCROLLABLE);

        if (icon != nullptr) {
            auto img = std::make_unique<Image>(badge->get());
            img->setSrc(icon);
            img->align(LV_ALIGN_CENTER, 0, 0);
            img->removeFlag(LV_OBJ_FLAG_CLICKABLE);
            _icons.push_back(std::move(img));
        } else {
            auto symbol = std::make_unique<Label>(badge->get());
            symbol->setText(LV_SYMBOL_WIFI);
            symbol->setTextFont(&lv_font_montserrat_20);
            symbol->setTextColor(lv_color_hex(0x3A3530));
            symbol->align(LV_ALIGN_CENTER, 0, 0);
            symbol->removeFlag(LV_OBJ_FLAG_CLICKABLE);
            _names.push_back(std::move(symbol));
        }

        auto label = std::make_unique<Label>(cell->get());
        label->setText(name);
        label->setTextFont(&lv_font_misans_18);
        label->setTextColor(lv_color_hex(kInk));
        label->setWidth(108);
        label->setTextAlign(LV_TEXT_ALIGN_CENTER);
        label->align(LV_ALIGN_BOTTOM_MID, 0, 0);
        label->removeFlag(LV_OBJ_FLAG_CLICKABLE);

        _names.push_back(std::move(label));
        _badges.push_back(std::move(badge));
        _cells.push_back(std::move(cell));
    };

    for (const auto& props : appProps) {
        const std::string name(props.info.name);
        if (name.empty() || name == "Gemini.AI" || name == "Launcher" || props.info.icon == nullptr) {
            continue;
        }
        const std::string shown = friendlyName(name);
        add_cell(shown.c_str(), swatchForIcon(props.info.icon), props.info.icon, props.appID, false);
    }
    add_cell("配网", 0, nullptr, -1, true);

    _web_box = std::make_unique<Container>(_panel->get());
    _web_box->align(LV_ALIGN_CENTER, 0, 10);
    _web_box->setSize(340, 214);
    _web_box->setRadius(28);
    _web_box->setBgColor(lv_color_hex(0x221C2E));
    _web_box->setBgOpa(LV_OPA_COVER);
    _web_box->setBorderWidth(1);
    _web_box->setBorderColor(lv_color_hex(0x3C3550));
    _web_box->removeFlag(LV_OBJ_FLAG_SCROLLABLE);
    _web_box->setHidden(true);
    _web_box->addFlag(LV_OBJ_FLAG_CLICKABLE);
    _web_box->onClick().connect([this]() { _web_request.store(true, std::memory_order_relaxed); });

    _web_title = std::make_unique<Label>(_web_box->get());
    _web_title->setText("配网");
    _web_title->setTextFont(&lv_font_misans_18);
    _web_title->setTextColor(lv_color_hex(0xF0C9A4));
    _web_title->align(LV_ALIGN_TOP_MID, 0, 22);
    _web_title->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _web_info = std::make_unique<Label>(_web_box->get());
    _web_info->setWidth(300);
    _web_info->setTextFont(&lv_font_misans_18);
    _web_info->setTextColor(lv_color_hex(0xF4F0F6));
    _web_info->setTextAlign(LV_TEXT_ALIGN_CENTER);
    _web_info->setLongMode(LV_LABEL_LONG_MODE_WRAP);
    _web_info->setText("");
    _web_info->align(LV_ALIGN_CENTER, 0, 8);
    _web_info->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _web_hint = std::make_unique<Label>(_web_box->get());
    _web_hint->setText("轻点卡片退出");
    _web_hint->setTextFont(&lv_font_misans_18);
    _web_hint->setTextColor(lv_color_hex(0xB7AFC2));
    _web_hint->align(LV_ALIGN_BOTTOM_MID, 0, -18);
    _web_hint->removeFlag(LV_OBJ_FLAG_CLICKABLE);

    _sheet_y = kClosedY;
    applySheetY(kClosedY);
    refreshStatus();
    GetHAL().bootLogo.reset();
}

void MuseHomeView::pollInput()
{
    if (!_key_manager) {
        return;
    }
    const auto ev = _key_manager->update(true);
    if (ev != input::KeyEvent::None) {
        _pending_key = ev;
    }
}

bool MuseHomeView::hasPendingImmediateWork() const
{
    return _pending_key != input::KeyEvent::None || _clicked_app_id.load(std::memory_order_relaxed) >= 0 ||
           _web_request.load(std::memory_order_relaxed);
}

void MuseHomeView::update()
{
    const uint32_t now = GetHAL().millis();
    float dt           = 0.016f;
    if (_last_tick != 0 && now > _last_tick) {
        dt = static_cast<float>(now - _last_tick) / 1000.0f;
    }
    _last_tick = now;

    if (_pending_key != input::KeyEvent::None) {
        const auto ev = _pending_key;
        _pending_key  = input::KeyEvent::None;
        switch (ev) {
            case input::KeyEvent::GoHome:
                closeDrawer();
                break;
            case input::KeyEvent::GoNext:
                toggleDrawer();
                break;
            case input::KeyEvent::GoPrevious:
                if (_drawer_t > 0.2f) {
                    closeDrawer();
                } else {
                    _web_request.store(true, std::memory_order_relaxed);
                }
                break;
            default:
                break;
        }
    }

    if (_time_label) {
        const auto t      = GetHAL().getTimeHms();
        const int minute  = static_cast<int>(t.hour) * 60 + static_cast<int>(t.minute);
        if (minute != _last_minute) {
            _last_minute = minute;
            _time_label->setText(fmt::format("{:02d}:{:02d}", t.hour, t.minute).c_str());
        }
    }

    if (_transcript_on) {
        if (_mood == CompanionMood::Speaking || _mood == CompanionMood::Listening || _talking) {
            _transcript_ms = now;
        } else if (now - _transcript_ms >= 8000U) {
            _transcript_on = false;
            if (_bubble) {
                _bubble->setHidden(true);
            }
        }
    }

    refreshStatus();
    if (_avatar) {
        _avatar->setSignals(_mood, _talking, _rms, dt);
    }
}

int MuseHomeView::takeClickedApp()
{
    return _clicked_app_id.exchange(-1, std::memory_order_relaxed);
}

void MuseHomeView::setSession(CompanionMood mood, bool talking, float rms)
{
    _mood    = mood;
    _talking = talking;
    _rms     = std::clamp(rms, 0.0f, 1.0f);
}

void MuseHomeView::setTranscript(const std::string& userText, const std::string& modelText)
{
    if (_web_active) {
        return;
    }
    const bool model          = !modelText.empty();
    const std::string& next   = model ? modelText : userText;
    const bool is_user        = !model && !userText.empty();
    if (next == _transcript_text && is_user == _status_is_user) {
        return;
    }
    _transcript_text = next;
    _status_is_user  = is_user;
    _transcript_ms   = GetHAL().millis();
    _transcript_on   = !next.empty();
    if (_transcript) {
        _transcript->setText(next.c_str());
        _transcript->setTextColor(lv_color_hex(is_user ? 0xF0C29A : 0xF7F2F8));
    }
    if (_bubble) {
        _bubble->setHidden(!_transcript_on || _drawer_t > 0.08f);
    }
}

void MuseHomeView::setStatusDetail(const std::string& detail)
{
    _status_detail = detail;
}

void MuseHomeView::setWebOverlay(bool active, const std::string& info)
{
    const bool changed = active != _web_active;
    _web_active        = active;
    if (_web_box) {
        _web_box->setHidden(!active);
        if (active) {
            _web_box->moveForeground();
        }
    }
    if (_web_info && !info.empty()) {
        _web_info->setText(info.c_str());
    }
    if (_sheet) {
        _sheet->setHidden(active);
    }
    if (_catcher) {
        _catcher->setHidden(active);
    }
    if (_hint) {
        _hint->setHidden(active || _drawer_t > 0.22f);
    }
    if (changed && active) {
        _pattern_pressed.store(false, std::memory_order_relaxed);
        lv_anim_delete(this, MuseHomeView::sheetExec);
        applySheetY(kClosedY);
    }
    refreshTalkBlock();
    refreshStatus();
}

void MuseHomeView::refreshStatus()
{
    const char* text = "";
    if (!_web_active) {
        switch (_mood) {
            case CompanionMood::Disconnected:
                text = "等待连接";
                break;
            case CompanionMood::Connecting:
                text = "正在过来";
                break;
            case CompanionMood::Listening:
                text = _talking ? "在听你说" : "在听";
                break;
            case CompanionMood::Thinking:
                text = "想一想";
                break;
            case CompanionMood::Speaking:
                text = "";
                break;
            case CompanionMood::Error:
                text = _status_detail.empty() ? "需要再试一次" : _status_detail.c_str();
                break;
            case CompanionMood::Ready:
                text = "";
                break;
        }
    }
    if (_status_label) {
        _status_label->setText(text);
        _status_label->setHidden(text[0] == '\0');
    }
}

}  // namespace view
