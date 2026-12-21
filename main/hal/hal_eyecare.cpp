/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "utils/settings/settings.h"
#include <apps/common/audio/audio.h>
#include <mooncake_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const std::string_view _tag = "HAL-EyeCare";

static std::atomic<bool> _eye_care_enabled{false};
static std::atomic<int> _last_eye_reminder_minute{-1};
static uint32_t _last_eye_check_ms       = 0;

void Hal::setEyeCareReminder(bool enabled, bool saveToSettings)
{
    _eye_care_enabled = enabled;
    if (enabled) {
        auto time = getTimeHms();
        _last_eye_reminder_minute = (time.isValid() && time.minute % 10 == 0) ? time.minute : -1;
    } else {
        _last_eye_reminder_minute = -1;
    }

    if (saveToSettings) {
        Settings settings(std::string(Hal::SettingsNs), true);
        settings.SetBool("eye_care", enabled);
        mclog::tagInfo(_tag, "eye care reminder saved to settings: {}", enabled);
    }
}

bool Hal::getEyeCareReminder(bool loadFromSettings)
{
    if (loadFromSettings) {
        Settings settings(std::string(Hal::SettingsNs), false);
        _eye_care_enabled = settings.GetBool("eye_care", false);
        if (_eye_care_enabled) {
            auto time = getTimeHms();
            _last_eye_reminder_minute = (time.isValid() && time.minute % 10 == 0) ? time.minute : -1;
        } else {
            _last_eye_reminder_minute = -1;
        }
        mclog::tagInfo(_tag, "eye care reminder loaded from settings: {}", _eye_care_enabled.load());
    }
    return _eye_care_enabled;
}

void Hal::allowNextEyeCareReminder()
{
    _last_eye_reminder_minute = -1;
}

void Hal::markEyeCareReminderTriggered(uint8_t minute)
{
    _last_eye_reminder_minute = minute;
}

uint32_t Hal::secondsUntilNextEyeCareWakeup(bool earlyWakeForDeepSleep)
{
    if (!_eye_care_enabled) {
        return 0;
    }

    const auto time = getTimeHms();
    if (!time.isValid()) {
        return 0;
    }

    // Reminders fire at minute 0/10/20/30/40/50.
    int minutes_until = 10 - static_cast<int>(time.minute % 10);
    if (minutes_until == 10) {
        // Already on a boundary minute: if this minute hasn't dinged yet, wake right away;
        // otherwise wait until the next 10-minute boundary.
        if (_last_eye_reminder_minute != time.minute) {
            return 1;
        }
        minutes_until = 10;
    }

    int wake_sec = minutes_until * 60 - static_cast<int>(time.second);
    if (earlyWakeForDeepSleep) {
        // Wake a few seconds early so cold boot finishes before the ding minute.
        wake_sec -= 5;
    }
    if (wake_sec < 1) {
        return 1;
    }
    return static_cast<uint32_t>(wake_sec);
}

void Hal::eye_care_tick()
{
    if (!_eye_care_enabled) {
        return;
    }

    const uint32_t now               = millis();
    const uint32_t check_interval_ms = isScreenSleeping() ? 200U : 1000U;
    if (now - _last_eye_check_ms < check_interval_ms) {
        return;
    }
    _last_eye_check_ms = now;

    auto time = getTimeHms();
    if (!time.isValid()) {
        return;
    }
    if (time.minute % 10 == 0) {
        if (_last_eye_reminder_minute != time.minute) {
            _last_eye_reminder_minute = time.minute;
            mclog::tagInfo(_tag, "eye care reminder ding triggered at {:02d}:{:02d}", time.hour, time.minute);
            playEyeCareDing();
        }
    } else {
        _last_eye_reminder_minute = -1;
    }
}

void Hal::playEyeCareDing()
{
    mclog::tagInfo(_tag, "playing eye care reminder chime (ios bedtime style)");
    setSpeakerEnable(true);
    if (getSpeakerVolume() <= 0) {
        setSpeakerVolume(80, false);
    }
    audio::play_eye_care_chime();
}
