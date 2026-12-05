/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <apps/common/key_manager/key_manager.h>
#include <mooncake.h>
#include <smooth_ui_toolkit.hpp>
#include <uitk/short_namespace.hpp>
#include <smooth_lvgl.hpp>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace view {

enum class CompanionMood {
    Disconnected = 0,
    Connecting,
    Ready,
    Listening,
    Thinking,
    Speaking,
    Error,
};

/**
 * AI-first home.
 * The companion fills the watch. Apps stay in a bottom sheet (hidden until
 * the wearer slides up, or taps the side key). Hold the face to talk.
 */
class MuseHomeView {
public:
    MuseHomeView();
    ~MuseHomeView();

    void init(std::vector<mooncake::AppProps_t> appProps);
    void pollInput();
    bool hasPendingImmediateWork() const;
    void update();
    // App id chosen in the drawer, or -1. Safe to call outside the LVGL lock.
    int takeClickedApp();

    void setSession(CompanionMood mood, bool talking, float rms);
    void setTranscript(const std::string& userText, const std::string& modelText);
    void setStatusDetail(const std::string& detail);
    void setWebOverlay(bool active, const std::string& info);

    bool isPatternPressed() const
    {
        return _pattern_pressed.load(std::memory_order_relaxed);
    }
    bool blocksTalk() const
    {
        return _block_talk.load(std::memory_order_relaxed);
    }
    bool consumeWebConfigRequest()
    {
        return _web_request.exchange(false, std::memory_order_relaxed);
    }
    bool consumeHaptic()
    {
        return _want_haptic.exchange(false, std::memory_order_relaxed);
    }

private:
    static void sheetExec(void* var, int32_t value);

    void applySheetY(int y);
    void snapSheet(int target_y);
    void toggleDrawer();
    void closeDrawer();
    void handleGesture(lv_event_t* e);
    void refreshStatus();
    void refreshTalkBlock();
    void bindGesture(lv_obj_t* obj);

    std::unique_ptr<uitk::lvgl_cpp::Container> _panel;
    std::unique_ptr<uitk::lvgl_cpp::Container> _pattern;
    std::unique_ptr<uitk::lvgl_cpp::Label> _time_label;
    std::unique_ptr<uitk::lvgl_cpp::Label> _status_label;
    std::unique_ptr<uitk::lvgl_cpp::Container> _bubble;
    std::unique_ptr<uitk::lvgl_cpp::Label> _transcript;
    std::unique_ptr<uitk::lvgl_cpp::Container> _dim;
    std::unique_ptr<uitk::lvgl_cpp::Container> _catcher;
    std::unique_ptr<uitk::lvgl_cpp::Container> _sheet;
    std::unique_ptr<uitk::lvgl_cpp::Container> _handle;
    std::unique_ptr<uitk::lvgl_cpp::Label> _hint;
    std::unique_ptr<uitk::lvgl_cpp::Label> _sheet_title;
    std::unique_ptr<uitk::lvgl_cpp::Container> _grid;
    std::unique_ptr<uitk::lvgl_cpp::Container> _web_box;
    std::unique_ptr<uitk::lvgl_cpp::Label> _web_title;
    std::unique_ptr<uitk::lvgl_cpp::Label> _web_info;
    std::unique_ptr<uitk::lvgl_cpp::Label> _web_hint;

    std::vector<std::unique_ptr<uitk::lvgl_cpp::Container>> _cells;
    std::vector<std::unique_ptr<uitk::lvgl_cpp::Container>> _badges;
    std::vector<std::unique_ptr<uitk::lvgl_cpp::Image>> _icons;
    std::vector<std::unique_ptr<uitk::lvgl_cpp::Label>> _names;

    std::unique_ptr<input::KeyManager> _key_manager;
    std::unique_ptr<class MuseAvatar> _avatar;

    input::KeyEvent _pending_key = input::KeyEvent::None;
    std::atomic<int> _clicked_app_id{-1};
    std::atomic<bool> _pattern_pressed{false};
    std::atomic<bool> _block_talk{false};
    std::atomic<bool> _web_request{false};
    std::atomic<bool> _want_haptic{false};

    CompanionMood _mood = CompanionMood::Connecting;
    bool _talking       = false;
    float _rms          = 0.0f;
    bool _web_active    = false;
    bool _transcript_on = false;
    bool _status_is_user = false;
    std::string _transcript_text;
    std::string _status_detail;
    uint32_t _transcript_ms = 0;
    uint32_t _last_tick     = 0;
    int _last_minute        = -1;

    int _sheet_y   = 408;
    float _drawer_t = 0.0f;
    bool _gesture   = false;
    bool _gest_moved = false;
    bool _suppress_click = false;
    int _gest_x0    = 0;
    int _gest_y0    = 0;
    int _gest_y1    = 0;
    int _gest_sheet0 = 0;
    int _vel_y      = 0;
};

}  // namespace view
