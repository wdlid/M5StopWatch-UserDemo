/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_gemini.h"
#include <assets/assets.h>
#include <hal/hal.h>
#include <mooncake_log.h>

using namespace mooncake;

AppGemini::AppGemini()
{
    setAppInfo().name = "Gemini.AI";
    setAppInfo().icon = (void*)&icon_gemini;
}

void AppGemini::onCreate()
{
    mclog::tagInfo(getAppInfo().name, "on create");
}

void AppGemini::onOpen()
{
    mclog::tagInfo(getAppInfo().name, "on open");

    _key_manager       = std::make_unique<input::KeyManager>();
    _client            = std::make_unique<gemini::GeminiLiveClient>();
    _web_server        = std::make_unique<gemini::GeminiConfigServer>();
    _is_talking_active = false;
    _talk_release_ms   = 0;

    // Ensure Wi-Fi is enabled (and resumed if suspended from a passive lift-wake) when opening Gemini Live
    if (!GetHAL().isWifiEnabled()) {
        GetHAL().setWifiEnabled(true, true);
    } else {
        GetHAL().wifi_on_screen_wake(true);
    }

    // Ensure speaker PA and global volume from system settings are applied
    GetHAL().setSpeakerEnable(true);
    GetHAL().setSpeakerVolume(GetHAL().getSpeakerVolume(true), false);

    {
        LvglLockGuard lock;
        _view = std::make_unique<view::GeminiView>();
        _view->init(lv_screen_active());

        _view->onExitWebConfigClicked = [this]() {
            if (_web_server && _web_server->isRunning()) {
                toggleWebConfig();
            }
        };
    }

    auto cfg = gemini::GeminiConfig::loadFromNvs();
    _client->start(cfg);
}

void AppGemini::toggleWebConfig()
{
    if (!_web_server || !_client) {
        return;
    }

    if (_web_server->isRunning()) {
        _web_server->stop();
        auto cfg = gemini::GeminiConfig::loadFromNvs();
        _client->start(cfg);
    } else {
        _client->stop();
        if (_web_server->start()) {
            LvglLockGuard lock;
            if (_view) {
                _view->setState(gemini::SessionState::Ready, false, true);
                _view->setStatusText("");
                _view->setTranscriptText(
                    "", "Wi-Fi: " + _web_server->ssid() + "\nOpen: " + _web_server->pageUrl());
            }
        }
    }
}

void AppGemini::onRunning()
{
    // Pause UI and input handling while screen is sleeping, keeping the app open so wake returns here
    if (GetHAL().isScreenSleeping()) {
        if (_is_talking_active) {
            _is_talking_active = false;
            _talk_release_ms   = 0;
            if (_client) {
                _client->setPttTalking(false);
            }
        }
        return;
    }

    // GoHome: KeyManager GoHome event (Hold Button A to return home)
    if (_key_manager && _key_manager->update() == input::KeyEvent::GoHome) {
        close();
        return;
    }

    // Button A click: Toggle Web Config AP mode (or Button B click if Web Config is already active)
    const bool web_active = _web_server && _web_server->isRunning();
    if ((GetHAL().btnA.wasClicked() || (web_active && GetHAL().btnB.wasClicked())) && !GetHAL().btnA.isHolding()) {
        toggleWebConfig();
        return;
    }

    // Hold Button B OR hold the center pattern to talk (with 120ms release debounce against touch jitter)
    if (_client && !web_active) {
        const bool btn_b_pressed = GetHAL().btnB.isPressed() && !GetHAL().btnA.isPressed();
        const bool pattern_held  = _view && _view->isPatternPressed();
        const bool should_talk   = btn_b_pressed || pattern_held;

        if (should_talk) {
            _talk_release_ms = 0;
            if (!_is_talking_active) {
                _is_talking_active = true;
                GetHAL().vibrate(25, 70);
                _client->setPttTalking(true);
            }
        } else {
            if (_is_talking_active) {
                const uint32_t now = GetHAL().millis();
                if (_talk_release_ms == 0) {
                    _talk_release_ms = now;
                } else if (now - _talk_release_ms >= 120) {
                    _is_talking_active = false;
                    _talk_release_ms   = 0;
                    GetHAL().vibrate(20, 60);
                    _client->setPttTalking(false);
                }
            }
        }
    }

    // If user saved config in Web UI, automatically reload and reconnect
    if (_web_server && _web_server->isRunning() && _web_server->consumeSavedFlag()) {
        _web_server->stop();
        auto cfg = gemini::GeminiConfig::loadFromNvs();
        _client->start(cfg);
    }

    LvglLockGuard lock;
    if (_view) {
        const bool web_active = _web_server && _web_server->isRunning();
        if (web_active) {
            _view->setState(gemini::SessionState::Ready, false, true);
            _view->setStatusText("");
            _view->setTranscriptText("", "Wi-Fi: " + _web_server->ssid() + "\n" + _web_server->pageUrl());
            _view->setAudioLevel(0.0f);
        } else if (_client) {
            auto st          = _client->getState();
            bool talking     = _client->isPttTalking();
            std::string stat = _client->getStatusText();
            std::string u_tx = _client->getUserTranscript();
            std::string m_tx = _client->getModelTranscript();

            _view->setState(st, talking, false);
            _view->setStatusText(stat);
            _view->setTranscriptText(u_tx, m_tx);
            _view->setAudioLevel(st == gemini::SessionState::Speaking ? GetHAL().audioGetCurrentRms() : 0.0f);
        }
        _view->update();
    }
}

void AppGemini::onClose()
{
    mclog::tagInfo(getAppInfo().name, "on close");

    if (_web_server) {
        _web_server->stop();
        _web_server.reset();
    }

    if (_client) {
        _client->stop();
        _client.reset();
    }

    _key_manager.reset();

    LvglLockGuard lock;
    _view.reset();
}
