/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "utils/settings/settings.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mooncake_log.h>
#include <driver/i2s_std.h>
#include <esp_dsp.h>
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mutex>

static const std::string_view _tag = "HAL-Audio";

#define I2S_PORT         I2S_NUM_0
#define I2S_MCLK_PIN     (gpio_num_t)18
#define I2S_BCLK_PIN     (gpio_num_t)17
#define I2S_DADC_IN_PIN  (gpio_num_t)16
#define I2S_LRCK_PIN     (gpio_num_t)15
#define I2S_DDAC_OUT_PIN (gpio_num_t)21

static class AudioCodec {
public:
    static constexpr int sample_rate       = 44100;
    static constexpr int spectrum_fft_size = 512;
    static constexpr int spectrum_hop_size = 256;
    // PSRAM streaming ring buffer capacity in samples (~25 seconds at 44.1kHz = 1,102,500 samples)
    static constexpr std::size_t stream_ring_capacity = 1102500;

    void init(i2c_master_bus_handle_t i2c_bus)
    {
        _silence_buffer.resize(sample_rate * 0.1);
        _silence_buffer.assign(_silence_buffer.size(), 0);

        _stream_ring = static_cast<int16_t*>(
            heap_caps_malloc(stream_ring_capacity * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (_stream_ring == nullptr) {
            static constexpr std::size_t fallback_capacity = 441000;  // ~10 seconds
            _stream_ring = static_cast<int16_t*>(
                heap_caps_malloc(fallback_capacity * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (_stream_ring != nullptr) {
                _stream_capacity = fallback_capacity;
            } else {
                _stream_ring     = static_cast<int16_t*>(malloc(32768 * sizeof(int16_t)));
                _stream_capacity = _stream_ring ? 32768 : 0;
            }
        } else {
            _stream_capacity = stream_ring_capacity;
        }

        _spectrum_init();
        xTaskCreate([](void* obj) { static_cast<AudioCodec*>(obj)->_task_entry(); }, "audio_task", 6 * 1024, this, 10,
                    &_task_handle);

        _i2s_init();

        audio_codec_i2s_cfg_t i2s_cfg = {
            .rx_handle = _rx_handle,
            .tx_handle = _tx_handle,
        };
        _data_if = audio_codec_new_i2s_data(&i2s_cfg);

        audio_codec_i2c_cfg_t i2c_cfg = {.addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = i2c_bus};
        _ctrl_if                      = audio_codec_new_i2c_ctrl(&i2c_cfg);

        _gpio_if = audio_codec_new_gpio();

        _es8311_cfg = {
            .ctrl_if     = _ctrl_if,
            .gpio_if     = _gpio_if,
            .codec_mode  = ESP_CODEC_DEV_WORK_MODE_BOTH,
            .pa_pin      = GPIO_NUM_NC,
            .pa_reverted = false,
            .use_mclk    = true,
            // Explicitly set equal DAC/PA reference voltage so esp_codec_dev computes hw_gain = 0 dB.
            // Leaving hw_gain zero-initialized defaults to 3.3V/5.0V = -3.61 dB, which shifts DAC_REG32
            // UP by +3.6 dB (0xC0..0xC6 = +0.5..+3.5 dB digital boost inside ES8311), clipping loud speech peaks.
            .hw_gain     = {.pa_voltage = 3.3f, .codec_dac_voltage = 3.3f, .pa_gain = 0.0f},
        };
        _codec_if = es8311_codec_new(&_es8311_cfg);

        esp_codec_dev_cfg_t dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
            .codec_if = _codec_if,
            .data_if  = _data_if,
        };
        _codec_dev = esp_codec_dev_new(&dev_cfg);

        esp_codec_dev_set_in_gain(_codec_dev, 32.0);
        _current_in_gain = 32.0f;

        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel         = 1,
            .sample_rate     = sample_rate,
        };
        esp_codec_dev_open(_codec_dev, &fs);

        // Calibrated psychoacoustic volume curve (with hw_gain = 0 dB so 0 dB maps to ES8311 0xBF = true 0 dB):
        // Guarantees ES8311 DAC_REG32 never applies positive digital boost (>0 dB) that clips high-pitched peaks.
        static esp_codec_dev_vol_map_t vol_map[] = {
            {.vol = 0,   .db_value = -50.0f},
            {.vol = 20,  .db_value = -26.0f},
            {.vol = 40,  .db_value = -15.0f},
            {.vol = 60,  .db_value = -8.0f},
            {.vol = 80,  .db_value = -2.5f},
            {.vol = 100, .db_value = 0.0f},
        };
        esp_codec_dev_vol_curve_t vol_curve = {
            .vol_map = vol_map,
            .count   = sizeof(vol_map) / sizeof(vol_map[0]),
        };
        esp_codec_dev_set_vol_curve(_codec_dev, &vol_curve);
    }

    void updateSpectrum()
    {
        if (_spectrum_available == false) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(_play_mutex);
            if (_is_playing || _stream_count > 0 || _stream_prebuffering || _stream_active) {
                return;
            }
        }

        if (_read_spectrum_hop() == false) {
            return;
        }

        if (_spectrum_samples_ready < spectrum_fft_size) {
            return;
        }

        std::lock_guard<std::mutex> lock(_spectrum_frame_mutex);
        _process_spectrum_frame(_audio_spectrum_frame);
    }

    void feedSpectrum(const int16_t* pcm, std::size_t count)
    {
        if (!_spectrum_available || count == 0 || pcm == nullptr) {
            return;
        }
        std::size_t n = std::min<std::size_t>(count, spectrum_fft_size);
        std::move(_spectrum_time_domain.begin() + n, _spectrum_time_domain.end(), _spectrum_time_domain.begin());
        const std::size_t src_offset = count >= spectrum_fft_size ? (count - n) : 0;
        for (std::size_t i = 0; i < n; ++i) {
            _spectrum_time_domain[spectrum_fft_size - n + i] =
                static_cast<float>(pcm[src_offset + i]) / 32768.0f;
        }
        _spectrum_samples_ready = spectrum_fft_size;
        std::lock_guard<std::mutex> lock(_spectrum_frame_mutex);
        _process_spectrum_frame(_audio_spectrum_frame);
    }

    Hal::AudioSpectrumFrame getSpectrum()
    {
        std::lock_guard<std::mutex> lock(_spectrum_frame_mutex);
        return _audio_spectrum_frame;
    }

    void setVolume(int volume)
    {
        std::lock_guard<std::mutex> lock(_ctrl_mutex);
        esp_codec_dev_set_out_vol(_codec_dev, volume);
    }

    int getVolume()
    {
        std::lock_guard<std::mutex> lock(_ctrl_mutex);
        int volume = 0;
        esp_codec_dev_get_out_vol(_codec_dev, &volume);
        return volume;
    }

    void setMicGain(float gain)
    {
        std::lock_guard<std::mutex> lock(_ctrl_mutex);
        if (std::fabs(_current_in_gain - gain) > 0.1f) {
            esp_codec_dev_set_in_gain(_codec_dev, gain);
            _current_in_gain = gain;
        }
    }

    void setOutputMute(bool mute)
    {
        std::lock_guard<std::mutex> lock(_ctrl_mutex);
        if (_out_muted.load() != mute) {
            _out_muted.store(mute);
            esp_codec_dev_set_out_mute(_codec_dev, mute);
        }
    }

    void suspendBusClocks()
    {
        std::lock_guard<std::mutex> rx_lock(_rx_mutex);
        std::lock_guard<std::mutex> ctrl_lock(_ctrl_mutex);
        if (_i2s_suspended) {
            return;
        }
        if (_tx_handle != NULL) {
            i2s_channel_disable(_tx_handle);
        }
        if (_rx_handle != NULL) {
            i2s_channel_disable(_rx_handle);
        }
        _i2s_suspended = true;
    }

    void resumeBusClocks(bool reinitCodecRegisters)
    {
        bool did_resume = false;
        {
            std::lock_guard<std::mutex> rx_lock(_rx_mutex);
            std::lock_guard<std::mutex> ctrl_lock(_ctrl_mutex);
            if (_i2s_suspended) {
                if (_tx_handle != NULL) {
                    i2s_channel_enable(_tx_handle);
                }
                if (_rx_handle != NULL) {
                    i2s_channel_enable(_rx_handle);
                }
                _i2s_suspended = false;
                did_resume     = true;
            }
        }

        if (did_resume && reinitCodecRegisters && _codec_dev != NULL) {
            std::lock_guard<std::mutex> ctrl_lock(_ctrl_mutex);
            esp_codec_dev_close(_codec_dev);
            // Soft-standby cuts AU_EN power to ES8311, wiping registers written only in open().
            // Re-run codec close/open so analog bias, DAC output enable, and reference regs are restored.
            if (_codec_if != NULL) {
                if (_codec_if->close) {
                    _codec_if->close(_codec_if);
                }
                if (_codec_if->open) {
                    _codec_if->open(_codec_if, &_es8311_cfg, sizeof(_es8311_cfg));
                }
            }
            esp_codec_dev_sample_info_t fs = {
                .bits_per_sample = 16,
                .channel         = 1,
                .sample_rate     = sample_rate,
            };
            esp_codec_dev_open(_codec_dev, &fs);
            esp_codec_dev_set_out_mute(_codec_dev, false);
            _out_muted.store(false);
        }
    }

    bool isSuspended()
    {
        std::lock_guard<std::mutex> ctrl_lock(_ctrl_mutex);
        return _i2s_suspended;
    }

    bool isPlaying()
    {
        std::lock_guard<std::mutex> lock(_play_mutex);
        return _is_playing || _stream_count > 0 || _stream_prebuffering;
    }

    float getCurrentRms() const
    {
        return _current_rms.load(std::memory_order_relaxed);
    }

    void play(std::vector<int16_t>& data, bool async)
    {
        resumeBusClocks(false);
        if (_out_muted) {
            setOutputMute(false);
        }
        if (async) {
            {
                std::lock_guard<std::mutex> lock(_play_mutex);
                // Ignore UI click/tone sound effects while AI voice stream is active or buffered
                if (!data.empty() && (_stream_count > 0 || _stream_active || _stream_prebuffering)) {
                    return;
                }
                _audio_data = data;
                _is_playing = true;
            }
            xTaskNotifyGive(_task_handle);
        } else {
            {
                std::lock_guard<std::mutex> lock(_play_mutex);
                if (_is_playing || _stream_count > 0 || _stream_active || _stream_prebuffering) {
                    mclog::tagWarn(_tag, "audio is playing");
                    return;
                }
            }
            _write(data);
        }
    }

    // Prebuffer & jitter thresholds for streaming voice playback:
    // Start playback once ~420ms of audio is buffered (or after a generous 900ms fallback timeout, or immediately
    // on short replies when endStreamTurn() is signaled). This absorbs Gemini's slower initial TTFB / bursty
    // first few chunks so the opening words never stutter or rebuffer mid-syllable.
    static constexpr std::size_t stream_prebuffer_samples = static_cast<std::size_t>(sample_rate * 0.42f);
    static constexpr uint32_t stream_prebuffer_timeout_ms = 900;
    static constexpr std::size_t stream_rebuffer_samples  = static_cast<std::size_t>(sample_rate * 0.24f);

    void pushStreamPcm(const int16_t* samples, std::size_t count, int srcRate)
    {
        if (samples == nullptr || count == 0 || _stream_ring == nullptr || _stream_capacity == 0) {
            return;
        }
        const int spk_vol = GetHAL().getSpeakerVolume();
        if (spk_vol <= 0) {
            return;
        }
        if (GetHAL().isScreenSleeping()) {
            GetHAL().setSpeakerEnable(true);
        }
        resumeBusClocks(false);

        if (_out_muted) {
            setOutputMute(false);
        }

        // Resample from srcRate (e.g. 24000 Hz) to hardware sample_rate (44100 Hz) using stateful 4-point
        // Catmull-Rom cubic interpolation + micro-speaker conditioning chain:
        //   1) 160 Hz 2nd-order Butterworth HPF (removes sub-bass cone excursion & DC offset)
        //   2) 3000 Hz -3.0 dB high-shelf (tames watch micro-speaker 3-6 kHz harshness/resonance)
        //   3) 7500 Hz 2nd-order Butterworth LPF (anti-imaging + suppresses >8 kHz metallic sibilance)
        //   4) Instant-attack, 65 ms smooth-release soft-knee peak limiter (prevents high-note clipping
        //      without distorting normal speech levels or introducing hard-clip buzz)
        const float step = static_cast<float>(std::max(8000, srcRate)) / static_cast<float>(sample_rate);

        // Snapshot DSP state under brief lock, perform all FPU resampling into an internal-RAM staging buffer
        // WITHOUT holding _play_mutex so audio_task is never blocked from feeding I2S DMA.
        uint32_t gen_snapshot     = 0;
        float pos                 = 0.0f;
        std::array<float, 4> hist = {};
        uint8_t hist_filled       = 0;
        float hpf_z1              = 0.0f;
        float hpf_z2              = 0.0f;
        float hs_z1               = 0.0f;
        float hs_z2               = 0.0f;
        float lpf_z1              = 0.0f;
        float lpf_z2              = 0.0f;
        float lim_env             = 0.0f;
        std::size_t fade_pos      = 0;
        {
            std::lock_guard<std::mutex> lock(_play_mutex);
            if (_stream_abort_req) {
                return;
            }
            const bool starting_fresh = (_stream_count == 0 && !_is_playing && !_stream_active && !_stream_has_prev);
            if (starting_fresh) {
                _resample_pos    = 0.0f;
                const float s0   = static_cast<float>(samples[0]);
                _src_hist        = {s0, s0, s0, s0};
                _src_hist_filled = 0;
                _hpf_z1          = 0.0f;
                _hpf_z2          = 0.0f;
                _hs_z1           = 0.0f;
                _hs_z2           = 0.0f;
                _lpf_z1          = 0.0f;
                _lpf_z2          = 0.0f;
                _lim_env         = 0.0f;
                _fade_in_pos     = 0;
                _stream_turn_eos = false;
                _stream_has_prev = true;
            } else {
                _stream_turn_eos = false;
            }
            gen_snapshot = _stream_gen;
            pos          = _resample_pos;
            hist         = _src_hist;
            hist_filled  = _src_hist_filled;
            hpf_z1       = _hpf_z1;
            hpf_z2       = _hpf_z2;
            hs_z1        = _hs_z1;
            hs_z2        = _hs_z2;
            lpf_z1       = _lpf_z1;
            lpf_z2       = _lpf_z2;
            lim_env      = _lim_env;
            fade_pos     = _fade_in_pos;
        }

        std::vector<int16_t> stage_buf;
        stage_buf.reserve(static_cast<std::size_t>(static_cast<float>(count + 2) / step) + 8);

        // 2nd-order Butterworth HPF at fc = 160 Hz, fs = 44100 Hz
        constexpr float hpf_b0 = 0.98400991f;
        constexpr float hpf_b1 = -1.96801982f;
        constexpr float hpf_b2 = 0.98400991f;
        constexpr float hpf_a1 = -1.96776412f;
        constexpr float hpf_a2 = 0.96827552f;

        // High-shelf EQ at fc = 3000 Hz, gain = -3.0 dB, Q = 0.7071, fs = 44100 Hz
        constexpr float hs_b0 = 0.74514390f;
        constexpr float hs_b1 = -1.01170595f;
        constexpr float hs_b2 = 0.38654919f;
        constexpr float hs_a1 = -1.45382224f;
        constexpr float hs_a2 = 0.57380938f;

        // 2nd-order Butterworth LPF at fc = 7500 Hz, fs = 44100 Hz
        constexpr float lpf_b0 = 0.16008914f;
        constexpr float lpf_b1 = 0.32017829f;
        constexpr float lpf_b2 = 0.16008914f;
        constexpr float lpf_a1 = -0.59437295f;
        constexpr float lpf_a2 = 0.23472953f;

        // Soft-knee envelope peak limiter: leaves normal speech (<15500) 1:1 untouched,
        // smoothly compresses loud high-pitched vowel peaks toward a ~21000 (-3.9 dBFS) ceiling.
        constexpr float lim_knee    = 15500.0f;
        constexpr float lim_span    = 5500.0f;
        constexpr float lim_release = 0.00034880f;  // 1 - exp(-1 / (0.065 * 44100))

        float sum_sq            = 0.0f;
        std::size_t out_samples = 0;

        for (std::size_t i = 0; i < count; ++i) {
            hist[0] = hist[1];
            hist[1] = hist[2];
            hist[2] = hist[3];
            hist[3] = static_cast<float>(samples[i]);
            if (hist_filled < 4) {
                hist_filled++;
                if (hist_filled < 3) {
                    continue;
                }
            }

            // Interpolate between hist[1] (p1) and hist[2] (p2), using p0=hist[0], p3=hist[3]
            const float p0 = hist[0];
            const float p1 = hist[1];
            const float p2 = hist[2];
            const float p3 = hist[3];

            const float c0 = p1;
            const float c1 = 0.5f * (p2 - p0);
            const float c2 = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
            const float c3 = 0.5f * (p3 - p0) + 1.5f * (p1 - p2);

            while (pos < 1.0f) {
                const float t = pos;
                float val     = ((c3 * t + c2) * t + c1) * t + c0;

                // Stage 1: 160 Hz Butterworth HPF (DF2T)
                const float y_hpf = hpf_b0 * val + hpf_z1;
                hpf_z1            = hpf_b1 * val - hpf_a1 * y_hpf + hpf_z2;
                hpf_z2            = hpf_b2 * val - hpf_a2 * y_hpf;

                // Stage 2: 3 kHz -3 dB high-shelf de-harsh filter (DF2T)
                const float y_hs = hs_b0 * y_hpf + hs_z1;
                hs_z1            = hs_b1 * y_hpf - hs_a1 * y_hs + hs_z2;
                hs_z2            = hs_b2 * y_hpf - hs_a2 * y_hs;

                // Stage 3: 7.5 kHz Butterworth anti-imaging & sibilance LPF (DF2T)
                const float y_lpf = lpf_b0 * y_hs + lpf_z1;
                lpf_z1            = lpf_b1 * y_hs - lpf_a1 * y_lpf + lpf_z2;
                lpf_z2            = lpf_b2 * y_hs - lpf_a2 * y_lpf;
                val               = y_lpf;

                // Apply 128-sample (~2.9ms) cosine fade-in at the very beginning of a new stream burst
                if (fade_pos < 128) {
                    const float fade =
                        0.5f * (1.0f - std::cos(static_cast<float>(M_PI) * static_cast<float>(fade_pos) / 128.0f));
                    val *= fade;
                    fade_pos++;
                }

                // Stage 4: Soft-knee peak-tracking limiter (instant peak capture, 65 ms smooth release)
                const float abs_val = std::fabs(val);
                if (abs_val > lim_env) {
                    lim_env = abs_val;
                } else {
                    lim_env += (abs_val - lim_env) * lim_release;
                }
                if (lim_env > lim_knee) {
                    const float ex      = (lim_env - lim_knee) / lim_span;
                    const float out_env = lim_knee + lim_span * (ex / (1.0f + ex));
                    val *= (out_env / lim_env);
                }

                const int16_t sample_val = static_cast<int16_t>(std::clamp(val, -32768.0f, 32767.0f));
                stage_buf.push_back(sample_val);
                sum_sq += static_cast<float>(sample_val) * static_cast<float>(sample_val);
                out_samples++;

                pos += step;
            }
            pos -= 1.0f;
        }

        bool trigger_task = false;
        {
            std::unique_lock<std::mutex> lock(_play_mutex);
            if (_stream_abort_req || _stream_gen != gen_snapshot) {
                return;
            }

            _resample_pos    = pos;
            _src_hist        = hist;
            _src_hist_filled = hist_filled;
            _hpf_z1          = hpf_z1;
            _hpf_z2          = hpf_z2;
            _hs_z1           = hs_z1;
            _hs_z2           = hs_z2;
            _lpf_z1          = lpf_z1;
            _lpf_z2          = lpf_z2;
            _lim_env         = lim_env;
            _fade_in_pos     = fade_pos;
            _stream_has_prev = true;

            // Bulk-copy staged samples into PSRAM ring buffer with bounded flow control
            std::size_t stage_idx   = 0;
            const std::size_t total = stage_buf.size();
            while (stage_idx < total) {
                while (_stream_count >= _stream_capacity && !_stream_abort_req && _stream_gen == gen_snapshot) {
                    _is_playing    = true;
                    _stream_active = true;
                    xTaskNotifyGive(_task_handle);
                    lock.unlock();
                    vTaskDelay(pdMS_TO_TICKS(10));
                    lock.lock();
                }
                if (_stream_abort_req || _stream_gen != gen_snapshot) {
                    return;
                }

                const std::size_t free_space = _stream_capacity - _stream_count;
                const std::size_t to_write   = std::min(total - stage_idx, free_space);
                const std::size_t first_part = std::min(to_write, _stream_capacity - _stream_write_pos);
                std::memcpy(&_stream_ring[_stream_write_pos], &stage_buf[stage_idx], first_part * sizeof(int16_t));
                if (to_write > first_part) {
                    std::memcpy(&_stream_ring[0], &stage_buf[stage_idx + first_part],
                                (to_write - first_part) * sizeof(int16_t));
                }
                _stream_write_pos = (_stream_write_pos + to_write) % _stream_capacity;
                _stream_count += to_write;
                stage_idx += to_write;
            }

            if (!_stream_active) {
                if (!_stream_prebuffering) {
                    _stream_prebuffering    = true;
                    _stream_prebuffer_start = xTaskGetTickCount();
                    // Wake audio_task immediately so it pre-feeds clean silence into I2S DMA while
                    // waiting for the prebuffer target, and so the timeout fires even if chunks stall.
                    trigger_task = true;
                }
                const uint32_t elapsed_ms =
                    (xTaskGetTickCount() - _stream_prebuffer_start) * portTICK_PERIOD_MS;
                if (_stream_count >= stream_prebuffer_samples || _stream_turn_eos ||
                    elapsed_ms >= stream_prebuffer_timeout_ms) {
                    _stream_prebuffering = false;
                    _stream_active       = true;
                    _is_playing          = true;
                    trigger_task         = true;
                }
            } else {
                _is_playing  = true;
                trigger_task = true;
            }
        }

        if (out_samples > 0) {
            const float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<float>(out_samples)) / 32768.0f);
            _current_rms.store(std::clamp(rms * 3.2f, 0.0f, 1.0f), std::memory_order_relaxed);
        }

        if (trigger_task) {
            xTaskNotifyGive(_task_handle);
        }
    }

    void endStreamTurn()
    {
        bool trigger_task = false;
        {
            std::lock_guard<std::mutex> lock(_play_mutex);
            _stream_turn_eos = true;
            if (_stream_prebuffering && _stream_count > 0) {
                _stream_prebuffering = false;
                _stream_active       = true;
                _is_playing          = true;
                trigger_task         = true;
            }
        }
        if (trigger_task) {
            xTaskNotifyGive(_task_handle);
        }
    }

    void clearStream()
    {
        {
            std::lock_guard<std::mutex> lock(_play_mutex);
            _stream_read_pos     = 0;
            _stream_write_pos    = 0;
            _stream_count        = 0;
            _stream_prebuffering = false;
            _stream_active       = false;
            _stream_has_prev     = false;
            _stream_turn_eos     = false;
            _resample_pos        = 0.0f;
            _src_hist            = {};
            _src_hist_filled     = 0;
            _hpf_z1              = 0.0f;
            _hpf_z2              = 0.0f;
            _hs_z1               = 0.0f;
            _hs_z2               = 0.0f;
            _lpf_z1              = 0.0f;
            _lpf_z2              = 0.0f;
            _lim_env             = 0.0f;
            _fade_in_pos         = 0;
            _stream_gen++;
            _stream_abort_req    = true;
            _is_playing          = false;
            _audio_data.clear();
        }
        setOutputMute(true);
        _current_rms.store(0.0f, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(_spectrum_frame_mutex);
            _audio_spectrum_frame.bands.fill(0.0f);
            _audio_spectrum_frame.peakFrequencyHz = 0.0f;
        }
        xTaskNotifyGive(_task_handle);
    }

    std::size_t getStreamQueuedMs()
    {
        std::lock_guard<std::mutex> lock(_play_mutex);
        return (_stream_count * 1000ULL) / sample_rate;
    }

    bool recordStream16k(std::vector<int16_t>& out16k, uint16_t durationMs, float gain)
    {
        resumeBusClocks(false);
        std::lock_guard<std::mutex> rx_lock(_rx_mutex);
        setMicGain(gain);

        const std::size_t src_samples = static_cast<std::size_t>((sample_rate * durationMs) / 1000);
        if (src_samples == 0) {
            out16k.clear();
            return false;
        }

        _record_raw_buf.resize(src_samples);
        esp_err_t ret = esp_codec_dev_read(_codec_dev, _record_raw_buf.data(), src_samples * sizeof(int16_t));
        if (ret != ESP_OK) {
            mclog::tagError(_tag, "recordStream16k failed: {}", ret);
            out16k.clear();
            return false;
        }

        // Remove DC offset and downsample from 44100 Hz to 16000 Hz using boxcar anti-aliasing filter
        int64_t dc_sum = 0;
        for (std::size_t i = 0; i < src_samples; ++i) {
            dc_sum += _record_raw_buf[i];
        }
        const int32_t dc_offset = static_cast<int32_t>(dc_sum / static_cast<int64_t>(src_samples));

        const std::size_t dst_samples = static_cast<std::size_t>((16000ULL * durationMs) / 1000ULL);
        out16k.resize(dst_samples);

        double sum_sq = 0.0;
        const double step = static_cast<double>(src_samples) / static_cast<double>(dst_samples);
        for (std::size_t i = 0; i < dst_samples; ++i) {
            const double start_f = i * step;
            const std::size_t s0 = std::min<std::size_t>(static_cast<std::size_t>(start_f), src_samples - 1);
            const std::size_t s1 = std::min<std::size_t>(s0 + 1, src_samples - 1);
            const std::size_t s2 = std::min<std::size_t>(s0 + 2, src_samples - 1);

            // 3-tap anti-aliasing weighted average [0.25, 0.50, 0.25]
            const int32_t v0 = static_cast<int32_t>(_record_raw_buf[s0]) - dc_offset;
            const int32_t v1 = static_cast<int32_t>(_record_raw_buf[s1]) - dc_offset;
            const int32_t v2 = static_cast<int32_t>(_record_raw_buf[s2]) - dc_offset;
            const int32_t filtered = (v0 + (v1 * 2) + v2) / 4;

            const int16_t clamped = static_cast<int16_t>(std::clamp<int32_t>(filtered, -32768, 32767));
            out16k[i]             = clamped;
            sum_sq += static_cast<double>(clamped) * static_cast<double>(clamped);
        }

        const float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<double>(dst_samples)) / 32768.0);
        _current_rms.store(std::clamp(rms * 4.5f, 0.0f, 1.0f), std::memory_order_relaxed);
        return true;
    }

    void record(std::vector<int16_t>& data, uint16_t durationMs, float gain)
    {
        resumeBusClocks(false);
        std::lock_guard<std::mutex> rx_lock(_rx_mutex);
        setMicGain(gain);

        size_t sample_count = (size_t)(sample_rate * durationMs / 1000);
        size_t byte_size    = sample_count * sizeof(int16_t);

        data.resize(sample_count);

        esp_err_t ret = esp_codec_dev_read(_codec_dev, data.data(), byte_size);
        if (ret != ESP_OK) {
            mclog::tagError(_tag, "record failed: {}", ret);
            data.clear();
        }
    }

private:
    void _task_entry()
    {
        mclog::tagInfo(_tag, "start audio play task");
        std::vector<int16_t> current_data;
        constexpr std::size_t CHUNK_SAMPLES = 512;
        std::array<int16_t, CHUNK_SAMPLES> stream_chunk = {};
        bool was_streaming           = false;
        int16_t last_stream_val      = 0;
        std::size_t resume_fade_left = 0;
        // Keep I2S DMA continuously fed during network gaps. Empty vTaskDelay waits previously
        // starved the DMA and produced rapid "machine-gun" underrun clicks.
        constexpr std::size_t SILENCE_CHUNK = 512;

        while (1) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

            while (true) {
                bool has_oneshot     = false;
                std::size_t popped   = 0;
                bool abort_requested = false;

                bool need_prebuffer_wait = false;
                {
                    std::lock_guard<std::mutex> lock(_play_mutex);
                    if (_stream_abort_req) {
                        _stream_abort_req = false;
                        abort_requested   = true;
                    }

                    if (!_audio_data.empty()) {
                        current_data = std::move(_audio_data);
                        _audio_data.clear();
                        has_oneshot = true;
                        _is_playing = true;
                    } else if (_stream_count > 0 && _stream_ring != nullptr) {
                        if (_stream_prebuffering) {
                            const uint32_t elapsed_ms =
                                (xTaskGetTickCount() - _stream_prebuffer_start) * portTICK_PERIOD_MS;
                            if (_stream_count < stream_prebuffer_samples && !_stream_turn_eos &&
                                elapsed_ms < stream_prebuffer_timeout_ms) {
                                need_prebuffer_wait = true;
                            } else {
                                _stream_prebuffering = false;
                                _stream_active       = true;
                            }
                        }

                        if (!need_prebuffer_wait) {
                            popped                     = std::min<std::size_t>(_stream_count, CHUNK_SAMPLES);
                            const std::size_t first_pt = std::min(popped, _stream_capacity - _stream_read_pos);
                            std::memcpy(stream_chunk.data(), &_stream_ring[_stream_read_pos],
                                        first_pt * sizeof(int16_t));
                            if (popped > first_pt) {
                                std::memcpy(stream_chunk.data() + first_pt, &_stream_ring[0],
                                            (popped - first_pt) * sizeof(int16_t));
                            }
                            _stream_read_pos = (_stream_read_pos + popped) % _stream_capacity;
                            _stream_count -= popped;
                            _is_playing = true;
                        }
                    } else {
                        _is_playing = false;
                    }
                }

                if (need_prebuffer_wait) {
                    // Feed silence to DMA while waiting for prebuffer so TX descriptors stay clean
                    esp_codec_dev_write(_codec_dev, (void*)_silence_buffer.data(),
                                        SILENCE_CHUNK * sizeof(int16_t));
                    continue;
                }

                if (abort_requested) {
                    // Drain hardware pipeline with silence without stopping the master I2S clock
                    // (Disabling TX in duplex mode halts shared BCLK/WS, causing ES8311 frame desync and squeal)
                    esp_codec_dev_write(_codec_dev, (void*)_silence_buffer.data(),
                                        std::min<std::size_t>(_silence_buffer.size(), SILENCE_CHUNK) * sizeof(int16_t));
                    was_streaming    = false;
                    resume_fade_left = 0;
                    last_stream_val  = 0;
                }

                if (has_oneshot) {
                    size_t offset        = 0;
                    size_t total_samples = current_data.size();
                    bool interrupted     = false;

                    while (offset < total_samples) {
                        {
                            std::lock_guard<std::mutex> lock(_play_mutex);
                            if (!_audio_data.empty() || _stream_abort_req) {
                                interrupted = true;
                                break;
                            }
                        }

                        size_t remain        = total_samples - offset;
                        size_t write_samples = (remain > CHUNK_SAMPLES) ? CHUNK_SAMPLES : remain;

                        esp_codec_dev_write(_codec_dev, (void*)&current_data[offset], write_samples * sizeof(int16_t));
                        offset += write_samples;
                    }

                    if (interrupted) {
                        continue;
                    }

                    esp_codec_dev_write(_codec_dev, (void*)_silence_buffer.data(),
                                        _silence_buffer.size() * sizeof(int16_t));
                    if (GetHAL().isScreenSleeping()) {
                        GetHAL().audio_enter_standby();
                    }
                    continue;
                }

                if (popped > 0) {
                    if (_out_muted.load()) {
                        setOutputMute(false);
                    }

                    // Soft fade-in after a silence gap so the first PCM sample after 0 doesn't click
                    if (resume_fade_left > 0) {
                        const std::size_t fade_n     = std::min(popped, resume_fade_left);
                        const std::size_t fade_total = 128;
                        const std::size_t fade_done  = fade_total - resume_fade_left;
                        for (std::size_t i = 0; i < fade_n; ++i) {
                            const float t =
                                0.5f * (1.0f - std::cos(static_cast<float>(M_PI) *
                                                        static_cast<float>(fade_done + i) /
                                                        static_cast<float>(fade_total)));
                            stream_chunk[i] = static_cast<int16_t>(
                                std::clamp(static_cast<float>(stream_chunk[i]) * t, -32768.0f, 32767.0f));
                        }
                        resume_fade_left -= fade_n;
                    }

                    was_streaming   = true;
                    last_stream_val = stream_chunk[popped - 1];
                    // Update RMS level for UI animation during playback
                    float sum_sq = 0.0f;
                    for (std::size_t i = 0; i < popped; ++i) {
                        sum_sq += static_cast<float>(stream_chunk[i]) * static_cast<float>(stream_chunk[i]);
                    }
                    float rms = static_cast<float>(std::sqrt(sum_sq / static_cast<float>(popped)) / 32768.0f);
                    _current_rms.store(std::clamp(rms * 3.2f, 0.0f, 1.0f), std::memory_order_relaxed);

                    esp_codec_dev_write(_codec_dev, (void*)stream_chunk.data(), popped * sizeof(int16_t));
                    continue;
                }

                if (was_streaming) {
                    // Hold stream open across network jitter gaps. Pace time by writing silence
                    // so the I2S DMA never underruns (empty delays caused machine-gun clicks).
                    bool received_more = false;
                    bool first_gap     = true;
                    for (int wait_idx = 0; wait_idx < 65; ++wait_idx) {
                        {
                            std::lock_guard<std::mutex> lock(_play_mutex);
                            if (_stream_abort_req) {
                                break;
                            }
                            if (!_audio_data.empty()) {
                                received_more = true;
                                break;
                            }
                            // If server already signaled turn completion, flush any remaining tail immediately
                            // or exit the hold loop once completely drained.
                            if (_stream_turn_eos) {
                                if (_stream_count > 0) {
                                    received_more = true;
                                }
                                break;
                            }
                            // Always require a real rebuffer (240ms) during active streaming so brief
                            // network stalls recover with enough cushion instead of stuttering again.
                            if (_stream_count >= stream_rebuffer_samples) {
                                received_more = true;
                                break;
                            }
                        }

                        if (first_gap && last_stream_val != 0) {
                            // Cosine fade-out from last sample to zero for the first gap chunk
                            for (std::size_t i = 0; i < SILENCE_CHUNK; ++i) {
                                const float t =
                                    0.5f * (1.0f + std::cos(static_cast<float>(M_PI) * static_cast<float>(i) /
                                                            static_cast<float>(SILENCE_CHUNK)));
                                stream_chunk[i] = static_cast<int16_t>(
                                    std::clamp(static_cast<float>(last_stream_val) * t, -32768.0f, 32767.0f));
                            }
                            esp_codec_dev_write(_codec_dev, (void*)stream_chunk.data(),
                                                SILENCE_CHUNK * sizeof(int16_t));
                            first_gap       = false;
                            last_stream_val = 0;
                        } else {
                            esp_codec_dev_write(_codec_dev, (void*)_silence_buffer.data(),
                                                SILENCE_CHUNK * sizeof(int16_t));
                            first_gap = false;
                        }
                        _current_rms.store(0.0f, std::memory_order_relaxed);
                    }

                    // Final tail check: if the stream stalled with a small final chunk (< rebuffer threshold)
                    // and no more arrived within the wait window, play out that last syllable instead of dropping it.
                    if (!received_more) {
                        std::lock_guard<std::mutex> lock(_play_mutex);
                        if (!_stream_abort_req && _stream_count > 0) {
                            received_more = true;
                        }
                    }

                    if (received_more) {
                        resume_fade_left = 128;
                        continue;
                    }

                    // Stream finished: flush silence tail to ensure clean DMA buffer without popping
                    esp_codec_dev_write(_codec_dev, (void*)_silence_buffer.data(),
                                        std::min<std::size_t>(_silence_buffer.size(), SILENCE_CHUNK) * sizeof(int16_t));

                    _current_rms.store(0.0f, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lock(_spectrum_frame_mutex);
                        _audio_spectrum_frame.bands.fill(0.0f);
                        _audio_spectrum_frame.peakFrequencyHz = 0.0f;
                    }
                    {
                        std::lock_guard<std::mutex> lock(_play_mutex);
                        _stream_active       = false;
                        _stream_prebuffering = false;
                        _stream_has_prev     = false;
                        _stream_turn_eos     = false;
                        _resample_pos        = 0.0f;
                        _src_hist            = {};
                        _src_hist_filled     = 0;
                        _hpf_z1              = 0.0f;
                        _hpf_z2              = 0.0f;
                        _hs_z1               = 0.0f;
                        _hs_z2               = 0.0f;
                        _lpf_z1              = 0.0f;
                        _lpf_z2              = 0.0f;
                        _lim_env             = 0.0f;
                        _fade_in_pos         = 0;
                        _stream_gen++;
                        _is_playing          = false;
                    }
                    was_streaming    = false;
                    last_stream_val  = 0;
                    resume_fade_left = 0;
                    if (GetHAL().isScreenSleeping()) {
                        GetHAL().audio_enter_standby();
                    }
                }

                break;
            }
        }
    }

    void _write(const std::vector<int16_t>& data)
    {
        esp_codec_dev_write(_codec_dev, (void*)data.data(), data.size() * sizeof(int16_t));
        esp_codec_dev_write(_codec_dev, (void*)_silence_buffer.data(), _silence_buffer.size() * sizeof(int16_t));
    }

    void _i2s_init()
    {
        mclog::tagInfo(_tag, "i2s init");

        i2s_chan_config_t chan_cfg    = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
        chan_cfg.dma_desc_num         = 8;
        chan_cfg.dma_frame_num        = 512;
        chan_cfg.auto_clear_before_cb = true;

        i2s_std_config_t std_cfg = {
            .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg =
                {
                    .mclk = I2S_MCLK_PIN,
                    .bclk = I2S_BCLK_PIN,
                    .ws   = I2S_LRCK_PIN,
                    .dout = I2S_DDAC_OUT_PIN,
                    .din  = I2S_DADC_IN_PIN,
                },
        };

        ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &_tx_handle, &_rx_handle));
        ESP_ERROR_CHECK(i2s_channel_init_std_mode(_tx_handle, &std_cfg));
        ESP_ERROR_CHECK(i2s_channel_init_std_mode(_rx_handle, &std_cfg));
        ESP_ERROR_CHECK(i2s_channel_enable(_tx_handle));
        ESP_ERROR_CHECK(i2s_channel_enable(_rx_handle));
    }

    void _spectrum_init()
    {
        esp_err_t ret = dsps_fft2r_init_fc32(nullptr, spectrum_fft_size);
        if (ret != ESP_OK) {
            mclog::tagError(_tag, "fft init failed: {}", ret);
            return;
        }

        dsps_wind_hann_f32(_spectrum_window.data(), spectrum_fft_size);

        constexpr int max_bin = spectrum_fft_size / 2;
        const float nyquist   = static_cast<float>(sample_rate) * 0.5f;
        const float min_hz    = static_cast<float>(sample_rate) / static_cast<float>(spectrum_fft_size);
        const float log_min   = std::log10(min_hz);
        const float log_max   = std::log10(nyquist);

        _band_bin_edges[0] = 1;
        for (std::size_t i = 1; i < Hal::AudioSpectrumFrame::bandCount; ++i) {
            float t            = static_cast<float>(i) / static_cast<float>(Hal::AudioSpectrumFrame::bandCount);
            float edge_hz      = std::pow(10.0f, log_min + (log_max - log_min) * t);
            int edge_bin       = static_cast<int>(std::lround(edge_hz * spectrum_fft_size / sample_rate));
            int min_edge       = _band_bin_edges[i - 1] + 1;
            int max_edge       = max_bin - static_cast<int>(Hal::AudioSpectrumFrame::bandCount - i);
            _band_bin_edges[i] = std::clamp(edge_bin, min_edge, max_edge);
        }
        _band_bin_edges[Hal::AudioSpectrumFrame::bandCount] = max_bin;
        _spectrum_available                                 = true;
    }

    bool _read_spectrum_hop()
    {
        std::unique_lock<std::mutex> lock(_rx_mutex, std::try_to_lock);
        if (lock.owns_lock() == false) {
            return false;
        }

        esp_err_t ret = esp_codec_dev_read(_codec_dev, _spectrum_pcm_hop.data(), sizeof(int16_t) * spectrum_hop_size);
        if (ret != ESP_OK) {
            return false;
        }

        std::move(_spectrum_time_domain.begin() + spectrum_hop_size, _spectrum_time_domain.end(),
                  _spectrum_time_domain.begin());

        for (int i = 0; i < spectrum_hop_size; ++i) {
            _spectrum_time_domain[spectrum_fft_size - spectrum_hop_size + i] =
                static_cast<float>(_spectrum_pcm_hop[i]) / 32768.0f;
        }

        _spectrum_samples_ready = std::min<std::size_t>(_spectrum_samples_ready + spectrum_hop_size, spectrum_fft_size);
        return true;
    }

    void _process_spectrum_frame(Hal::AudioSpectrumFrame& frame)
    {
        float mean = 0.0f;
        for (float sample : _spectrum_time_domain) {
            mean += sample;
        }
        mean /= static_cast<float>(spectrum_fft_size);

        for (int i = 0; i < spectrum_fft_size; ++i) {
            float sample                    = (_spectrum_time_domain[i] - mean) * _spectrum_window[i];
            _spectrum_fft_buffer[i * 2]     = sample;
            _spectrum_fft_buffer[i * 2 + 1] = 0.0f;
        }

        if (dsps_fft2r_fc32(_spectrum_fft_buffer.data(), spectrum_fft_size) != ESP_OK) {
            return;
        }
        if (dsps_bit_rev_fc32(_spectrum_fft_buffer.data(), spectrum_fft_size) != ESP_OK) {
            return;
        }

        float peak_bin_magnitude = 0.0f;
        int peak_bin_index       = 0;
        float top1               = 0.0f;
        float top2               = 0.0f;
        float top3               = 0.0f;

        for (std::size_t band = 0; band < Hal::AudioSpectrumFrame::bandCount; ++band) {
            int start_bin = _band_bin_edges[band];
            int end_bin   = _band_bin_edges[band + 1];
            float energy  = 0.0f;
            float peak    = 0.0f;
            int count     = 0;

            for (int bin = start_bin; bin < end_bin; ++bin) {
                float re  = _spectrum_fft_buffer[bin * 2];
                float im  = _spectrum_fft_buffer[bin * 2 + 1];
                float mag = std::sqrt(re * re + im * im) * (2.0f / static_cast<float>(spectrum_fft_size));
                if (mag > peak_bin_magnitude) {
                    peak_bin_magnitude = mag;
                    peak_bin_index     = bin;
                }
                peak = std::max(peak, mag);
                energy += mag * mag;
                ++count;
            }

            float rms = count > 0 ? std::sqrt(energy / static_cast<float>(count)) : 0.0f;
            float raw = rms * 0.48f + peak * 0.52f;
            float low_emphasis =
                1.12f - 0.22f * (static_cast<float>(band) / static_cast<float>(Hal::AudioSpectrumFrame::bandCount - 1));
            raw *= low_emphasis;

            float floor_alpha = raw < _spectrum_noise_floor[band] ? 0.45f : 0.004f;
            _spectrum_noise_floor[band] += (raw - _spectrum_noise_floor[band]) * floor_alpha;
            raw                       = std::max(raw - (_spectrum_noise_floor[band] * 2.20f + 0.0018f), 0.0f);
            _spectrum_raw_bands[band] = raw;

            if (raw >= top1) {
                top3 = top2;
                top2 = top1;
                top1 = raw;
            } else if (raw >= top2) {
                top3 = top2;
                top2 = raw;
            } else if (raw > top3) {
                top3 = raw;
            }
        }

        float frame_reference = std::max(top1 * 0.80f + top2 * 0.14f + top3 * 0.06f, 0.0015f);
        float norm_alpha      = frame_reference > _spectrum_normalization_level ? 0.44f : 0.16f;
        _spectrum_normalization_level += (frame_reference - _spectrum_normalization_level) * norm_alpha;
        _spectrum_normalization_level = std::clamp(_spectrum_normalization_level, 0.0015f, 1.0f);

        if (peak_bin_magnitude > 0.0f) {
            float refined_bin = static_cast<float>(peak_bin_index);
            if (peak_bin_index > 1 && peak_bin_index < (spectrum_fft_size / 2 - 1)) {
                float left_re      = _spectrum_fft_buffer[(peak_bin_index - 1) * 2];
                float left_im      = _spectrum_fft_buffer[(peak_bin_index - 1) * 2 + 1];
                float right_re     = _spectrum_fft_buffer[(peak_bin_index + 1) * 2];
                float right_im     = _spectrum_fft_buffer[(peak_bin_index + 1) * 2 + 1];
                float center_power = peak_bin_magnitude * peak_bin_magnitude;
                float left_power   = left_re * left_re + left_im * left_im;
                float right_power  = right_re * right_re + right_im * right_im;
                float denom        = left_power - 2.0f * center_power + right_power;

                if (std::fabs(denom) > 1e-9f) {
                    float offset = 0.5f * (left_power - right_power) / denom;
                    refined_bin += std::clamp(offset, -0.5f, 0.5f);
                }
            }
            frame.peakFrequencyHz =
                refined_bin * static_cast<float>(sample_rate) / static_cast<float>(spectrum_fft_size);
        } else {
            frame.peakFrequencyHz = 0.0f;
        }

        for (std::size_t band = 0; band < Hal::AudioSpectrumFrame::bandCount; ++band) {
            float ratio      = _spectrum_raw_bands[band] / _spectrum_normalization_level;
            float normalized = std::clamp(std::pow(ratio, 0.55f), 0.0f, 1.0f);
            if (normalized < 0.035f) {
                normalized = 0.0f;
            }

            float smooth_alpha = normalized > _spectrum_smoothed_bands[band] ? 0.82f : 0.40f;
            _spectrum_smoothed_bands[band] += (normalized - _spectrum_smoothed_bands[band]) * smooth_alpha;
            frame.bands[band] = std::clamp(_spectrum_smoothed_bands[band], 0.0f, 1.0f);
        }
    }

    i2s_chan_handle_t _tx_handle          = NULL;
    i2s_chan_handle_t _rx_handle          = NULL;
    esp_codec_dev_handle_t _codec_dev     = NULL;
    const audio_codec_data_if_t* _data_if = NULL;
    const audio_codec_ctrl_if_t* _ctrl_if = NULL;
    const audio_codec_gpio_if_t* _gpio_if = NULL;
    const audio_codec_if_t* _codec_if     = NULL;
    es8311_codec_cfg_t _es8311_cfg        = {};

    TaskHandle_t _task_handle;
    std::mutex _play_mutex;
    std::mutex _rx_mutex;
    std::mutex _ctrl_mutex;
    std::vector<int16_t> _audio_data;
    std::vector<int16_t> _silence_buffer;
    std::vector<int16_t> _record_raw_buf;
    int16_t* _stream_ring                                                          = nullptr;
    std::size_t _stream_capacity                                                   = 0;
    std::size_t _stream_read_pos                                                   = 0;
    std::size_t _stream_write_pos                                                  = 0;
    std::size_t _stream_count                                                      = 0;
    bool _stream_abort_req                                                         = false;
    bool _stream_active                                                            = false;
    bool _stream_prebuffering                                                      = false;
    bool _stream_has_prev                                                          = false;
    bool _stream_turn_eos                                                          = false;
    float _resample_pos                                                            = 0.0f;
    std::array<float, 4> _src_hist                                                 = {};
    uint8_t _src_hist_filled                                                       = 0;
    float _hpf_z1                                                                  = 0.0f;
    float _hpf_z2                                                                  = 0.0f;
    float _hs_z1                                                                   = 0.0f;
    float _hs_z2                                                                   = 0.0f;
    float _lpf_z1                                                                  = 0.0f;
    float _lpf_z2                                                                  = 0.0f;
    float _lim_env                                                                 = 0.0f;
    std::size_t _fade_in_pos                                                       = 0;
    uint32_t _stream_gen                                                           = 0;
    TickType_t _stream_prebuffer_start                                             = 0;
    float _current_in_gain                                                         = 32.0f;
    std::atomic<bool> _out_muted{false};
    std::atomic<float> _current_rms{0.0f};
    std::array<int16_t, spectrum_hop_size> _spectrum_pcm_hop                       = {};
    std::array<float, spectrum_fft_size> _spectrum_time_domain                     = {};
    std::array<float, spectrum_fft_size> _spectrum_window                          = {};
    std::array<float, spectrum_fft_size * 2> _spectrum_fft_buffer                  = {};
    std::array<float, Hal::AudioSpectrumFrame::bandCount> _spectrum_raw_bands      = {};
    std::array<float, Hal::AudioSpectrumFrame::bandCount> _spectrum_smoothed_bands = {};
    std::array<float, Hal::AudioSpectrumFrame::bandCount> _spectrum_noise_floor    = {};
    std::array<int, Hal::AudioSpectrumFrame::bandCount + 1> _band_bin_edges        = {};
    std::size_t _spectrum_samples_ready                                            = 0;
    float _spectrum_normalization_level                                            = 0.03f;
    bool _spectrum_available                                                       = false;
    bool _is_playing                                                               = false;
    bool _i2s_suspended                                                            = false;
    std::mutex _spectrum_frame_mutex;
    Hal::AudioSpectrumFrame _audio_spectrum_frame                                  = {};
} _audio_codec;

void Hal::audio_init()
{
    mclog::tagInfo(_tag, "init");

    _audio_codec.init(i2c_bus_get_internal_bus_handle(_i2c_bus));

    ioe_speaker_enable(true);

    // Load volume from settings
    setSpeakerVolume(getSpeakerVolume(true), false);
}

void Hal::setSpeakerVolume(int volume, bool saveToSettings)
{
    _spk_volume = volume;
    _spk_volume = uitk::clamp(_spk_volume, 0, 100);

    mclog::tagInfo(_tag, "set speaker volume to {}", _spk_volume);
    _audio_codec.setVolume(_spk_volume);

    if (saveToSettings) {
        Settings settings(std::string(Hal::SettingsNs), true);
        settings.SetInt("spk_vol", _spk_volume);
        mclog::tagInfo(_tag, "volume saved to settings: {}", _spk_volume);
    }
}

int Hal::getSpeakerVolume(bool loadFromSettings)
{
    _spk_volume = _audio_codec.getVolume();

    if (loadFromSettings) {
        Settings settings(std::string(Hal::SettingsNs), false);
        _spk_volume = settings.GetInt("spk_vol", 80);
        _spk_volume = uitk::clamp(_spk_volume, 0, 100);
        mclog::tagInfo(_tag, "volume loaded from settings: {}", _spk_volume);
    }

    return _spk_volume;
}

void Hal::audioRecord(std::vector<int16_t>& data, uint16_t durationMs, float gain)
{
    _audio_codec.record(data, durationMs, gain);
}

void Hal::audioPlay(std::vector<int16_t>& data, bool async)
{
    if (!data.empty() && _audio_codec.isSuspended()) {
        setSpeakerEnable(true);
    }
    _audio_codec.play(data, async);
}

bool Hal::isAudioPlaying()
{
    return _audio_codec.isPlaying();
}

int Hal::getAudioSampleRate()
{
    return _audio_codec.sample_rate;
}

void Hal::updateAudioSpectrum()
{
    _audio_codec.updateSpectrum();
}

Hal::AudioSpectrumFrame Hal::getAudioSpectrum() const
{
    return const_cast<AudioCodec&>(_audio_codec).getSpectrum();
}

void Hal::setSpeakerEnable(bool enable)
{
    if (enable) {
        // Soft-standby cuts AU_EN and stops I2S clocks; restore rail, clocks and ES8311 before PA.
        ioe_audio_rail_enable(true);
        vTaskDelay(pdMS_TO_TICKS(15));
        _audio_codec.resumeBusClocks(true);
        ioe_speaker_enable(true);
    } else {
        ioe_speaker_enable(false);
    }
}

void Hal::audio_enter_standby()
{
    mclog::tagInfo(_tag, "enter standby");
    _audio_codec.setOutputMute(true);
    ioe_speaker_enable(false);
    _audio_codec.suspendBusClocks();
    ioe_audio_rail_enable(false);
}

void Hal::audio_exit_standby()
{
    mclog::tagInfo(_tag, "exit standby");
    ioe_audio_rail_enable(true);
    vTaskDelay(pdMS_TO_TICKS(15));
    _audio_codec.resumeBusClocks(true);
    ioe_speaker_enable(true);
    _audio_codec.setOutputMute(false);
}

bool Hal::audioRecordStream16k(std::vector<int16_t>& out16k, uint16_t durationMs, float gain)
{
    return _audio_codec.recordStream16k(out16k, durationMs, gain);
}

void Hal::audioPushStreamPcm(const int16_t* samples, std::size_t count, int srcSampleRate)
{
    _audio_codec.pushStreamPcm(samples, count, srcSampleRate);
}

void Hal::audioEndStreamTurn()
{
    _audio_codec.endStreamTurn();
}

void Hal::audioClearStream()
{
    _audio_codec.clearStream();
}

std::size_t Hal::audioGetStreamQueuedMs()
{
    return _audio_codec.getStreamQueuedMs();
}

float Hal::audioGetCurrentRms()
{
    return _audio_codec.getCurrentRms();
}

namespace {

extern const uint8_t _boot_sfx_start[] asm("_binary_boot_sfx_bin_start");
extern const uint8_t _boot_sfx_end[] asm("_binary_boot_sfx_bin_end");

}  // namespace

void Hal::playBootSfx()
{
    mclog::tagInfo(_tag, "play boot sfx");

    const std::size_t byte_count = _boot_sfx_end - _boot_sfx_start;
    if (byte_count == 0 || (byte_count % sizeof(int16_t)) != 0) {
        mclog::tagError(_tag, "boot sfx binary has invalid size: {}", byte_count);
        return;
    }

    const auto* samples     = reinterpret_cast<const int16_t*>(_boot_sfx_start);
    const std::size_t count = byte_count / sizeof(int16_t);
    std::vector<int16_t> pcm(samples, samples + count);

    audioPlay(pcm, true);
}
