/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "muse_home.h"
#include <lvgl.h>
#include <cstdint>

namespace view {

/**
 * Original illustrated companion (not a likeness of any commercial avatar).
 * A bust drawn into an RGB565 canvas: blink, breath, lean, and mouth shapes
 * that ease between rest / listen / think / speech visemes.
 */
class MuseAvatar {
public:
    MuseAvatar();
    ~MuseAvatar();

    void mount(lv_obj_t* parent, int y_offset, uint32_t stage_hex);
    void setSignals(CompanionMood mood, bool talking, float rms, float dt_sec);
    bool ready() const
    {
        return _pixels != nullptr;
    }

private:
    void integrate(float dt);
    void advanceBlink(float dt);
    void redraw();
    float rand01();

    lv_obj_t* _canvas = nullptr;
    uint16_t* _pixels = nullptr;
    uint16_t _bg565   = 0;
    uint32_t _rng     = 1;

    float _time       = 0.0f;
    float _since_draw = 0.0f;
    float _rms        = 0.0f;
    float _energy     = 0.0f;
    float _blink      = 1.0f;
    float _blink_age  = 0.0f;
    float _next_blink = 1.4f;
    bool _in_blink    = false;
    bool _double_blink = false;

    float _look_x    = 0.0f;
    float _look_y    = 0.0f;
    float _lean      = 0.0f;
    float _brow_lift = 0.1f;
    float _brow_pinch = 0.0f;
    float _open      = 0.07f;
    float _wide      = 0.96f;
    float _round     = 0.06f;
    float _smile     = 0.72f;
    float _blush     = 0.5f;
    float _glow_r    = 196.0f;
    float _glow_g    = 122.0f;
    float _glow_b    = 134.0f;
    float _hop       = 0.0f;
    float _fidget    = 2.0f;
    int _viseme      = 0;
    float _viseme_left = 0.0f;

    CompanionMood _mood = CompanionMood::Ready;
    bool _talking       = false;
};

}  // namespace view
