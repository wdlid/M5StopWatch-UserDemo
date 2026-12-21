/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include <mooncake_log.h>
#include <M5PM1.h>
#include <algorithm>
#include <memory>
#include <mutex>
#include <cmath>
#include <ctime>
#include <esp_attr.h>
#include <esp_sleep.h>
#include <atomic>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const std::string_view _tag = "HAL-PMIC";
static std::unique_ptr<M5PM1> _pm1;
// Owned by powerOff(): a power-off request must never be blocked by deep-sleep entry.
static std::atomic<bool> _shutting_down{false};
// Owned by enterDeepSleepStandby(): guards the (non-returning) sleep-entry sequence.
static std::atomic<bool> _sleep_entry_active{false};

namespace {

uint8_t battery_millivolts_to_percent(uint16_t millivolts)
{
    constexpr uint16_t _battery_mv_empty = 3300;
    constexpr uint16_t _battery_mv_full  = 4200;

    if (millivolts <= _battery_mv_empty) {
        return 0;
    }
    if (millivolts >= _battery_mv_full) {
        return 100;
    }

    const auto scaled =
        static_cast<uint32_t>(millivolts - _battery_mv_empty) * 100U / (_battery_mv_full - _battery_mv_empty);
    return static_cast<uint8_t>(std::min<uint32_t>(scaled, 100U));
}

constexpr uint32_t _bat_reading_period_ms = 1000;
constexpr uint16_t _bat_filter_weight_old = 7;
constexpr uint16_t _bat_filter_weight_new = 1;
constexpr uint16_t _bat_filter_weight_sum = _bat_filter_weight_old + _bat_filter_weight_new;

uint8_t _bat_level        = 0;
uint16_t _bat_filtered_mv = 0;
std::mutex _bat_level_mutex;

constexpr uint32_t _deep_sleep_diag_magic = 0xD5A1BEEFu;
constexpr uint32_t _min_deep_sleep_sec    = 15;
constexpr uint8_t _wake_reason_alarm      = 1u << 0;
constexpr uint8_t _wake_reason_eyecare    = 1u << 1;

struct DeepSleepDiag {
    uint32_t magic       = 0;
    uint16_t bat_mv      = 0;
    uint8_t bat_pct      = 0;
    uint8_t wake_reason  = 0;
    int64_t unix_enter   = 0;
};

RTC_DATA_ATTR static DeepSleepDiag _deep_sleep_diag = {};

uint16_t read_battery_mv()
{
    if (!_pm1) {
        return 0;
    }
    uint16_t battery_mv = 0;
    if (_pm1->readVbat(&battery_mv) != M5PM1_OK) {
        return 0;
    }
    return battery_mv;
}

const char* wakeup_cause_name(esp_sleep_wakeup_cause_t cause)
{
    switch (cause) {
        case ESP_SLEEP_WAKEUP_EXT0:
            return "ext0";
        case ESP_SLEEP_WAKEUP_EXT1:
            return "ext1-button";
        case ESP_SLEEP_WAKEUP_TIMER:
            return "timer";
        case ESP_SLEEP_WAKEUP_UNDEFINED:
            return "undefined";
        default:
            return "other";
    }
}

void update_bat_level(uint8_t level)
{
    std::lock_guard<std::mutex> lock(_bat_level_mutex);
    _bat_level = level;
}

void update_bat_level_from_mv(uint16_t millivolts)
{
    if (_bat_filtered_mv == 0) {
        _bat_filtered_mv = millivolts;
    } else {
        const uint32_t filtered = static_cast<uint32_t>(_bat_filtered_mv) * _bat_filter_weight_old +
                                  static_cast<uint32_t>(millivolts) * _bat_filter_weight_new;
        _bat_filtered_mv = static_cast<uint16_t>((filtered + (_bat_filter_weight_sum / 2)) / _bat_filter_weight_sum);
    }

    update_bat_level(battery_millivolts_to_percent(_bat_filtered_mv));
}

void bat_reading_task(void* param)
{
    mclog::tagInfo(_tag, "start bat reading task");

    while (true) {
        if (_pm1 && !_shutting_down.load() && !_sleep_entry_active.load() && !GetHAL().isScreenSleeping()) {
            uint16_t battery_mv = 0;
            if (_pm1->readVbat(&battery_mv) == M5PM1_OK) {
                update_bat_level_from_mv(battery_mv);
            }
        }

        const uint32_t period_ms = GetHAL().isScreenSleeping() ? 60000U : _bat_reading_period_ms;
        vTaskDelay(pdMS_TO_TICKS(period_ms));
    }
}

}  // namespace

// PMIC IO
#define PMG0_RTC_IMU_INT M5PM1_GPIO_NUM_0
#define PMG2_CHG_STAT    M5PM1_GPIO_NUM_2
#define PMG4_PORT_INT    M5PM1_GPIO_NUM_4
#define PMG3_CHG_PROG    M5PM1_GPIO_NUM_3
#define PMG1_G12_PY_IRQ  M5PM1_GPIO_NUM_1

void Hal::pmic_init()
{
    mclog::tagInfo(_tag, "pmic init");

    _pm1 = std::make_unique<M5PM1>();
    if (_pm1->begin(i2c_bus_get_internal_bus_handle(_i2c_bus)) != M5PM1_OK) {
        mclog::tagInfo(_tag, "init failed");
        _pm1.reset();
        return;
    }

    _pm1->setI2cSleepTime(0);
    _pm1->setI2cSleepTime(0);

    // set button delay click 1s
    _pm1->btnSetConfig(M5PM1_BTN_TYPE_CLICK, M5PM1_BTN_CLICK_DELAY_1000MS);
    // disable WDT, default is open
    _pm1->wdtSet(0);
    // disable LDO power hold so power can be cut when shutting down
    _pm1->ldoSetPowerHold(false);

    // set charge enable or disable, this setting will keep working after power off
    _pm1->setChargeEnable(true);

    // drive CHG_PROG low to force active charge programming
    _pm1->gpioSet(PMG3_CHG_PROG, M5PM1_GPIO_MODE_OUTPUT, 0, M5PM1_GPIO_PULL_NONE, M5PM1_GPIO_DRIVE_PUSHPULL);

    _pm1->gpioSetFunc(PMG2_CHG_STAT, M5PM1_GPIO_FUNC_GPIO);
    _pm1->gpioSetMode(PMG2_CHG_STAT, M5PM1_GPIO_MODE_INPUT);
    _pm1->gpioSetPull(PMG2_CHG_STAT, M5PM1_GPIO_PULL_NONE);

    _pm1->setSingleResetDisable(true);
    _pm1->setDoubleOffDisable(true);

    // Configure PMG0 (RTC + BMI270 INT1) as falling-edge IRQ input and PMG1 (ESP32 GPIO12) as IRQ output
    _pm1->irqSetSysMaskAll(M5PM1_IRQ_MASK_ENABLE);
    _pm1->irqSetGpioMaskAll(M5PM1_IRQ_MASK_ENABLE);
    _pm1->irqSetBtnMaskAll(M5PM1_IRQ_MASK_ENABLE);
    _pm1->gpioSetFunc(PMG0_RTC_IMU_INT, M5PM1_GPIO_FUNC_IRQ);
    _pm1->gpioSetMode(PMG0_RTC_IMU_INT, M5PM1_GPIO_MODE_INPUT);
    _pm1->gpioSetPull(PMG0_RTC_IMU_INT, M5PM1_GPIO_PULL_UP);
    _pm1->gpioSetWakeEdge(PMG0_RTC_IMU_INT, M5PM1_GPIO_WAKE_FALLING);
    _pm1->gpioSetFunc(PMG1_G12_PY_IRQ, M5PM1_GPIO_FUNC_IRQ);

    gpio_reset_pin(GPIO_NUM_12);
    gpio_set_direction(GPIO_NUM_12, GPIO_MODE_INPUT);
    gpio_set_pull_mode(GPIO_NUM_12, GPIO_PULLUP_ONLY);

    uint16_t battery_mv = 0;
    if (_pm1->readVbat(&battery_mv) == M5PM1_OK) {
        update_bat_level_from_mv(battery_mv);
    }

    xTaskCreate(bat_reading_task, "bat_reading", 4 * 1024, NULL, 1, NULL);
}

bool Hal::pmic_get_pwr_btn_state()
{
    bool pressed = false;
    if (_pm1 && _pm1->btnGetState(&pressed) == M5PM1_OK) {
        return pressed;
    }
    return false;
}

bool Hal::pmic_get_double_click_flag()
{
    if (!_pm1) {
        return false;
    }
    uint8_t status = 0;
    if (_pm1->irqGetBtnStatus(&status, M5PM1_CLEAN_ONCE) == M5PM1_OK) {
        return (status & 0x04) != 0;
    }
    return false;
}

void Hal::pmic_configure_standby_irq(bool enableImuIrq)
{
    if (!_pm1) {
        return;
    }

    _pm1->irqSetSysMaskAll(M5PM1_IRQ_MASK_ENABLE);
    _pm1->irqSetGpioMaskAll(M5PM1_IRQ_MASK_ENABLE);
    _pm1->irqSetBtnMaskAll(M5PM1_IRQ_MASK_ENABLE);

    // Unmask PM1 power button click/wake IRQ so pressing PWR button pulls GPIO12 low immediately
    _pm1->irqSetBtnMask(M5PM1_IRQ_BTN_CLICK, M5PM1_IRQ_MASK_DISABLE);
    _pm1->irqSetBtnMask(M5PM1_IRQ_BTN_WAKE, M5PM1_IRQ_MASK_DISABLE);

    if (enableImuIrq) {
        _pm1->gpioSetFunc(PMG0_RTC_IMU_INT, M5PM1_GPIO_FUNC_IRQ);
        _pm1->gpioSetMode(PMG0_RTC_IMU_INT, M5PM1_GPIO_MODE_INPUT);
        _pm1->gpioSetPull(PMG0_RTC_IMU_INT, M5PM1_GPIO_PULL_UP);
        _pm1->gpioSetWakeEdge(PMG0_RTC_IMU_INT, M5PM1_GPIO_WAKE_FALLING);
        _pm1->irqSetGpioMask(M5PM1_IRQ_GPIO0, M5PM1_IRQ_MASK_DISABLE);
    }

    _pm1->gpioSetFunc(PMG1_G12_PY_IRQ, M5PM1_GPIO_FUNC_IRQ);
    _pm1->irqClearGpioAll();
    _pm1->irqClearBtnAll();
    _pm1->irqClearSysAll();
}

void Hal::pmic_clear_standby_irq()
{
    if (!_pm1) {
        return;
    }
    _pm1->irqClearGpioAll();
    _pm1->irqClearBtnAll();
    _pm1->irqClearSysAll();
}

void Hal::enterLightSleepSlice()
{
    if (!isScreenSleeping() || _shutting_down.load()) {
        return;
    }

    // Do not enter hardware light sleep when Wi-Fi AP/OTA or audio DMA is actively running
    if (isOtaRunning() || isAudioPlaying()) {
        vTaskDelay(pdMS_TO_TICKS(50));
        return;
    }
    const auto wifi = getWifiStatus();
    if (wifi.badgeMode || wifi.configMode || wifi.mode == WifiMode::Connecting || wifi.connected) {
        vTaskDelay(pdMS_TO_TICKS(50));
        return;
    }

    // Check if any wake button is already held before sleeping
    if (!gpio_get_level(GPIO_NUM_0) || !gpio_get_level(GPIO_NUM_1) || !gpio_get_level(GPIO_NUM_2) ||
        pmic_get_pwr_btn_state()) {
        updateButtonStates();
        return;
    }

    // If GPIO12 (PM1 IRQ line) is already asserted low, clear/service pending IMU or button IRQ first
    if (!gpio_get_level(GPIO_NUM_12)) {
        if (getLiftToWakeEnabled() && imu_check_motion_wake()) {
            pmic_clear_standby_irq();
            wakeScreen(false);
            return;
        }
        pmic_clear_standby_irq();
        if (pmic_get_pwr_btn_state()) {
            updateButtonStates();
            return;
        }
    }

    // Compute sleep slice duration: wake early for alarms / eye-care, capped at 10s for periodic housekeeping
    uint32_t sleep_ms             = 10000;
    const uint32_t alarm_wake_sec = secondsUntilNextAlarmWakeup();
    const uint32_t eye_wake_sec   = secondsUntilNextEyeCareWakeup(false);
    if (alarm_wake_sec != 0) {
        sleep_ms = std::min<uint32_t>(sleep_ms, alarm_wake_sec * 1000U);
    }
    if (eye_wake_sec != 0) {
        sleep_ms = std::min<uint32_t>(sleep_ms, eye_wake_sec * 1000U);
    }
    sleep_ms = std::max<uint32_t>(sleep_ms, 100U);

    // Configure low-level GPIO wakeup on BOOT(0), BTN_B(1), BTN_A(2), and PM1_IRQ(12)
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    gpio_wakeup_enable(GPIO_NUM_0, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(GPIO_NUM_1, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(GPIO_NUM_2, GPIO_INTR_LOW_LEVEL);
    if (gpio_get_level(GPIO_NUM_12) != 0) {
        gpio_wakeup_enable(GPIO_NUM_12, GPIO_INTR_LOW_LEVEL);
    }
    esp_sleep_enable_gpio_wakeup();
    esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(sleep_ms) * 1000ULL);

    esp_light_sleep_start();

    gpio_wakeup_disable(GPIO_NUM_0);
    gpio_wakeup_disable(GPIO_NUM_1);
    gpio_wakeup_disable(GPIO_NUM_2);
    gpio_wakeup_disable(GPIO_NUM_12);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    // Refresh battery filter occasionally on wake without waking a background task
    static uint32_t last_standby_bat_ms = 0;
    const uint32_t now_ms               = millis();
    if (now_ms - last_standby_bat_ms >= 30000U) {
        last_standby_bat_ms   = now_ms;
        const uint16_t bat_mv = read_battery_mv();
        if (bat_mv > 0) {
            update_bat_level_from_mv(bat_mv);
        }
    }

    // Service buttons first (direct user interaction)
    updateButtonStates();
    if (!isScreenSleeping()) {
        pmic_clear_standby_irq();
        return;
    }

    // Check BMI270 Any-Motion + posture filter if Lift-to-Wake is enabled
    if (getLiftToWakeEnabled() && imu_check_motion_wake()) {
        pmic_clear_standby_irq();
        wakeScreen(false);
        return;
    }

    if (!gpio_get_level(GPIO_NUM_12)) {
        pmic_clear_standby_irq();
    }
}

void Hal::requestPowerOff()
{
    _poweroff_requested.store(true, std::memory_order_release);
}

bool Hal::isPowerOffRequested() const
{
    return _poweroff_requested.load(std::memory_order_acquire);
}

void Hal::powerOff()
{
    if (_shutting_down.exchange(true)) {
        return;
    }

    mclog::tagInfo(_tag, "power off requested");
    _poweroff_requested.store(true, std::memory_order_release);

    // Kill the power LED and panel first so a partial/hung shutdown cannot leave
    // a black screen with the green LED still flashing.
    setPowerLed(false);

    vibrate(120, 100);
    delay(200);
    stopVibrate();
    sleepScreen();

    // Must release before deep sleep: ext0 wakeup on GPIO0=low fires immediately
    // if boot is still held, which looks like a hung/reboot-loop device while the
    // PMIC LED can keep blinking on residual USB/battery power.
    auto wait_for_power_buttons_released = [this]() {
        while (!gpio_get_level(GPIO_NUM_0) || pmic_get_pwr_btn_state()) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    };
    wait_for_power_buttons_released();

    ioe_power_off();
    if (_pm1) {
        _pm1->timerClear();
        _pm1->wdtSet(0);
        _pm1->irqClearBtnAll();
        _pm1->irqClearGpioAll();
        _pm1->irqClearSysAll();
        _pm1->setLedEnLevel(false);
        _pm1->ldoSetPowerHold(false);
        _pm1->boostSetPowerHold(false);
        _pm1->shutdown();
        delay(300);
    }

    wait_for_power_buttons_released();
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0);
    esp_deep_sleep_start();
}

void Hal::setPowerLed(bool enabled)
{
    if (_pm1) {
        _pm1->setLedEnLevel(enabled);
    }
}

bool Hal::wokeFromDeepSleepStandby() const
{
    return _woke_from_deep_sleep_standby;
}

void Hal::logDeepSleepWakeDiagnostics()
{
    const auto cause = esp_sleep_get_wakeup_cause();
    const uint8_t wake_reason =
        (_deep_sleep_diag.magic == _deep_sleep_diag_magic) ? _deep_sleep_diag.wake_reason : 0;
    const bool from_standby =
        (_deep_sleep_diag.magic == _deep_sleep_diag_magic) &&
        (cause == ESP_SLEEP_WAKEUP_EXT1 || cause == ESP_SLEEP_WAKEUP_TIMER);

    _woke_from_deep_sleep_standby = from_standby;

    if (_deep_sleep_diag.magic != _deep_sleep_diag_magic) {
        mclog::tagInfo(_tag, "boot wakeup cause: {}", wakeup_cause_name(cause));
        return;
    }

    const uint16_t bat_mv_now = _bat_filtered_mv != 0 ? _bat_filtered_mv : read_battery_mv();
    const uint8_t bat_pct_now = getBatteryLevel();
    const int64_t now_unix    = static_cast<int64_t>(std::time(nullptr));
    int64_t slept_sec         = 0;
    if (_deep_sleep_diag.unix_enter > 0 && now_unix > _deep_sleep_diag.unix_enter) {
        slept_sec = now_unix - _deep_sleep_diag.unix_enter;
    }

    int mv_delta  = static_cast<int>(bat_mv_now) - static_cast<int>(_deep_sleep_diag.bat_mv);
    int pct_delta = static_cast<int>(bat_pct_now) - static_cast<int>(_deep_sleep_diag.bat_pct);

    mclog::tagInfo(_tag,
                   "deep-sleep wake cause={} reason=0x{:02X} slept≈{}s enter={}%/{}mV now={}%/{}mV Δ={}%/{}mV",
                   wakeup_cause_name(cause), wake_reason, slept_sec, _deep_sleep_diag.bat_pct,
                   _deep_sleep_diag.bat_mv, bat_pct_now, bat_mv_now, pct_delta, mv_delta);

    if (slept_sec >= 600 && _deep_sleep_diag.bat_mv > 0 && bat_mv_now > 0 && mv_delta < 0) {
        // Rough average current estimate assuming ~3.7V and ~1mV ~= capacity-dependent;
        // report mV/hour as a relative metric (lower is better).
        const double mv_per_hour = (-mv_delta) * 3600.0 / static_cast<double>(slept_sec);
        mclog::tagInfo(_tag, "deep-sleep drain metric: {:.1f} mV/h (compare before/after firmware)", mv_per_hour);
    }

    _deep_sleep_diag.magic = 0;

    // Button / normal UI wake must not force an eye-care ding.
    // Only when a timer wake also targeted eye-care (e.g. same minute as alarm) unlock ding.
    if (from_standby && cause == ESP_SLEEP_WAKEUP_TIMER && (wake_reason & _wake_reason_eyecare) &&
        getEyeCareReminder()) {
        allowNextEyeCareReminder();
    }
}

bool Hal::trySilentEyeCareWake() const
{
    if (_deep_sleep_diag.magic != _deep_sleep_diag_magic) {
        return false;
    }
    // Never steal button / ext0 / undefined wakes — those always take the normal UI path.
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) {
        return false;
    }
    const uint8_t reason = _deep_sleep_diag.wake_reason;
    // Eye-care alone → silent. Any alarm bit → full boot so alarm UI is unaffected.
    return (reason & _wake_reason_eyecare) != 0 && (reason & _wake_reason_alarm) == 0;
}

void Hal::runSilentEyeCareWake()
{
    _woke_from_deep_sleep_standby = true;

    const uint16_t bat_mv_now = _bat_filtered_mv != 0 ? _bat_filtered_mv : read_battery_mv();
    const uint8_t bat_pct_now = getBatteryLevel();
    const int64_t now_unix    = static_cast<int64_t>(std::time(nullptr));
    int64_t slept_sec         = 0;
    if (_deep_sleep_diag.unix_enter > 0 && now_unix > _deep_sleep_diag.unix_enter) {
        slept_sec = now_unix - _deep_sleep_diag.unix_enter;
    }
    mclog::tagInfo(_tag,
                   "silent eye-care wake (no display), slept≈{}s enter={}%/{}mV now={}%/{}mV", slept_sec,
                   _deep_sleep_diag.bat_pct, _deep_sleep_diag.bat_mv, bat_pct_now, bat_mv_now);

    _deep_sleep_diag.magic = 0;

    auto reenter_deep_sleep_forever = [this]() {
        // Must not fall through into display/UI init — that would look like a normal wake.
        for (;;) {
            enterDeepSleepStandby();
            mclog::tagWarn(_tag, "deep sleep deferred after silent eye-care, retry");
            delay(2000);
        }
    };

    if (!getEyeCareReminder(true)) {
        mclog::tagInfo(_tag, "eye care off — skip ding, return to deep sleep");
        reenter_deep_sleep_forever();
        return;
    }

    allowNextEyeCareReminder();

    // We schedule a few seconds early; wait for the :X0 minute without lighting the panel.
    const uint32_t wait_start = millis();
    while (getTimeHms().minute % 10 != 0) {
        if (millis() - wait_start > 35000) {
            break;
        }
        delay(100);
    }

    const auto time = getTimeHms();
    mclog::tagInfo(_tag, "eye care ding at {:02d}:{:02d} (screen off)", time.hour, time.minute);
    playEyeCareDing();
    if (time.isValid() && (time.minute % 10 == 0)) {
        markEyeCareReminderTriggered(time.minute);
    }

    const uint32_t audio_start = millis();
    while (isAudioPlaying()) {
        if (millis() - audio_start > 10000) {
            break;
        }
        delay(50);
    }
    delay(500);

    reenter_deep_sleep_forever();
}

void Hal::enterDeepSleepStandby()
{
    // Never enter standby while a power-off is in progress or requested.
    if (_shutting_down.load() || isPowerOffRequested() || _sleep_entry_active.exchange(true)) {
        return;
    }

    const uint32_t alarm_wake_sec = secondsUntilNextAlarmWakeup();
    // Returns 0 when eye care is disabled — no timer wake scheduled for it.
    const uint32_t eye_wake_sec = secondsUntilNextEyeCareWakeup(true);

    uint32_t timer_wake_sec = 0;
    if (alarm_wake_sec != 0 && eye_wake_sec != 0) {
        timer_wake_sec = std::min(alarm_wake_sec, eye_wake_sec);
    } else {
        timer_wake_sec = alarm_wake_sec != 0 ? alarm_wake_sec : eye_wake_sec;
    }

    uint8_t wake_reason = 0;
    if (timer_wake_sec != 0) {
        if (alarm_wake_sec == timer_wake_sec) {
            wake_reason |= _wake_reason_alarm;
        }
        if (eye_wake_sec == timer_wake_sec) {
            wake_reason |= _wake_reason_eyecare;
        }
    }

    if (timer_wake_sec != 0 && timer_wake_sec < _min_deep_sleep_sec) {
        mclog::tagInfo(_tag, "skip deep sleep, next timer wake in {}s (alarm={}s eye={}s)", timer_wake_sec,
                       alarm_wake_sec, eye_wake_sec);
        _sleep_entry_active.store(false);
        return;
    }

    const uint16_t bat_mv = _bat_filtered_mv != 0 ? _bat_filtered_mv : read_battery_mv();
    const uint8_t bat_pct = getBatteryLevel();
    mclog::tagInfo(_tag,
                   "entering deep sleep standby, bat={}%/{}mV, timer_wake={}s (alarm={}s eye={}s reason=0x{:02X})",
                   bat_pct, bat_mv, timer_wake_sec, alarm_wake_sec, eye_wake_sec, wake_reason);

    _deep_sleep_diag.magic       = _deep_sleep_diag_magic;
    _deep_sleep_diag.bat_mv      = bat_mv;
    _deep_sleep_diag.bat_pct     = bat_pct;
    _deep_sleep_diag.wake_reason = wake_reason;
    _deep_sleep_diag.unix_enter  = static_cast<int64_t>(std::time(nullptr));

    setPowerLed(false);
    wifi_stop_for_deep_sleep();
    audio_enter_standby();
    imu_enter_standby(false);
    pmic_configure_standby_irq(false);
    ioe_power_off();

    // Wait for buttons released so ext1 does not bounce awake immediately.
    // A power-off request supersedes standby: bail out and let powerOff() run.
    while (!gpio_get_level(GPIO_NUM_0) || !gpio_get_level(GPIO_NUM_1) || !gpio_get_level(GPIO_NUM_2) ||
           pmic_get_pwr_btn_state()) {
        if (isPowerOffRequested()) {
            mclog::tagInfo(_tag, "power off requested during standby entry, defer to powerOff()");
            _sleep_entry_active.store(false);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    pmic_clear_standby_irq();
    vTaskDelay(pdMS_TO_TICKS(50));

    const gpio_num_t wake_pins[] = {GPIO_NUM_0, GPIO_NUM_1, GPIO_NUM_2};
    uint64_t ext1_mask           = 0;
    for (gpio_num_t pin : wake_pins) {
        rtc_gpio_init(pin);
        rtc_gpio_set_direction(pin, RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pullup_en(pin);
        rtc_gpio_pulldown_dis(pin);
        ext1_mask |= 1ULL << pin;
    }

    esp_sleep_enable_ext1_wakeup(ext1_mask, ESP_EXT1_WAKEUP_ANY_LOW);

    if (timer_wake_sec >= _min_deep_sleep_sec) {
        esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(timer_wake_sec) * 1000000ULL);
    }

    esp_deep_sleep_start();
}

uint8_t Hal::getBatteryLevel()
{
    std::lock_guard<std::mutex> lock(_bat_level_mutex);
    return _bat_level;
}

bool Hal::isBatteryCharging(bool strict)
{
    if (!_pm1) {
        return false;
    }

    uint16_t vin_mv       = 0;
    uint8_t charge_status = 1;

    const auto vin_result = _pm1->readVin(&vin_mv);
    const auto chg_result = _pm1->gpioGetInput(PMG2_CHG_STAT, &charge_status);
    if (vin_result != M5PM1_OK || chg_result != M5PM1_OK) {
        return false;
    }

    const bool external_power_inserted = vin_mv > 4000;
    const bool charging_active         = charge_status == 0;

    if (strict) {
        return external_power_inserted && charging_active;
    }
    return external_power_inserted;
}
