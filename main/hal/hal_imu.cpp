/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "utils/settings/settings.h"
#include <mooncake_log.h>
#include <bmi270_bmm150.h>
#include <cmath>
#include <atomic>

#ifndef BMI2_I2C_PRIM_ADDR
#define BMI2_I2C_PRIM_ADDR 0x68
#endif

static const std::string_view _tag        = "HAL-IMU";
static bmi270_bmm150_handle_t _imu_sensor = NULL;

namespace {

std::atomic<bool> _lift_to_wake_enabled{true};
bool _imu_active_mode        = false;
bool _imu_motion_wake_armed  = false;

// Reference gravity vector captured when entering standby (used to reject face-down/sideways backpack jolts)
bool _ref_gravity_valid = false;
float _ref_ax           = 0.0f;
float _ref_ay           = 0.0f;
float _ref_az           = 1.0f;

// Backpack / continuous-walking anti-false-wake state machine:
// If motion wakes the screen multiple times without any touch or button interaction,
// temporarily suppress motion wake until the user interacts via button or cooldown expires.
uint8_t _unacknowledged_motion_wakes = 0;
bool _last_wake_was_motion           = false;
bool _had_interaction_since_wake     = true;
uint32_t _motion_cooldown_until_ms   = 0;

constexpr uint8_t _max_unacknowledged_wakes = 2;
constexpr uint32_t _backpack_cooldown_ms    = 5 * 60 * 1000;  // 5 minutes cooldown if carried in a bag

void configure_imu_ultra_low_power(bool enable_any_motion)
{
    if (_imu_sensor == NULL) {
        return;
    }

    struct bmi2_dev* dev = &_imu_sensor->bmi2;

    // Unmap high-frequency DRDY interrupt from INT1 so it never chatters PMG0/GPIO12
    bmi2_map_data_int(BMI2_DRDY_INT, BMI2_INT_NONE, dev);

    // Disable gyroscope and auxiliary magnetometer I2C interface (~600 uA saved)
    const uint8_t disable_list[] = {BMI2_GYRO, BMI2_AUX, BMI2_ANY_MOTION};
    bmi270_sensor_disable(disable_list, 3, dev);

    if (!enable_any_motion) {
        const uint8_t acc_dis[] = {BMI2_ACCEL};
        bmi270_sensor_disable(acc_dis, 1, dev);
        bmi2_set_adv_power_save(BMI2_ENABLE, dev);
        _imu_active_mode       = false;
        _imu_motion_wake_armed = false;
        return;
    }

    // Configure accelerometer for ultra-low-power duty-cycled sampling (~15-25 uA with APS)
    struct bmi2_sens_config acc_cfg = {};
    acc_cfg.type                    = BMI2_ACCEL;
    if (bmi270_get_sensor_config(&acc_cfg, 1, dev) == BMI2_OK) {
        acc_cfg.cfg.acc.odr         = BMI2_ACC_ODR_25HZ;
        acc_cfg.cfg.acc.bwp         = BMI2_ACC_RES_AVG16;
        acc_cfg.cfg.acc.filter_perf = BMI2_POWER_OPT_MODE;
        acc_cfg.cfg.acc.range       = BMI2_ACC_RANGE_4G;
        bmi270_set_sensor_config(&acc_cfg, 1, dev);
    }

    // Configure Any-Motion for desktop pick-up detection:
    // threshold: 1 LSB = 0.488 mg -> 0x90 (144) ~= 70 mg (ignores table/keyboard micro-vibrations, catches pick-up)
    // duration:  1 LSB = 20 ms    -> 3           = 60 ms sustained slope
    struct bmi2_sens_config any_cfg = {};
    any_cfg.type                    = BMI2_ANY_MOTION;
    if (bmi270_get_sensor_config(&any_cfg, 1, dev) == BMI2_OK) {
        any_cfg.cfg.any_motion.duration  = 3;
        any_cfg.cfg.any_motion.threshold = 0x90;
        any_cfg.cfg.any_motion.select_x  = BMI2_ENABLE;
        any_cfg.cfg.any_motion.select_y  = BMI2_ENABLE;
        any_cfg.cfg.any_motion.select_z  = BMI2_ENABLE;
        bmi270_set_sensor_config(&any_cfg, 1, dev);
    }

    // Configure INT1 as active-low push-pull pulse so PMG0 sees a clean falling edge
    struct bmi2_int_pin_config pin_cfg = {};
    pin_cfg.pin_type                   = BMI2_INT1;
    pin_cfg.int_latch                  = BMI2_INT_NON_LATCH;
    pin_cfg.pin_cfg[0].lvl             = BMI2_INT_ACTIVE_LOW;
    pin_cfg.pin_cfg[0].od              = BMI2_INT_PUSH_PULL;
    pin_cfg.pin_cfg[0].output_en       = BMI2_INT_OUTPUT_ENABLE;
    pin_cfg.pin_cfg[0].input_en        = BMI2_INT_INPUT_DISABLE;
    bmi2_set_int_pin_config(&pin_cfg, dev);

    const uint8_t enable_list[] = {BMI2_ACCEL, BMI2_ANY_MOTION};
    bmi270_sensor_enable(enable_list, 2, dev);

    // Capture resting gravity vector right before entering APS
    float rx = 0.0f, ry = 0.0f, rz = 0.0f;
    if (bmi270_bmm150_sensor_read_acceleration(_imu_sensor, &ry, &rx, &rz) == ESP_OK) {
        _ref_ax            = rx;
        _ref_ay            = ry;
        _ref_az            = rz;
        _ref_gravity_valid = true;
    } else {
        _ref_gravity_valid = false;
    }

    // Clear any stale interrupt status before mapping to INT1
    uint16_t dummy_status = 0;
    bmi2_get_int_status(&dummy_status, dev);

    struct bmi2_sens_int_config feat_int = {.type = BMI2_ANY_MOTION, .hw_int_pin = BMI2_INT1};
    bmi270_map_feat_int(&feat_int, 1, dev);

    // Enable BMI270 Advanced Power Save (APS) for uA-level standby current
    bmi2_set_adv_power_save(BMI2_ENABLE, dev);

    _imu_active_mode       = false;
    _imu_motion_wake_armed = true;
}

void ensure_imu_active_6axis()
{
    if (_imu_sensor == NULL || _imu_active_mode) {
        return;
    }

    struct bmi2_dev* dev = &_imu_sensor->bmi2;

    bmi2_set_adv_power_save(BMI2_DISABLE, dev);

    struct bmi2_sens_int_config unmap_int = {.type = BMI2_ANY_MOTION, .hw_int_pin = BMI2_INT_NONE};
    bmi270_map_feat_int(&unmap_int, 1, dev);

    const uint8_t dis_any[] = {BMI2_ANY_MOTION};
    bmi270_sensor_disable(dis_any, 1, dev);

    struct bmi2_sens_config sens_cfg[2] = {};
    sens_cfg[0].type                    = BMI2_ACCEL;
    sens_cfg[0].cfg.acc.bwp             = BMI2_ACC_OSR2_AVG2;
    sens_cfg[0].cfg.acc.odr             = BMI2_ACC_ODR_100HZ;
    sens_cfg[0].cfg.acc.filter_perf     = BMI2_PERF_OPT_MODE;
    sens_cfg[0].cfg.acc.range           = BMI2_ACC_RANGE_4G;

    sens_cfg[1].type                = BMI2_GYRO;
    sens_cfg[1].cfg.gyr.filter_perf = BMI2_PERF_OPT_MODE;
    sens_cfg[1].cfg.gyr.noise_perf  = BMI2_POWER_OPT_MODE;
    sens_cfg[1].cfg.gyr.bwp         = BMI2_GYR_OSR2_MODE;
    sens_cfg[1].cfg.gyr.odr         = BMI2_GYR_ODR_100HZ;
    sens_cfg[1].cfg.gyr.range       = BMI2_GYR_RANGE_2000;
    sens_cfg[1].cfg.gyr.ois_range   = BMI2_GYR_OIS_2000;

    bmi270_set_sensor_config(sens_cfg, 2, dev);

    const uint8_t enable_list[] = {BMI2_ACCEL, BMI2_GYRO};
    bmi270_sensor_enable(enable_list, 2, dev);

    _imu_active_mode       = true;
    _imu_motion_wake_armed = false;
}

}  // namespace

void Hal::setLiftToWakeEnabled(bool enabled, bool saveToSettings)
{
    _lift_to_wake_enabled.store(enabled, std::memory_order_release);
    if (saveToSettings) {
        Settings settings(std::string(Hal::SettingsNs), true);
        settings.SetBool("lift_wake", enabled);
        mclog::tagInfo(_tag, "lift-to-wake saved to settings: {}", enabled);
    }
}

bool Hal::getLiftToWakeEnabled(bool loadFromSettings)
{
    if (loadFromSettings) {
        Settings settings(std::string(Hal::SettingsNs), false);
        const bool val = settings.GetBool("lift_wake", true);
        _lift_to_wake_enabled.store(val, std::memory_order_release);
        mclog::tagInfo(_tag, "lift-to-wake loaded from settings: {}", val);
    }
    return _lift_to_wake_enabled.load(std::memory_order_acquire);
}

void Hal::imu_init()
{
    mclog::tagInfo(_tag, "init");

    getLiftToWakeEnabled(true);

    bmi270_bmm150_config_t sensor_conf = {
        .i2c_addr        = BMI2_I2C_PRIM_ADDR,
        .config_file_ptr = NULL,
        .mode            = BOSCH_ACCELEROMETER_ONLY,
    };

    if (bmi270_bmm150_sensor_create(_i2c_bus, &_imu_sensor, &sensor_conf) != ESP_OK) {
        mclog::tagError(_tag, "init failed");
        _imu_sensor = NULL;
        return;
    }

    // Keep Gyro & Aux off by default when not in the IMU visualizer app (~650 uA saved during normal clock UI)
    configure_imu_ultra_low_power(false);
}

void Hal::imu_enter_standby(bool enableMotionWake)
{
    if (_imu_sensor == NULL) {
        return;
    }

    // Track unacknowledged motion wakes to detect continuous jostling inside a backpack
    if (_last_wake_was_motion && !_had_interaction_since_wake) {
        _unacknowledged_motion_wakes++;
        if (_unacknowledged_motion_wakes >= _max_unacknowledged_wakes) {
            _motion_cooldown_until_ms = millis() + _backpack_cooldown_ms;
            mclog::tagInfo(_tag, "backpack anti-false-wake triggered ({}x unacknowledged), muting motion wake for {}s",
                           _unacknowledged_motion_wakes, _backpack_cooldown_ms / 1000);
        }
    }
    _last_wake_was_motion = false;

    bool should_arm = enableMotionWake;
    if (should_arm && _motion_cooldown_until_ms != 0) {
        if (static_cast<int32_t>(millis() - _motion_cooldown_until_ms) < 0) {
            should_arm = false;
        } else {
            _motion_cooldown_until_ms    = 0;
            _unacknowledged_motion_wakes = 0;
        }
    }

    configure_imu_ultra_low_power(should_arm);
}

void Hal::imu_exit_standby()
{
    if (_imu_sensor == NULL) {
        return;
    }
    // Keep IMU in low-power idle during normal UI; updateImuData() lazily enables 6-axis when AppImu runs
    configure_imu_ultra_low_power(false);
}

void Hal::releaseImuActiveMode()
{
    if (!isScreenSleeping()) {
        imu_exit_standby();
    }
}

void Hal::imu_note_user_interaction()
{
    _had_interaction_since_wake  = true;
    _unacknowledged_motion_wakes = 0;
    _motion_cooldown_until_ms    = 0;
}

bool Hal::imu_check_motion_wake()
{
    if (_imu_sensor == NULL || !_imu_motion_wake_armed) {
        return false;
    }

    struct bmi2_dev* dev = &_imu_sensor->bmi2;

    uint16_t int_status = 0;
    if (bmi2_get_int_status(&int_status, dev) != BMI2_OK) {
        return false;
    }
    if ((int_status & BMI270_ANY_MOT_STATUS_MASK) == 0) {
        return false;
    }

    // Temporarily exit APS to read clean accelerometer posture (~2ms, panel still dark)
    bmi2_set_adv_power_save(BMI2_DISABLE, dev);

    float ax = 0.0f, ay = 0.0f, az = 0.0f;
    bool read_ok = (bmi270_bmm150_sensor_read_acceleration(_imu_sensor, &ay, &ax, &az) == ESP_OK);

    if (!read_ok) {
        bmi2_set_adv_power_save(BMI2_ENABLE, dev);
        return false;
    }

    const float norm = std::sqrt(ax * ax + ay * ay + az * az);

    // Filter 1: Reject violent free-fall / walking impact spikes in a backpack (|g| far from 1.0g)
    // Normal human desktop pick-up or tilt stays smoothly within [0.55g, 1.55g].
    if (norm < 0.55f || norm > 1.55f) {
        mclog::tagInfo(_tag, "motion wake rejected: impact/jolt norm={:.2f}g", norm);
        bmi2_set_adv_power_save(BMI2_ENABLE, dev);
        return false;
    }

    // Filter 2: Reject upside-down / face-down orientation (az < -0.25g means screen facing downward)
    if (az < -0.25f) {
        mclog::tagInfo(_tag, "motion wake rejected: face-down az={:.2f}g", az);
        bmi2_set_adv_power_save(BMI2_ENABLE, dev);
        return false;
    }

    // Filter 3: Require viewing-friendly posture OR meaningful attitude shift from resting state
    // On a desk, screen faces up (az >= 0.25g) or tilted toward user (|ax|,|ay| <= 0.95g).
    bool valid_posture = (az >= 0.20f);
    if (!valid_posture && _ref_gravity_valid) {
        const float dx    = ax - _ref_ax;
        const float dy    = ay - _ref_ay;
        const float dz    = az - _ref_az;
        const float delta = std::sqrt(dx * dx + dy * dy + dz * dz);
        valid_posture     = (delta >= 0.18f && az >= -0.05f);
    }

    if (!valid_posture) {
        mclog::tagInfo(_tag, "motion wake rejected: non-viewing posture ({:.2f}, {:.2f}, {:.2f})", ax, ay, az);
        bmi2_set_adv_power_save(BMI2_ENABLE, dev);
        return false;
    }

    mclog::tagInfo(_tag, "lift-to-wake accepted: accel=({:.2f}, {:.2f}, {:.2f}) norm={:.2f}g", ax, ay, az, norm);
    _last_wake_was_motion       = true;
    _had_interaction_since_wake = false;
    return true;
}

void Hal::updateImuData()
{
    if (_imu_sensor != NULL) {
        ensure_imu_active_6axis();
        int available = 0;
        if (bmi270_bmm150_sensor_acceleration_available(_imu_sensor, &available) == ESP_OK && available > 0) {
            bmi270_bmm150_sensor_read_acceleration(_imu_sensor, &_imu_data.accelY, &_imu_data.accelX,
                                                   &_imu_data.accelZ);
        }
        if (bmi270_bmm150_sensor_gyroscope_available(_imu_sensor, &available) == ESP_OK && available > 0) {
            bmi270_bmm150_sensor_read_gyroscope(_imu_sensor, &_imu_data.gyroY, &_imu_data.gyroX, &_imu_data.gyroZ);
        }
    } else {
        mclog::tagError(_tag, "imu invalid");
    }
}
