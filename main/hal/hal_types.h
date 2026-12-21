/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
// Storage/time value types and pure (host-testable) helpers shared by the HAL
// and the app layer. Keep this header free of ESP-IDF/LVGL dependencies so it
// can be compiled by the host unit tests in test/.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>

struct AlarmStorageEntry {
    uint8_t hour     = 0;
    uint8_t minute   = 0;
    uint8_t enabled  = 0;
    uint8_t reserved = 0;

    bool isValid() const
    {
        return hour < 24 && minute < 60 && enabled <= 1;
    }
};

struct AlarmStorageSnapshot {
    static constexpr std::size_t maxAlarmCount = 16;

    uint8_t version                                     = 1;
    uint8_t count                                       = 0;
    uint16_t reserved                                   = 0;
    std::array<AlarmStorageEntry, maxAlarmCount> alarms = {};
};

inline constexpr uint8_t kAlarmStorageVersion = 1;

inline AlarmStorageSnapshot make_default_alarm_snapshot()
{
    AlarmStorageSnapshot snapshot;
    snapshot.version  = kAlarmStorageVersion;
    snapshot.count    = 0;
    snapshot.reserved = 0;
    snapshot.alarms.fill({});
    return snapshot;
}

// Drop entries from unsupported versions, over-capacity counts, and invalid
// entries. `changed` reports whether the sanitized snapshot differs from the
// source (used to decide whether NVS needs a repair write).
inline AlarmStorageSnapshot sanitize_alarm_snapshot(const AlarmStorageSnapshot& source, bool& changed)
{
    AlarmStorageSnapshot sanitized = make_default_alarm_snapshot();
    changed                        = false;

    if (source.version != kAlarmStorageVersion) {
        changed = true;
        return sanitized;
    }

    changed = source.reserved != 0;

    const std::size_t input_count = std::min<std::size_t>(source.count, AlarmStorageSnapshot::maxAlarmCount);
    changed                       = changed || input_count != source.count;

    for (std::size_t index = 0; index < input_count; ++index) {
        const auto& entry = source.alarms[index];
        if (!entry.isValid()) {
            changed = true;
            continue;
        }

        auto& out    = sanitized.alarms[sanitized.count++];
        out.hour     = entry.hour;
        out.minute   = entry.minute;
        out.enabled  = entry.enabled != 0 ? 1 : 0;
        out.reserved = 0;

        changed = changed || entry.reserved != 0;
    }

    return sanitized;
}

// Seconds until the next enabled alarm, given the current local time-of-day in
// seconds since midnight. Wakes 20s early so reboot + HAL init can finish
// before the alarm minute. Returns 0 when no valid enabled alarm exists.
inline uint32_t next_alarm_wakeup_seconds(const AlarmStorageSnapshot& snapshot, int now_tod_sec)
{
    uint32_t best_sec = 0;

    const std::size_t count = std::min<std::size_t>(snapshot.count, AlarmStorageSnapshot::maxAlarmCount);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& entry = snapshot.alarms[i];
        if (!entry.isValid() || entry.enabled == 0) {
            continue;
        }

        const int alarm_tod = static_cast<int>(entry.hour) * 3600 + static_cast<int>(entry.minute) * 60;
        int delta           = alarm_tod - now_tod_sec;
        if (delta <= 0) {
            delta += 24 * 3600;
        }

        const uint32_t wake_sec = static_cast<uint32_t>(std::max(delta - 20, 1));
        if (best_sec == 0 || wake_sec < best_sec) {
            best_sec = wake_sec;
        }
    }

    return best_sec;
}

// Days from 1970-01-01 to the given civil (Gregorian) date.
// Howard Hinnant's days_from_civil algorithm (public domain).
inline int64_t days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const int64_t era  = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);                         // [0, 399]
    const unsigned doy = (153u * (month + (month > 2 ? -3u : 9u)) + 2u) / 5u + day - 1u;  // [0, 365]
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;                        // [0, 146096]
    return era * 146097LL + static_cast<int64_t>(doe) - 719468LL;
}

// Interpret a broken-down time as UTC and return the corresponding time_t.
// Equivalent to timegm(), which is not provided by the newlib C library used
// by this firmware (CONFIG_LIBC_NEWLIB).
inline std::time_t tm_to_utc_time(const std::tm& tm_curr)
{
    const int64_t days = days_from_civil(tm_curr.tm_year + 1900, static_cast<unsigned>(tm_curr.tm_mon + 1),
                                         static_cast<unsigned>(tm_curr.tm_mday));
    return static_cast<std::time_t>(days * 86400LL + static_cast<int64_t>(tm_curr.tm_hour) * 3600 +
                                    static_cast<int64_t>(tm_curr.tm_min) * 60 + tm_curr.tm_sec);
}

struct TimeHms {
    uint8_t hour   = 0;
    uint8_t minute = 0;
    uint8_t second = 0;

    bool isValid() const
    {
        return hour < 24 && minute < 60 && second < 60;
    }
};

struct DateYmd {
    uint16_t year = 2026;
    uint8_t month = 1;
    uint8_t day   = 1;

    static bool isLeapYear(uint16_t year)
    {
        return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    }

    static uint8_t daysInMonth(uint16_t year, uint8_t month)
    {
        static constexpr uint8_t month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (month < 1 || month > 12) {
            return 0;
        }
        if (month == 2 && isLeapYear(year)) {
            return 29;
        }
        return month_days[month - 1];
    }

    bool isValid() const
    {
        const uint8_t max_day = daysInMonth(year, month);
        return year >= 2000 && year <= 2099 && max_day != 0 && day >= 1 && day <= max_day;
    }
};