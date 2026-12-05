/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_launcher.h"
#include <apps/common/status_bar/status_bar.h>
#include <hal/hal.h>
#include <mooncake.h>
#include <mooncake_log.h>
#include <cstdint>

#if defined(ESP_PLATFORM)
#include <apps/app_gemini/gemini_client.h>
#include <apps/app_gemini/gemini_config_server.h>
#endif

using namespace mooncake;

struct AppLauncher::AiSession {
#if defined(ESP_PLATFORM)
    std::unique_ptr<gemini::GeminiLiveClient> client;
    std::unique_ptr<gemini::GeminiConfigServer> web;
    bool talking             = false;
    uint32_t talk_release_ms = 0;
#endif
};

namespace {

#if defined(ESP_PLATFORM)
view::CompanionMood moodFromSession(gemini::SessionState state)
{
    switch (state) {
        case gemini::SessionState::Connecting:
            return view::CompanionMood::Connecting;
        case gemini::SessionState::Ready:
            return view::CompanionMood::Ready;
        case gemini::SessionState::Listening:
            return view::CompanionMood::Listening;
        case gemini::SessionState::Thinking:
            return view::CompanionMood::Thinking;
        case gemini::SessionState::Speaking:
            return view::CompanionMood::Speaking;
        case gemini::SessionState::Error:
            return view::CompanionMood::Error;
        case gemini::SessionState::Disconnected:
        default:
            return view::CompanionMood::Disconnected;
    }
}
#endif

}  // namespace

AppLauncher::AppLauncher()  = default;
AppLauncher::~AppLauncher() = default;

void AppLauncher::onLauncherCreate()
{
    mclog::tagInfo(getAppInfo().name, "on create");
    open();
}

void AppLauncher::onLauncherOpen()
{
    mclog::tagInfo(getAppInfo().name, "on open");

    if (GetHAL().wokeFromDeepSleepStandby()) {
        _should_play_boot_sfx = false;
    }

    show_guide_page();

    {
        LvglLockGuard lock;
        create_launcher_view();
        view::create_status_bar(0xEDF4FF, 0x385179, true);
    }

    if (_should_play_boot_sfx) {
        _should_play_boot_sfx = false;
        GetHAL().playBootSfx();
    }

    _last_charge_check_tick = GetHAL().millis();
    _was_battery_charging   = GetHAL().isBatteryCharging();
    _is_first_open          = false;
    _demo_web               = false;
    _demo_held              = false;
    _demo_speak_until       = 0;

    _ai = std::make_unique<AiSession>();
#if defined(ESP_PLATFORM)
    if (!GetHAL().isWifiEnabled()) {
        GetHAL().setWifiEnabled(true, true);
    }
    GetHAL().setSpeakerEnable(true);
    GetHAL().setSpeakerVolume(GetHAL().getSpeakerVolume(true), false);
    _ai->client = std::make_unique<gemini::GeminiLiveClient>();
    _ai->web    = std::make_unique<gemini::GeminiConfigServer>();
    _ai->client->start(gemini::GeminiConfig::loadFromNvs());
#endif
}

void AppLauncher::toggle_web_config()
{
#if defined(ESP_PLATFORM)
    if (!_ai || !_ai->web || !_ai->client || !_view) {
        return;
    }

    if (_ai->web->isRunning()) {
        _ai->web->stop();
        _ai->client->start(gemini::GeminiConfig::loadFromNvs());
        LvglLockGuard lock;
        _view->setWebOverlay(false, "");
        return;
    }

    if (_ai->talking) {
        _ai->talking = false;
        _ai->talk_release_ms = 0;
        _ai->client->setPttTalking(false);
    }
    _ai->client->stop();
    if (_ai->web->start()) {
        LvglLockGuard lock;
        _view->setWebOverlay(true, "Wi-Fi: " + _ai->web->ssid() + "\n" + _ai->web->pageUrl());
    } else {
        _ai->client->start(gemini::GeminiConfig::loadFromNvs());
    }
#else
    _demo_web = !_demo_web;
    if (_view) {
        LvglLockGuard lock;
        _view->setWebOverlay(_demo_web, "Wi-Fi: Muse-Setup\nhttp://192.168.4.1");
    }
#endif
}

void AppLauncher::push_ai_state()
{
    if (!_view) {
        return;
    }

#if defined(ESP_PLATFORM)
    if (!_ai || !_ai->client) {
        _view->setSession(view::CompanionMood::Disconnected, false, 0.0f);
        return;
    }

    if (_ai->web && _ai->web->isRunning()) {
        return;
    }

    const auto state = _ai->client->getState();
    const bool talking = _ai->client->isPttTalking();
    float rms           = 0.0f;
    if (state == gemini::SessionState::Speaking) {
        rms = GetHAL().audioGetCurrentRms();
    }
    _view->setSession(moodFromSession(state), talking, rms);
    _view->setTranscript(_ai->client->getUserTranscript(), _ai->client->getModelTranscript());
    if (state == gemini::SessionState::Error) {
        _view->setStatusDetail(_ai->client->getStatusText());
    } else {
        _view->setStatusDetail("");
    }
#else
    const uint32_t now = GetHAL().millis();
    const bool pressed = _view->isPatternPressed();
    view::CompanionMood mood = view::CompanionMood::Ready;
    float rms                = 0.0f;
    bool talking             = false;
    if (_demo_web) {
        mood = view::CompanionMood::Ready;
    } else if (pressed) {
        _demo_held = true;
        mood       = view::CompanionMood::Listening;
        talking    = true;
    } else if (_demo_held) {
        _demo_held        = false;
        _demo_speak_until = now + 2600;
        mood              = view::CompanionMood::Speaking;
        rms               = 0.72f;
    } else if (now < _demo_speak_until) {
        mood = view::CompanionMood::Speaking;
        rms  = 0.62f;
    }
    _view->setSession(mood, talking, rms);
    if (mood == view::CompanionMood::Speaking) {
        _view->setTranscript("", "你好，我在。");
    } else if (mood == view::CompanionMood::Listening) {
        _view->setTranscript("……", "");
    }
#endif
}

void AppLauncher::onLauncherRunning()
{
    if (GetHAL().isScreenSleeping()) {
        GetHAL().updateButtonStates();
#if defined(ESP_PLATFORM)
        if (_ai && _ai->talking && _ai->client) {
            _ai->talking         = false;
            _ai->talk_release_ms = 0;
            _ai->client->setPttTalking(false);
        }
#endif
        return;
    }

    if (_view) {
        _view->pollInput();
    } else {
        GetHAL().updateButtonStates();
    }

    if (_view && _view->consumeWebConfigRequest()) {
        toggle_web_config();
    }

#if defined(ESP_PLATFORM)
    if (_ai && _ai->web && _ai->web->isRunning() && _ai->web->consumeSavedFlag()) {
        _ai->web->stop();
        if (_ai->client) {
            _ai->client->start(gemini::GeminiConfig::loadFromNvs());
        }
        if (_view) {
            LvglLockGuard lock;
            _view->setWebOverlay(false, "");
        }
    }

    const bool web_active = _ai && _ai->web && _ai->web->isRunning();
    if (_ai && _ai->client && _view && !web_active && !_view->blocksTalk()) {
        const bool btn_talk  = GetHAL().btnB.isHolding() && !GetHAL().btnA.isPressed();
        const bool should_talk = btn_talk || _view->isPatternPressed();
        if (should_talk) {
            _ai->talk_release_ms = 0;
            if (!_ai->talking) {
                _ai->talking = true;
                GetHAL().vibrate(25, 70);
                _ai->client->setPttTalking(true);
            }
        } else if (_ai->talking) {
            const uint32_t now = GetHAL().millis();
            if (_ai->talk_release_ms == 0) {
                _ai->talk_release_ms = now;
            } else if (now - _ai->talk_release_ms >= 120) {
                _ai->talking         = false;
                _ai->talk_release_ms = 0;
                GetHAL().vibrate(20, 60);
                _ai->client->setPttTalking(false);
            }
        }
    } else if (_ai && _ai->talking && _ai->client) {
        _ai->talking         = false;
        _ai->talk_release_ms = 0;
        _ai->client->setPttTalking(false);
    }
#endif

    if (_view && _view->consumeHaptic()) {
        GetHAL().vibrate(12, 28);
    }

    const uint32_t now       = GetHAL().millis();
    const bool immediate_req = (_view && _view->hasPendingImmediateWork()) || !view::is_status_bar_hidden();
    if (!immediate_req && (now - _last_ui_update_tick < 16)) {
        return;
    }
    _last_ui_update_tick = now;

    {
        LvglLockGuard lock;
        push_ai_state();
        if (_view) {
            _view->update();
        }
        view::update_status_bar();
    }

    if (_view) {
        const int app_id = _view->takeClickedApp();
        if (app_id >= 0) {
            mclog::tagInfo(getAppInfo().name, "open app {}", app_id);
            openApp(app_id);
        }
    }
}

void AppLauncher::onLauncherClose()
{
    mclog::tagInfo(getAppInfo().name, "on close");

#if defined(ESP_PLATFORM)
    if (_ai) {
        if (_ai->web) {
            _ai->web->stop();
        }
        if (_ai->client) {
            _ai->client->setPttTalking(false);
            _ai->client->stop();
        }
    }
#endif
    _ai.reset();

    LvglLockGuard lock;
    _pending_status_bar_create = false;
    _status_bar_create_tick    = 0;
    _last_charge_check_tick    = 0;
    _was_battery_charging      = false;
    _view.reset();
    view::destroy_status_bar();
}

void AppLauncher::onLauncherDestroy()
{
    mclog::tagInfo(getAppInfo().name, "on destroy");
}

void AppLauncher::create_launcher_view()
{
    _view = std::make_unique<view::MuseHomeView>();
    _view->init(getAppProps());
}

void AppLauncher::show_guide_page()
{
    if (!_is_first_open) {
        return;
    }

    if (GetHAL().wokeFromDeepSleepStandby()) {
        return;
    }

    if (!GetHAL().shouldShowGuide()) {
        return;
    }

    GetHAL().lvglLock();
    auto guide_page = std::make_unique<view::GuidePage>();
    GetHAL().lvglUnlock();

    _should_play_boot_sfx = false;
    GetHAL().playBootSfx();

    input::KeyManager key_manager;

    while (1) {
        GetHAL().feedTheDog();
        GetHAL().delay(50);

        key_manager.update();
        if (key_manager.getEvent() == input::KeyEvent::GoHome) {
            break;
        }
    }

    LvglLockGuard lock;
    guide_page.reset();
}
