/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "muse_avatar.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#endif

namespace {

constexpr int kW = 300;
constexpr int kH = 336;

constexpr uint32_t kSkin     = 0xF4C6A8;
constexpr uint32_t kSkinDeep = 0xE3A88C;
constexpr uint32_t kSkinHi   = 0xFFE1CC;
constexpr uint32_t kHair     = 0x2C2438;
constexpr uint32_t kHairHi   = 0x6A5C86;
constexpr uint32_t kShirt    = 0xC9C1DE;
constexpr uint32_t kLip      = 0xC85D66;
constexpr uint32_t kMouth    = 0x4E2432;
constexpr uint32_t kTongue   = 0xD4707C;
constexpr uint32_t kTeeth    = 0xF6F1EA;
constexpr uint32_t kSclera   = 0xFFF8F3;
constexpr uint32_t kIris     = 0xC9843A;
constexpr uint32_t kIrisHi   = 0xE8B86A;
constexpr uint32_t kPupil    = 0x1B1420;
constexpr uint32_t kLash     = 0x2A2032;
constexpr uint32_t kBrow     = 0x3C334C;
constexpr uint32_t kBlush    = 0xE8929A;
constexpr uint32_t kSocket   = 0xE7B298;

struct Viseme {
    float open;
    float wide;
    float round;
    float smile;
};

// AA, M, EE, OH, AA, FV, M, EE — a short speech cycle, eased between shapes.
constexpr Viseme kVisemes[] = {
    {0.90f, 0.78f, 0.22f, 0.16f}, {0.05f, 0.62f, 0.10f, 0.34f}, {0.34f, 1.12f, 0.04f, 0.48f},
    {0.70f, 0.46f, 0.96f, 0.10f}, {0.82f, 0.74f, 0.26f, 0.18f}, {0.18f, 0.90f, 0.12f, 0.26f},
    {0.06f, 0.56f, 0.14f, 0.28f}, {0.40f, 1.04f, 0.05f, 0.40f},
};

void* allocMem(std::size_t bytes)
{
#ifdef ESP_PLATFORM
    if (void* ptr = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        return ptr;
    }
#endif
    return std::malloc(bytes);
}

void freeMem(void* ptr)
{
    if (ptr == nullptr) {
        return;
    }
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    std::free(ptr);
#endif
}

uint16_t packRgb(uint32_t r8, uint32_t g8, uint32_t b8)
{
    const uint16_t r5 = static_cast<uint16_t>((r8 * 31U + 127U) / 255U);
    const uint16_t g6 = static_cast<uint16_t>((g8 * 63U + 127U) / 255U);
    const uint16_t b5 = static_cast<uint16_t>((b8 * 31U + 127U) / 255U);
    return static_cast<uint16_t>((r5 << 11) | (g6 << 5) | b5);
}

uint16_t packHex(uint32_t hex)
{
    return packRgb((hex >> 16) & 0xFFU, (hex >> 8) & 0xFFU, hex & 0xFFU);
}

uint16_t blend565(uint16_t dst, uint16_t src, uint8_t a)
{
    if (a >= 254) {
        return src;
    }
    if (a == 0) {
        return dst;
    }
    const uint32_t inv = 255U - a;
    const uint32_t dr  = (dst >> 11) & 31U;
    const uint32_t dg  = (dst >> 5) & 63U;
    const uint32_t db  = dst & 31U;
    const uint32_t sr  = (src >> 11) & 31U;
    const uint32_t sg  = (src >> 5) & 63U;
    const uint32_t sb  = src & 31U;
    const uint32_t r   = (sr * a + dr * inv + 127U) / 255U;
    const uint32_t g   = (sg * a + dg * inv + 127U) / 255U;
    const uint32_t b   = (sb * a + db * inv + 127U) / 255U;
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

void fillEllipse(uint16_t* dst, float cx, float cy, float rx, float ry, uint16_t color, uint8_t alpha)
{
    if (dst == nullptr || rx < 0.4f || ry < 0.4f || alpha == 0) {
        return;
    }

    const int y_min     = std::max(0, static_cast<int>(std::floor(cy - ry - 1.0f)));
    const int y_max     = std::min(kH - 1, static_cast<int>(std::ceil(cy + ry + 1.0f)));
    const bool opaque   = alpha == 255;
    const float inv_rx  = 1.0f / rx;
    const float inv_ry  = 1.0f / ry;
    const float aa_span = 1.35f;

    for (int y = y_min; y <= y_max; ++y) {
        const float ny  = ((static_cast<float>(y) + 0.5f) - cy) * inv_ry;
        const float ny2 = ny * ny;
        if (ny2 >= 1.0f) {
            continue;
        }
        const float hx      = rx * std::sqrt(1.0f - ny2);
        const int solid_l   = std::max(0, static_cast<int>(std::ceil(cx - hx + 1.05f)));
        const int solid_r   = std::min(kW - 1, static_cast<int>(std::floor(cx + hx - 1.05f)));
        const int edge_l    = std::max(0, static_cast<int>(std::floor(cx - hx - 1.2f)));
        const int edge_r    = std::min(kW - 1, static_cast<int>(std::ceil(cx + hx + 1.2f)));
        uint16_t* row       = dst + static_cast<std::size_t>(y) * kW;

        if (solid_l <= solid_r) {
            if (opaque) {
                for (int x = solid_l; x <= solid_r; ++x) {
                    row[x] = color;
                }
            } else {
                for (int x = solid_l; x <= solid_r; ++x) {
                    row[x] = blend565(row[x], color, alpha);
                }
            }
        }

        auto cover_edge = [&](int x) {
            const float dx   = (static_cast<float>(x) + 0.5f) - cx;
            const float ex   = dx * inv_rx;
            const float norm = std::sqrt(ex * ex + ny2);
            const float dist = (1.0f - norm) * std::min(rx, ry);
            const float cov  = std::clamp((dist + aa_span * 0.5f) / aa_span, 0.0f, 1.0f);
            if (cov <= 0.004f) {
                return;
            }
            const auto a = static_cast<uint8_t>(static_cast<float>(alpha) * cov + 0.5f);
            if (a == 0) {
                return;
            }
            row[x] = blend565(row[x], color, a);
        };

        const int left_end = std::min(edge_r, solid_l - 1);
        for (int x = edge_l; x <= left_end; ++x) {
            cover_edge(x);
        }
        const int right_begin = std::max(edge_l, solid_r + 1);
        for (int x = right_begin; x <= edge_r; ++x) {
            cover_edge(x);
        }
    }
}

void strokeQuad(uint16_t* dst, float x0, float y0, float cx, float cy, float x1, float y1, float radius,
                uint16_t color)
{
    constexpr int kSteps = 14;
    for (int i = 0; i <= kSteps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kSteps);
        const float u = 1.0f - t;
        const float x = u * u * x0 + 2.0f * u * t * cx + t * t * x1;
        const float y = u * u * y0 + 2.0f * u * t * cy + t * t * y1;
        fillEllipse(dst, x, y, radius, radius, color, 255);
    }
}

float approach(float cur, float target, float dt, float tau)
{
    if (tau <= 0.0001f) {
        return target;
    }
    const float k = 1.0f - std::exp(-dt / tau);
    return cur + (target - cur) * k;
}

}  // namespace

namespace view {

MuseAvatar::MuseAvatar()
{
    _rng = 0xA5C31u;
}

MuseAvatar::~MuseAvatar()
{
    if (_canvas != nullptr) {
        lv_obj_delete(_canvas);
        _canvas = nullptr;
    }
    freeMem(_pixels);
    _pixels = nullptr;
}

void MuseAvatar::mount(lv_obj_t* parent, int y_offset, uint32_t stage_hex)
{
    _bg565 = packHex(stage_hex);
    const std::size_t count = static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH);
    _pixels                 = static_cast<uint16_t*>(allocMem(count * sizeof(uint16_t)));
    if (_pixels == nullptr) {
        return;
    }
    std::fill(_pixels, _pixels + count, _bg565);

    _canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(_canvas, _pixels, kW, kH, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(_canvas, LV_ALIGN_CENTER, 0, y_offset);
    lv_obj_remove_flag(_canvas, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(_canvas, LV_OBJ_FLAG_CLICKABLE);
    redraw();
}

float MuseAvatar::rand01()
{
    _rng = _rng * 1664525u + 1013904223u;
    return static_cast<float>(_rng >> 8) * (1.0f / 16777216.0f);
}

void MuseAvatar::advanceBlink(float dt)
{
    _blink_age += dt;
    if (!_in_blink && _blink_age >= _next_blink) {
        _in_blink  = true;
        _blink_age = 0.0f;
    }
    if (!_in_blink) {
        _blink = 1.0f;
        return;
    }

    const float u = _blink_age / 0.15f;
    if (u >= 1.0f) {
        _in_blink  = false;
        _blink     = 1.0f;
        _blink_age = 0.0f;
        if (!_double_blink && rand01() < 0.22f) {
            _double_blink = true;
            _next_blink   = 0.18f;
        } else {
            _double_blink = false;
            _next_blink   = 2.6f + rand01() * 3.6f;
        }
        return;
    }

    const float t = (u < 0.42f) ? (u / 0.42f) : ((1.0f - u) / 0.58f);
    const float s = t * t * (3.0f - 2.0f * t);
    _blink        = 1.0f - s;
}

void MuseAvatar::setSignals(CompanionMood mood, bool talking, float rms, float dt_sec)
{
    if (_pixels == nullptr) {
        return;
    }
    _mood   = mood;
    _talking = talking;
    _rms    = rms;
    const float dt = std::clamp(dt_sec, 0.0f, 0.05f);
    integrate(dt);
    _since_draw += dt;
    if (_since_draw >= 0.032f) {
        redraw();
        _since_draw = 0.0f;
    }
}

void MuseAvatar::integrate(float dt)
{
    _time += dt;

    float energy = std::clamp(_rms, 0.0f, 1.0f);
    const bool speaking  = _mood == CompanionMood::Speaking;
    const bool thinking  = _mood == CompanionMood::Thinking;
    const bool error     = _mood == CompanionMood::Error;
    const bool linking   = _mood == CompanionMood::Connecting || _mood == CompanionMood::Disconnected;
    const bool listening = !speaking && !thinking && (_mood == CompanionMood::Listening || _talking);
    if (speaking) {
        const float live = 0.4f + 0.6f * std::fabs(std::sin(_time * 14.0f));
        energy           = std::max(energy, live);
    }
    _energy = approach(_energy, energy, dt, 0.055f);
    advanceBlink(dt);

    float look_x    = std::sin(_time * 0.62f) * 0.42f;
    float look_y    = std::sin(_time * 1.05f) * 0.2f;
    float brow_lift = 0.12f;
    float brow_pinch = 0.0f;
    float smile     = 0.72f;
    float open      = 0.07f;
    float wide      = 0.96f;
    float round     = 0.05f;
    float blush     = 0.52f;
    float lean      = std::sin(_time * 0.38f) * 0.26f;
    uint32_t glow   = 0xC47A86;

    if (listening) {
        look_x     = std::sin(_time * 1.4f) * 0.08f;
        look_y     = 0.16f;
        brow_lift  = 0.66f;
        smile      = 0.4f;
        open       = 0.24f;
        wide       = 0.84f;
        round      = 0.16f;
        blush      = 0.74f;
        lean       = 0.04f;
        glow       = 0xE0A15A;
    } else if (thinking) {
        look_x     = -0.58f;
        look_y     = -0.66f;
        brow_lift  = 0.18f;
        brow_pinch = 0.9f;
        smile      = 0.06f;
        open       = 0.2f;
        wide       = 0.46f;
        round      = 0.92f;
        blush      = 0.26f;
        lean       = -0.82f;
        glow       = 0x8A78D8;
    } else if (error) {
        look_x     = 0.0f;
        look_y     = 0.42f;
        brow_lift  = -0.18f;
        brow_pinch = 0.5f;
        smile      = -0.32f;
        open       = 0.05f;
        wide       = 0.72f;
        round      = 0.04f;
        blush      = 0.1f;
        lean       = 0.0f;
        glow       = 0xC45050;
    } else if (linking) {
        look_x *= 0.25f;
        look_y    = 0.28f;
        brow_lift = 0.0f;
        smile     = 0.3f;
        open      = 0.05f;
        blush     = 0.28f;
        glow      = 0x7E8CB8;
    }

    if (speaking) {
        look_x *= 0.3f;
        look_y    = 0.04f;
        brow_lift = 0.3f;
        blush     = 0.82f;
        lean *= 0.35f;
        glow = 0xE07060;
        _viseme_left -= dt;
        if (_viseme_left <= 0.0f) {
            _viseme      = (_viseme + 1) % static_cast<int>(sizeof(kVisemes) / sizeof(kVisemes[0]));
            _viseme_left = 0.085f + (1.0f - _energy) * 0.09f;
        }
        const Viseme& v = kVisemes[_viseme];
        const float amp = 0.38f + 0.62f * _energy;
        open            = v.open * amp;
        wide            = v.wide;
        round           = v.round;
        smile           = v.smile;
    }

    const bool calm = !speaking && !listening && !thinking && !error;
    if (calm) {
        _fidget -= dt;
        if (_fidget <= 0.0f) {
            _hop    = 1.0f;
            _fidget = 6.2f + rand01() * 4.8f;
        }
    }
    if (_hop > 0.0f) {
        _hop -= dt * 1.7f;
        if (_hop < 0.0f) {
            _hop = 0.0f;
        }
    }

    const float tau = speaking ? 0.055f : 0.18f;
    _look_x         = approach(_look_x, look_x, dt, 0.16f);
    _look_y         = approach(_look_y, look_y, dt, 0.16f);
    _brow_lift      = approach(_brow_lift, brow_lift, dt, 0.16f);
    _brow_pinch     = approach(_brow_pinch, brow_pinch, dt, 0.15f);
    _smile          = approach(_smile, smile, dt, tau);
    _open           = approach(_open, open, dt, tau);
    _wide           = approach(_wide, wide, dt, tau);
    _round          = approach(_round, round, dt, tau);
    _blush          = approach(_blush, blush, dt, 0.28f);
    _lean           = approach(_lean, lean, dt, 0.32f);
    _glow_r         = approach(_glow_r, static_cast<float>((glow >> 16) & 0xFFU), dt, 0.32f);
    _glow_g         = approach(_glow_g, static_cast<float>((glow >> 8) & 0xFFU), dt, 0.32f);
    _glow_b         = approach(_glow_b, static_cast<float>(glow & 0xFFU), dt, 0.32f);
}

void MuseAvatar::redraw()
{
    if (_pixels == nullptr) {
        return;
    }
    std::fill(_pixels, _pixels + static_cast<std::size_t>(kW) * kH, _bg565);

    const float hop = (_hop > 0.0f && _hop < 1.0f) ? std::sin(_hop * 3.14159265f) * 8.0f : 0.0f;
    const float bob = std::sin(_time * 1.55f) * 3.1f + hop;
    const float cx0 = static_cast<float>(kW) * 0.5f;
    const float head = 126.0f + bob;
    const float lean = _lean;

    auto px = [&](float x, float y) { return x + lean * (y - head) * 0.11f; };

    const uint16_t skin   = packHex(kSkin);
    const uint16_t skin_d = packHex(kSkinDeep);
    const uint16_t skin_h = packHex(kSkinHi);
    const uint16_t hair   = packHex(kHair);
    const uint16_t hair_h = packHex(kHairHi);
    const uint16_t shirt  = packHex(kShirt);
    const uint16_t lip    = packHex(kLip);
    const uint16_t cavity = packHex(kMouth);
    const uint16_t tongue = packHex(kTongue);
    const uint16_t teeth  = packHex(kTeeth);
    const uint16_t sclera = packHex(kSclera);
    const uint16_t iris   = packHex(kIris);
    const uint16_t iris_h = packHex(kIrisHi);
    const uint16_t pupil  = packHex(kPupil);
    const uint16_t lash   = packHex(kLash);
    const uint16_t brow   = packHex(kBrow);
    const uint16_t blush  = packHex(kBlush);
    const uint16_t socket = packHex(kSocket);
    const uint16_t glow =
        packRgb(static_cast<uint32_t>(_glow_r + 0.5f), static_cast<uint32_t>(_glow_g + 0.5f),
                static_cast<uint32_t>(_glow_b + 0.5f));

    const float pulse = 1.0f + 0.035f * std::sin(_time * 2.15f) +
                        (_mood == CompanionMood::Speaking ? 0.05f * _energy : 0.0f);
    const float gx    = px(cx0, head);
    fillEllipse(_pixels, gx, head + 8.0f, 112.0f * pulse, 118.0f * pulse, glow, 32);
    fillEllipse(_pixels, gx, head + 4.0f, 78.0f * pulse, 82.0f * pulse, glow, 38);

    const float body_y = 304.0f + bob * 0.4f;
    fillEllipse(_pixels, px(cx0, 328.0f), 328.0f, 56.0f, 8.0f, packHex(0x000000), 46);
    fillEllipse(_pixels, px(cx0, body_y), body_y, 88.0f, 50.0f, shirt, 255);
    fillEllipse(_pixels, px(cx0, head + 64.0f), head + 64.0f, 20.0f, 24.0f, skin, 255);

    fillEllipse(_pixels, px(cx0 - 62.0f, head + 6.0f), head + 6.0f, 12.0f, 16.0f, skin, 255);
    fillEllipse(_pixels, px(cx0 + 62.0f, head + 6.0f), head + 6.0f, 12.0f, 16.0f, skin, 255);
    fillEllipse(_pixels, px(cx0 - 66.0f, head + 8.0f), head + 8.0f, 5.0f, 8.0f, skin_d, 160);
    fillEllipse(_pixels, px(cx0 + 66.0f, head + 8.0f), head + 8.0f, 5.0f, 8.0f, skin_d, 160);

    fillEllipse(_pixels, px(cx0, head - 8.0f), head - 8.0f, 86.0f, 92.0f, hair, 255);
    fillEllipse(_pixels, px(cx0, head + 8.0f), head + 8.0f, 66.0f, 73.0f, skin, 255);
    fillEllipse(_pixels, px(cx0, head + 46.0f), head + 46.0f, 46.0f, 22.0f, skin_d, 54);
    fillEllipse(_pixels, px(cx0 - 18.0f, head - 30.0f), head - 30.0f, 24.0f, 14.0f, skin_h, 78);

    fillEllipse(_pixels, px(cx0 - 58.0f, head + 30.0f), head + 30.0f, 16.0f, 46.0f, hair, 255);
    fillEllipse(_pixels, px(cx0 + 58.0f, head + 30.0f), head + 30.0f, 16.0f, 46.0f, hair, 255);
    fillEllipse(_pixels, px(cx0, head - 52.0f), head - 52.0f, 64.0f, 24.0f, hair, 255);
    fillEllipse(_pixels, px(cx0 - 22.0f, head - 68.0f), head - 68.0f, 26.0f, 12.0f, hair_h, 110);

    const uint8_t blush_a = static_cast<uint8_t>(std::clamp(_blush, 0.0f, 1.0f) * 150.0f);
    fillEllipse(_pixels, px(cx0 - 34.0f, head + 16.0f), head + 16.0f, 16.0f, 9.0f, blush, blush_a);
    fillEllipse(_pixels, px(cx0 + 34.0f, head + 16.0f), head + 16.0f, 16.0f, 9.0f, blush, blush_a);
    fillEllipse(_pixels, px(cx0 - 3.5f, head + 16.0f), head + 16.0f, 1.7f, 1.7f, skin_d, 190);
    fillEllipse(_pixels, px(cx0 + 3.5f, head + 16.0f), head + 16.0f, 1.7f, 1.7f, skin_d, 190);

    const bool listening = _mood == CompanionMood::Listening || _talking;
    const bool thinking  = _mood == CompanionMood::Thinking;
    float eye_scale      = 1.0f;
    if (listening) {
        eye_scale = 1.1f;
    } else if (thinking) {
        eye_scale = 0.9f;
    }
    const float eye_open = std::max(0.045f, _blink) * (thinking ? 0.88f : 1.0f);

    auto draw_eye = [&](float ex, float ey) {
        const float rx = 15.6f;
        const float ry = 17.4f * eye_scale * eye_open;
        const float ix = ex + _look_x * 4.0f;
        const float iy = ey + _look_y * 3.4f;
        fillEllipse(_pixels, ex, ey, rx + 1.8f, ry + 1.4f, socket, 255);
        fillEllipse(_pixels, ex, ey, rx, ry, sclera, 255);
        if (eye_open > 0.22f) {
            const float iry = 7.5f * std::max(0.45f, eye_open);
            fillEllipse(_pixels, ix, iy, 7.3f, iry, iris, 255);
            fillEllipse(_pixels, ix, iy + 0.6f, 4.2f, iry * 0.62f, iris_h, 210);
            fillEllipse(_pixels, ix + _look_x * 0.5f, iy + _look_y * 0.35f, 3.5f, 3.7f * std::max(0.5f, eye_open),
                        pupil, 255);
            fillEllipse(_pixels, ix - 2.5f, iy - 2.8f, 2.15f, 2.15f, packHex(0xFFFFFF), 235);
        }
        fillEllipse(_pixels, ex, ey - ry * 0.78f, rx * 0.92f, 2.5f, lash, 255);
    };

    const float eye_y = head - 4.0f;
    draw_eye(px(cx0 - 26.0f, eye_y), eye_y);
    draw_eye(px(cx0 + 26.0f, eye_y), eye_y);

    const float lift  = _brow_lift * 7.0f;
    const float pinch = _brow_pinch * 5.0f;
    const float brow_y = head - 26.0f - lift;
    strokeQuad(_pixels, px(cx0 - 42.0f, brow_y + 3.0f), brow_y + 3.0f, px(cx0 - 28.0f, brow_y - 4.0f), brow_y - 4.0f,
               px(cx0 - 14.0f + pinch * 0.35f, brow_y + pinch), brow_y + pinch, 2.35f, brow);
    strokeQuad(_pixels, px(cx0 + 42.0f, brow_y + 3.0f), brow_y + 3.0f, px(cx0 + 28.0f, brow_y - 4.0f), brow_y - 4.0f,
               px(cx0 + 14.0f - pinch * 0.35f, brow_y + pinch), brow_y + pinch, 2.35f, brow);

    const float speaking_jaw =
        (_mood == CompanionMood::Speaking) ? std::sin(_time * 17.0f) * 0.7f * _energy : 0.0f;
    const float mouth_y = head + 34.0f + speaking_jaw;
    const float hw      = 16.0f * _wide * (1.0f - 0.28f * _round);
    const float oh      = 2.4f + 18.0f * std::max(0.0f, _open);
    const float y_corner = mouth_y + 1.2f - _smile * 7.2f;
    const float y_upper  = mouth_y - 2.0f - _smile * 1.6f;
    const float y_lower  = mouth_y + 2.2f + oh * 0.92f;
    const float mx       = px(cx0, mouth_y);

    if (_open > 0.12f) {
        fillEllipse(_pixels, mx, mouth_y + oh * 0.12f, hw * 0.84f, oh * 0.9f, cavity, 255);
        if (_round > 0.5f) {
            fillEllipse(_pixels, mx, mouth_y + oh * 0.22f, hw * 0.46f, oh * 0.4f, tongue, 255);
        } else if (_open > 0.38f) {
            fillEllipse(_pixels, mx, mouth_y - oh * 0.26f, hw * 0.6f, std::max(2.1f, oh * 0.22f), teeth, 255);
            fillEllipse(_pixels, mx, mouth_y + oh * 0.3f, hw * 0.48f, oh * 0.32f, tongue, 220);
        }
    }
    fillEllipse(_pixels, mx, mouth_y + oh * 0.5f + 1.5f, hw * 0.74f, 3.5f + oh * 0.12f, lip, 255);
    const float x0 = mx - hw;
    const float x1 = mx + hw;
    strokeQuad(_pixels, x0, y_corner, mx, y_upper, x1, y_corner, 2.5f, lip);
    strokeQuad(_pixels, x0, y_corner, mx, y_lower, x1, y_corner, 3.0f, lip);

    if (_canvas != nullptr) {
        lv_obj_invalidate(_canvas);
    }
}

}  // namespace view
