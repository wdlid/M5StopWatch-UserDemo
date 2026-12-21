/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
// Host-test stub of the firmware HAL. Provides only what the units under test
// (currently model/stopwatch.cpp) need, with a controllable clock.
#pragma once
#include <cstdint>

class Hal {
public:
    uint32_t millis() const
    {
        return _now_ms;
    }

    void setStopwatchRunning(bool running)
    {
        _stopwatch_running = running;
    }

    bool stopwatchRunning() const
    {
        return _stopwatch_running;
    }

    void set_millis(uint32_t ms)
    {
        _now_ms = ms;
    }

private:
    uint32_t _now_ms        = 0;
    bool _stopwatch_running = false;
};

inline Hal& GetHAL()
{
    static Hal hal;
    return hal;
}