/**
 * @file stepper_driver.cpp
 * @brief Implementation of stepper motor driver with smooth kinematic acceleration.
 *
 * Key calculation — speed at position s:
 *
 * In acceleration phase:
 *   v(s) = sqrt(v_min² + 2·a·s)
 *
 * In deceleration phase:
 *   v(s) = sqrt(v_min² + 2·d·(s_total - s))
 *
 * Where:
 *   s = number of steps since move start (steps_taken)
 *   a = acceleration [steps/s²]
 *   d = deceleration [steps/s²]
 *   v_min = minimum speed [steps/s]
 *
 * Interval between steps:
 *   dt = 1.0 / v(s) [seconds]
 *   dt_us = 1000000.0 / v(s) [microseconds]
 *
 * Deceleration switch point (decel_start_step):
 *   If motor can reach max_speed:
 *     s_accel = (v_max² - v_min²) / (2·a)
 *     s_decel = (v_max² - v_min²) / (2·d)
 *     decel_start = total_steps - s_decel
 *   If not (triangular profile):
 *     decel_start = (total_steps · a) / (a + d)
 */

#include "stepper_driver.h"
#include "../io/shift_register.h"
#include "pico/stdlib.h"
#include <cmath>
#include <cstdio>

// ============================================================================
// --- KINEMATIC CALCULATIONS ---
// ============================================================================

/**
 * @brief Precalculates kinematic profile for given movement.
 *
 * Determines whether movement will be trapezoidal (with cruise phase)
 * or triangular (motor won't reach max_speed). Sets decel_start_step
 * and peak_speed.
 *
 * @param drv  Pointer to StepperDriver
 */
static void compute_motion_profile(StepperDriver* drv) {
    // Precalculated constants
    drv->two_a = 2.0f * drv->acceleration;
    drv->two_d = 2.0f * drv->deceleration;

    if (drv->total_steps <= 0) {
        drv->decel_start_step = 0;
        drv->peak_speed = 0.0f;
        return;
    }

    // Number of steps needed for acceleration from 0 to max
    float v_max_sq = drv->max_speed * drv->max_speed;
    float s_accel = v_max_sq / drv->two_a;
    float s_decel = v_max_sq / drv->two_d;

    if (s_accel + s_decel <= (float)drv->total_steps) {
        // Trapezoidal profile — motor reaches max_speed
        drv->decel_start_step = drv->total_steps - (uint32_t)s_decel;
        drv->peak_speed = drv->max_speed;
    } else {
        // Triangular profile — motor won't reach max_speed
        // Switch point: s_switch = total * a / (a + d)
        float s_switch = (float)drv->total_steps * drv->acceleration
                         / (drv->acceleration + drv->deceleration);
        drv->decel_start_step = (uint32_t)s_switch;

        // Actual achievable peak speed
        float v_peak_sq = drv->two_a * s_switch;
        drv->peak_speed = (v_peak_sq > 0) ? sqrtf(v_peak_sq) : 0.0f;
    }
}

/**
 * @brief Calculates current speed based on position in motion profile.
 *
 * @param drv  Pointer to StepperDriver
 * @return     Current speed [steps/s]
 */
static float compute_current_speed(const StepperDriver* drv) {
    if (drv->total_steps <= 0) return drv->calibration_speed;

    float speed;
    float s_math;

    if ((uint32_t)drv->steps_taken < drv->decel_start_step) {
        // Acceleration or cruise phase
        s_math = (drv->steps_taken == 0) ? 0.25f : (float)drv->steps_taken;
        float v_sq = drv->two_a * s_math;
        speed = sqrtf(v_sq);
        // Cap at peak speed (for trapezoidal profile = max_speed)
        if (speed > drv->peak_speed) speed = drv->peak_speed;
    } else {
        // Deceleration phase
        int32_t steps_remaining = drv->total_steps - drv->steps_taken;
        if (steps_remaining <= 0) steps_remaining = 0;
        s_math = (steps_remaining <= 1) ? 0.25f : (float)steps_remaining;
        float v_sq = drv->two_d * s_math;
        speed = sqrtf(v_sq);
        if (speed > drv->peak_speed) speed = drv->peak_speed;
    }

    return speed;
}

// ============================================================================
// --- STEPPER DRIVER — IMPLEMENTATION ---
// ============================================================================

void stepper_init(StepperDriver* drv) {
    drv->state = STEPPER_IDLE;
    drv->current_step = 0;
    drv->target_step = 0;
    drv->start_step = 0;
    drv->total_steps = 0;
    drv->steps_taken = 0;
    drv->current_speed = 0.0f;
    drv->phase_index = 0;
    drv->last_step_us = time_us_64();
    drv->last_move_ms = to_ms_since_boot(get_absolute_time());
    drv->coils_powered = false;
    drv->decel_start_step = 0;
    drv->two_a = 2.0f * drv->acceleration;
    drv->two_d = 2.0f * drv->deceleration;
    drv->peak_speed = 0.0f;
    drv->slip_steps_accum = 0;
}

void stepper_move_to(StepperDriver* drv, int32_t target_step) {
    stepper_move_to_ex(drv, target_step, 0);
}

void stepper_move_to_ex(StepperDriver* drv, int32_t target_step, uint8_t extra_revs) {
    // Normalize target into [0, steps_per_rev) range
    target_step = target_step % drv->steps_per_rev;
    if (target_step < 0) target_step += drv->steps_per_rev;

    // Already at target — report arrival so callers waiting for
    // STEPPER_ARRIVED (digit state machine) complete instead of hanging
    if (target_step == drv->current_step && extra_revs == 0) {
        drv->target_step = target_step;
        drv->total_steps = 0;
        drv->steps_taken = 0;
        drv->state = STEPPER_ARRIVED;
        return;
    }

    drv->target_step = target_step;
    drv->start_step = drv->current_step;

    // Calculate distance — always forward (clockwise)
    drv->total_steps = target_step - drv->current_step;
    if (drv->total_steps < 0 || (drv->total_steps == 0 && extra_revs == 0)) {
        drv->total_steps += drv->steps_per_rev; // Full revolution around
    }
    drv->total_steps += (int32_t)extra_revs * drv->steps_per_rev;

    drv->steps_taken = 0;
    drv->current_speed = 0.0f;

    // Precalculate kinematic profile
    compute_motion_profile(drv);

    // Power coils and start moving
    drv->coils_powered = true;
    drv->state = STEPPER_MOVING;
    drv->last_step_us = time_us_64();
}

void stepper_sync_position(StepperDriver* drv, int32_t real_step) {
    if (drv->state == STEPPER_MOVING) {
        // Base distance to target from real position (within one revolution)
        int32_t distance_to_go = drv->target_step - real_step;
        if (distance_to_go < 0) distance_to_go += drv->steps_per_rev;

        // Multi-revolution moves pass the target several times; keep the
        // whole revolutions of the planned remaining distance and only
        // correct the sub-revolution part, so extra revolutions survive
        // a mid-move magnet sync
        int32_t expected_remaining = drv->total_steps - drv->steps_taken;
        int32_t revs = (expected_remaining - distance_to_go
                        + drv->steps_per_rev / 2) / drv->steps_per_rev;
        if (revs > 0) distance_to_go += revs * drv->steps_per_rev;

        drv->current_step = real_step;

        // Dynamically adjust steps_taken — and record how large the
        // correction was: repeated big corrections mean the flap drum is
        // slipping mechanically (diagnostics, shown in the Web UI)
        if (distance_to_go <= drv->total_steps) {
            int32_t new_taken = drv->total_steps - distance_to_go;
            int32_t slip = new_taken - drv->steps_taken;
            drv->slip_steps_accum += (uint32_t)(slip < 0 ? -slip : slip);
            drv->steps_taken = new_taken;
        } else {
            drv->slip_steps_accum +=
                (uint32_t)(distance_to_go - (drv->total_steps - drv->steps_taken));
            drv->total_steps = drv->steps_taken + distance_to_go;
        }
    } else {
        drv->current_step = real_step;
    }
}

void stepper_update(StepperDriver* drv) {
    if (drv->state != STEPPER_MOVING) return;

    uint64_t now_us = time_us_64();

    // Calculate required interval from current speed
    drv->current_speed = compute_current_speed(drv);
    // Floor at 1 step/s — guards against division by zero if config
    // contains degenerate speed/acceleration values
    if (drv->current_speed < 1.0f) drv->current_speed = 1.0f;
    uint64_t step_interval_us = (uint64_t)(1000000.0f / drv->current_speed);

    // Minimum interval — protection against too high speed
    if (step_interval_us < 500) step_interval_us = 500;

    // Check if time has passed for next step
    if ((now_us - drv->last_step_us) < step_interval_us) return;

    drv->last_step_us = now_us;
    drv->last_move_ms = to_ms_since_boot(get_absolute_time());

    // Perform step — shift coil phase
    drv->phase_index = (drv->phase_index + 1) % drv->coil_phases;
    uint8_t pattern = drv->coil_seq[drv->phase_index];
    shift_register_set_motor_bits(drv->motor_bit_offset, pattern);

    // Update position
    drv->current_step = (drv->current_step + 1) % drv->steps_per_rev;
    drv->steps_taken++;

    // Check if target is reached
    if (drv->steps_taken >= drv->total_steps) {
        drv->current_step = drv->target_step; // Exact correction
        drv->state = STEPPER_ARRIVED;
        drv->current_speed = 0.0f;
    }
}

void stepper_disable_coils(StepperDriver* drv) {
    shift_register_set_motor_bits(drv->motor_bit_offset, 0x00);
    drv->coils_powered = false;
}

void stepper_enable_coils(StepperDriver* drv) {
    uint8_t pattern = drv->coil_seq[drv->phase_index];
    shift_register_set_motor_bits(drv->motor_bit_offset, pattern);
    drv->coils_powered = true;
}

void stepper_single_step(StepperDriver* drv) {
    drv->phase_index = (drv->phase_index + 1) % drv->coil_phases;
    uint8_t pattern = drv->coil_seq[drv->phase_index];
    shift_register_set_motor_bits(drv->motor_bit_offset, pattern);
    drv->coils_powered = true;

    // Update position (not using kinematics)
    drv->current_step = (drv->current_step + 1) % drv->steps_per_rev;
}

int32_t stepper_remaining_steps(const StepperDriver* drv) {
    if (drv->state != STEPPER_MOVING) return 0;
    int32_t remaining = drv->total_steps - drv->steps_taken;
    return (remaining > 0) ? remaining : 0;
}

uint32_t stepper_estimate_time_ms(const StepperDriver* drv, int32_t steps) {
    if (steps <= 0) return 0;

    // Simulate motion profile for time estimation (with initial speed 0)
    float v_max_sq = drv->max_speed * drv->max_speed;
    float two_a = 2.0f * drv->acceleration;
    float two_d = 2.0f * drv->deceleration;

    float s_accel = v_max_sq / two_a;
    float s_decel = v_max_sq / two_d;

    float total_time = 0.0f;

    if (s_accel + s_decel <= (float)steps) {
        // Trapezoidal profile
        // Acceleration time: t_a = v_max / a
        float t_accel = drv->max_speed / drv->acceleration;
        // Deceleration time: t_d = v_max / d
        float t_decel = drv->max_speed / drv->deceleration;
        // Cruise time: s_cruise / v_max
        float s_cruise = (float)steps - s_accel - s_decel;
        float t_cruise = s_cruise / drv->max_speed;

        total_time = t_accel + t_cruise + t_decel;
    } else {
        // Triangular profile
        float s_switch = (float)steps * drv->acceleration / (drv->acceleration + drv->deceleration);
        float v_peak_sq = two_a * s_switch;
        float v_peak = sqrtf(v_peak_sq > 0 ? v_peak_sq : 0.0f);

        float t_accel = v_peak / drv->acceleration;
        float t_decel = v_peak / drv->deceleration;
        total_time = t_accel + t_decel;
    }

    return (uint32_t)(total_time * 1000.0f);
}
