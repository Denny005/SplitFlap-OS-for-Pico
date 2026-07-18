/**
 * @file splitflap_digit.cpp
 * @brief Implementation of split-flap digit with state machine.
 *
 * Digit lifecycle:
 * 1. **Calibration (CALIB_SEARCH)**: Motor turns slowly (calibration_speed).
 * 2. On hall sensor detection (edge), zero position is determined.
 *    Falling edge = magnet passing by sensor = known reference position.
 *    Upon detection, position is set to (steps_per_rev - magnet_offset).
 *
 * 2. **Calibration offset (CALIB_OFFSET)**: Motor moves to absolute position 0.
 *    This aligns the digit to the first character in the set (typically ' ' = space).
 *
 * 3. **Movement (MOVING)**: Stepper driver controls movement with smooth acceleration.
 *    Digit only monitors stepper driver state and upon reaching target
 *    updates current_flap_index and current_char.
 *
 * 4. **Idle state (IDLE)**: After sleep_delay_ms, coils are powered off
 *    to save energy.
 *
 * @note Hall sensor detects magnet on the rotor. Falling edge occurs
 *       when magnet enters sensor range (sensor output: HIGH → LOW).
 *       Pull-up resistor on the sensor input is required.
 *       Sensors are always read via input shift registers (74HC165).
 */

#include "splitflap_digit.h"
#include "../io/shift_register.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstring>
#include <cctype>

// The motor budget must see all digits to count how many are stepping
extern SplitFlapDigit g_all_digits[];
extern uint8_t g_num_active_digits;

// ============================================================================
// --- HELPER FUNCTIONS ---
// ============================================================================

/**
 * @brief Reads current hall sensor state via input shift register.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @return       Sensor state (true = magnet NOT present, false = magnet present)
 */
static bool read_sensor(const SplitFlapDigit* digit) {
    return shift_register_input_get_bit(digit->sensor_shift_bit);
}

/**
 * @brief Converts flap index to absolute position in steps.
 *
 * @param flap_index  Flap index [0..num_flaps-1]
 * @param num_flaps   Total number of flaps
 * @param steps_per_rev  Steps per revolution
 * @return            Absolute position [steps]
 */
static int32_t flap_to_step(int flap_index, int num_flaps, int steps_per_rev) {
    return (int32_t)((int64_t)flap_index * steps_per_rev / num_flaps);
}

/**
 * @brief True if this digit may start stepping under the power budget.
 *
 * Counts digits that are actively drawing motor current (moving and not
 * cooling, or calibrating). Calibration itself is never deferred — it
 * runs at low speed and the whole system waits for it anyway.
 *
 * @param self  The digit that wants to start (excluded from the count)
 */
static bool motor_budget_available(const SplitFlapDigit* self) {
    uint8_t cap = config_manager_get()->motor_guard.max_active_motors;
    if (cap == 0) return true; // unlimited

    int active = 0;
    for (int i = 0; i < g_num_active_digits; i++) {
        const SplitFlapDigit* d = &g_all_digits[i];
        if (d == self) continue;
        if ((d->state == DIGIT_MOVING && !d->cooling) ||
            d->state == DIGIT_CALIB_SEARCH || d->state == DIGIT_CALIB_OFFSET) {
            active++;
        }
    }
    return active < cap;
}

/**
 * @brief Updates the leaky-bucket thermal model of one digit.
 *
 * While the motor steps, heat_ms fills in real time; while it rests it
 * drains so that a full bucket (max_run_ms) empties in cooldown_s. When
 * full, the current move is paused with coils off; at half it resumes
 * with a fresh acceleration ramp toward the saved target.
 *
 * The 28BYJ-48's weak point is literally plastic — its internal gears and
 * the flap-drum hub — so this is a melt guard, not a luxury.
 */
static void update_motor_guard(SplitFlapDigit* digit, uint32_t now_ms) {
    const MotorGuardConfig* guard = &config_manager_get()->motor_guard;

    uint32_t dt = now_ms - digit->guard_update_ms;
    digit->guard_update_ms = now_ms;
    if (dt > 1000) dt = 1000; // first call / clock hiccup — don't jump

    bool running = (digit->state == DIGIT_MOVING && !digit->cooling) ||
                   digit->state == DIGIT_CALIB_SEARCH ||
                   digit->state == DIGIT_CALIB_OFFSET;

    if (running) digit->total_run_ms += dt;

    // A thermal pause is legitimate stillness — don't let it eat the
    // move watchdog budget
    if (digit->cooling) digit->move_deadline_ms += dt;

    if (guard->max_run_s == 0) {
        // Guard disabled — make sure a previously cooling digit resumes
        if (digit->cooling) {
            digit->cooling = false;
            stepper_move_to(&digit->stepper, digit->resume_target_step);
        }
        digit->heat_ms = 0.0f;
        return;
    }

    float max_heat = (float)guard->max_run_s * 1000.0f;

    if (running) {
        digit->heat_ms += (float)dt;
    } else {
        // Full bucket drains in cooldown_s
        float drain_rate = max_heat / ((float)guard->cooldown_s * 1000.0f);
        digit->heat_ms -= (float)dt * drain_rate;
        if (digit->heat_ms < 0.0f) digit->heat_ms = 0.0f;
    }

    if (!digit->cooling && digit->state == DIGIT_MOVING &&
        digit->heat_ms >= max_heat) {
        // Overheated — pause the move, coils off to cool.
        // Remaining extra revolutions of a multi-rev move are dropped;
        // the resume takes the direct route to the target.
        printf("[DIGIT %d] Thermal pause (%.0f s run)\n",
               digit->digit_index, digit->heat_ms / 1000.0f);
        digit->cooling = true;
        digit->resume_target_step = digit->stepper.target_step;
        digit->stepper.state = STEPPER_IDLE;
        stepper_disable_coils(&digit->stepper);
        digit->heat_ms = max_heat; // clamp
    } else if (digit->cooling && digit->heat_ms <= max_heat * 0.5f) {
        // Cooled down to half the budget — resume the interrupted move
        printf("[DIGIT %d] Thermal resume\n", digit->digit_index);
        digit->cooling = false;
        stepper_move_to(&digit->stepper, digit->resume_target_step);
    }
}

// ============================================================================
// --- DIGIT API — IMPLEMENTATION ---
// ============================================================================

void digit_init(SplitFlapDigit* digit, const DigitConfig* cfg,
                const char* charset,
                const MotionConfig* motion, const uint8_t* coil_seq,
                uint8_t coil_ph, uint8_t index) {
    // Copy configuration from DigitConfig.
    // steps_per_rev and magnet_offset are configured in FULL steps
    // (2048/rev for a 28BYJ-48). In half-step mode one stepper tick is one
    // of 8 coil phases = half a full step, so both scale by coil_ph/4.
    uint8_t step_scale = (coil_ph >= 4) ? coil_ph / 4 : 1;
    digit->magnet_offset = cfg->magnet_offset * step_scale;

    // Copy the assigned charset; flap count = number of code points.
    // An empty charset would make num_flaps a zero divisor — fall back
    // to a single blank flap.
    if (!charset || charset[0] == '\0') charset = " ";
    strncpy(digit->char_set, charset, sizeof(digit->char_set) - 1);
    digit->char_set[sizeof(digit->char_set) - 1] = '\0';
    int flaps = utf8_strlen(digit->char_set);
    digit->num_flaps = (flaps > 255) ? 255 : (uint8_t)flaps;

    digit->sleep_delay_ms = motion->sleep_delay_ms;
    digit->digit_index = index;

    // --- Auto-calculate motor bit offset and sensor bit from digit index ---
    // PCB layout: each PCB has 2 steppers + 2 sensors
    //   Even digit (index 0, 2, 4...): stepper 1 = bits 4-7, sensor 1 = bit 0
    //   Odd digit  (index 1, 3, 5...): stepper 2 = bits 0-3, sensor 2 = bit 1
    uint8_t pcb_index = index / 2;
    bool is_second_on_pcb = (index % 2) != 0;

    uint8_t motor_bit_offset;
    uint8_t sensor_shift_bit;

    if (is_second_on_pcb) {
        // Second stepper on PCB: outputs A,B,C,D = bits 0-3
        motor_bit_offset = pcb_index * 8 + 0;
        // Second sensor on PCB: port B = bit 1
        sensor_shift_bit = pcb_index * 8 + 1;
    } else {
        // First stepper on PCB: outputs E,F,G,H = bits 4-7
        motor_bit_offset = pcb_index * 8 + 4;
        // First sensor on PCB: port A = bit 0
        sensor_shift_bit = pcb_index * 8 + 0;
    }

    digit->sensor_shift_bit = sensor_shift_bit;

    // Initialize state
    digit->state = DIGIT_INIT;
    digit->current_flap_index = -1; // Unknown position
    strcpy(digit->current_char, "?");
    digit->target_char[0] = '\0';
    digit->last_sensor_state = true;
    digit->idle_since_ms = 0;
    digit->start_delay_ms = 0;
    digit->delay_start_ms = 0;
    digit->delay_active = false;
    digit->pending_extra_revs = 0;

    // Motor guard starts cold
    digit->heat_ms = 0.0f;
    digit->total_run_ms = 0;
    digit->guard_update_ms = to_ms_since_boot(get_absolute_time());
    digit->cooling = false;
    digit->resume_target_step = 0;
    digit->move_deadline_ms = 0;

    // Configure stepper driver
    digit->stepper.motor_bit_offset = motor_bit_offset;
    digit->stepper.coil_seq = coil_seq;
    digit->stepper.coil_phases = coil_ph;
    digit->stepper.steps_per_rev = cfg->steps_per_rev * step_scale;
    // Speeds/accelerations are configured in full steps/s(²) — scale to
    // stepper ticks so rotational speed is independent of step mode
    digit->stepper.max_speed = motion->max_speed * step_scale;
    digit->stepper.calibration_speed = motion->calibration_speed * step_scale;
    digit->stepper.acceleration = motion->acceleration * step_scale;
    digit->stepper.deceleration = motion->deceleration * step_scale;
    stepper_init(&digit->stepper);

    printf("[DIGIT %d] Initialized (PCB=%d, pos=%s, motor_offset=%d, sensor_bit=%d, flaps=%d)\n",
           index, pcb_index,
           is_second_on_pcb ? "2nd" : "1st",
           motor_bit_offset, sensor_shift_bit,
           digit->num_flaps);
}

void digit_calibrate(SplitFlapDigit* digit) {
    printf("[DIGIT %d] Calibration started\n", digit->digit_index);
    digit->state = DIGIT_CALIB_SEARCH;
    stepper_enable_coils(&digit->stepper);
    digit->stepper.coils_powered = true;
    digit->last_sensor_state = read_sensor(digit);
    digit->calib_steps_taken = 0;
}

void digit_move_to_flap(SplitFlapDigit* digit, int flap_index) {
    digit_move_to_flap_ex(digit, flap_index, 0);
}

void digit_move_to_flap_ex(SplitFlapDigit* digit, int flap_index, uint8_t extra_revs) {
    if (flap_index < 0 || flap_index >= digit->num_flaps) return;

    // Remember the character on the target flap
    const char* cp = utf8_at(digit->char_set, flap_index);
    utf8_copy_char(digit->target_char, cp);

    // Power budget full — queue as a zero-delay pending start instead;
    // digit_update() starts the move once a motor slot frees up
    if (digit->state != DIGIT_MOVING && !motor_budget_available(digit)) {
        digit->start_delay_ms = 0;
        digit->delay_start_ms = to_ms_since_boot(get_absolute_time());
        digit->delay_active = true;
        digit->pending_extra_revs = extra_revs;
        return;
    }

    int32_t target_step = flap_to_step(flap_index, digit->num_flaps,
                                       digit->stepper.steps_per_rev);
    stepper_move_to_ex(&digit->stepper, target_step, extra_revs);
    digit->state = DIGIT_MOVING;
    digit->delay_active = false;
    digit->pending_extra_revs = 0;

    // Move watchdog: a healthy move finishes near the kinematic estimate.
    // 3x + 5 s covers hall-sync corrections and loop jitter; a jammed drum
    // (slip endlessly re-extending the move) trips it and errors out.
    // The deadline is pushed forward while the thermal guard pauses the move.
    uint32_t est_ms = stepper_estimate_time_ms(&digit->stepper,
                                               digit->stepper.total_steps);
    digit->move_deadline_ms = to_ms_since_boot(get_absolute_time())
                              + est_ms * 3u + 5000u;
}

bool digit_step_next(SplitFlapDigit* digit) {
    if (digit->state != DIGIT_IDLE || digit->num_flaps == 0) return false;

    int next = (digit->current_flap_index >= 0)
               ? (digit->current_flap_index + 1) % digit->num_flaps
               : 0;
    digit_move_to_flap(digit, next);
    return true;
}

void digit_set_target(SplitFlapDigit* digit, const char* target, uint32_t delay_ms) {
    digit_set_target_ex(digit, target, delay_ms, 0);
}

void digit_set_target_ex(SplitFlapDigit* digit, const char* target,
                         uint32_t delay_ms, uint8_t extra_revs) {
    // Targets are only accepted when the position is known: not during
    // calibration, and not in INIT/ERROR (uncalibrated) state
    if (digit->state != DIGIT_IDLE && digit->state != DIGIT_MOVING) {
        return;
    }

    // Find character index (case-insensitive for ASCII)
    int target_index = digit_find_char_index(digit, target);
    if (target_index < 0) {
        printf("[DIGIT %d] Character '%s' not found in charset\n", digit->digit_index, target);
        return;
    }

    // If target is same as current position, do nothing — unless extra
    // revolutions are requested, then spin full circles back to it
    if (target_index == digit->current_flap_index && extra_revs == 0) return;

    if (delay_ms > 0) {
        // Delayed start (for animations) — store the target character,
        // it is resolved to a flap index when the delay expires
        utf8_copy_char(digit->target_char, utf8_at(digit->char_set, target_index));
        digit->start_delay_ms = delay_ms;
        digit->delay_start_ms = to_ms_since_boot(get_absolute_time());
        digit->delay_active = true;
        digit->pending_extra_revs = extra_revs;
    } else {
        // Immediate start
        digit_move_to_flap_ex(digit, target_index, extra_revs);
    }
}

void digit_update(SplitFlapDigit* digit) {
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // --- Thermal model (leaky bucket) + cooldown pause/resume ---
    update_motor_guard(digit, now_ms);

    // --- Check delayed start ---
    if (digit->delay_active) {
        if ((now_ms - digit->delay_start_ms) >= digit->start_delay_ms &&
            motor_budget_available(digit)) {
            // Delay expired and a motor slot is free — start movement
            digit->delay_active = false;
            uint8_t revs = digit->pending_extra_revs;
            digit->pending_extra_revs = 0;
            int target_index = digit_find_char_index(digit, digit->target_char);
            if (target_index >= 0) {
                digit_move_to_flap_ex(digit, target_index, revs);
            }
        }
        // While waiting for delay or a budget slot, do nothing else
        if (digit->delay_active) return;
    }

    // --- Read hall sensor ---
    bool current_sensor = read_sensor(digit);
    bool falling_edge = (!current_sensor && digit->last_sensor_state);
    digit->last_sensor_state = current_sensor;

    // --- Magnet detection (zero crossing) ---
    if (falling_edge) {
        // Magnet detected — set reference position
        int32_t ref_step = (digit->stepper.steps_per_rev - digit->magnet_offset)
                           % digit->stepper.steps_per_rev;
        stepper_sync_position(&digit->stepper, ref_step);

        if (digit->state == DIGIT_CALIB_SEARCH) {
            printf("[DIGIT %d] Magnet found! Moving to position 0...\n", digit->digit_index);
            // Switch to CALIB_OFFSET — move to position 0
            stepper_move_to(&digit->stepper, 0);
            digit->state = DIGIT_CALIB_OFFSET;
        }
    }

    // --- State machine ---
    switch (digit->state) {
        case DIGIT_INIT:
            // Wait for calibrate()
            break;

        case DIGIT_CALIB_SEARCH:
            // Slow turning — searching for magnet
            {
                uint64_t now_us = time_us_64();
                // Interval for slow turning: use calibration_speed
                uint64_t interval_us = (uint64_t)(1000000.0f / digit->stepper.calibration_speed);
                if ((now_us - digit->stepper.last_step_us) >= interval_us) {
                    digit->stepper.last_step_us = now_us;
                    stepper_single_step(&digit->stepper);
                    digit->calib_steps_taken++;

                    // Protection against infinite calibration (timeout after 2 revolutions)
                    if (digit->calib_steps_taken > (uint32_t)(2 * digit->stepper.steps_per_rev)) {
                        printf("[DIGIT %d] ERROR: Magnet not found! Transitioning to ERROR state.\n", digit->digit_index);
                        digit->state = DIGIT_ERROR;
                        stepper_disable_coils(&digit->stepper);
                    }
                }
            }
            break;

        case DIGIT_CALIB_OFFSET:
        case DIGIT_MOVING:
            // Thermal cooldown — the move is parked (coils off) until the
            // guard resumes it; nothing to step meanwhile
            if (digit->cooling) break;

            // Move watchdog — a move that runs way past its kinematic
            // estimate means the drum is jammed or slipping so badly the
            // hall sync keeps re-extending it. Stop instead of grinding
            // (and heating) the motor forever; recalibration clears ERROR.
            if (digit->state == DIGIT_MOVING &&
                (int32_t)(now_ms - digit->move_deadline_ms) > 0) {
                printf("[DIGIT %d] ERROR: move timed out (target '%s', "
                       "%ld steps left) — jammed or slipping\n",
                       digit->digit_index, digit->target_char,
                       (long)stepper_remaining_steps(&digit->stepper));
                digit->stepper.state = STEPPER_IDLE;
                stepper_disable_coils(&digit->stepper);
                digit->state = DIGIT_ERROR;
                break;
            }

            // Stepper driver handles movement
            stepper_update(&digit->stepper);

            // Check if target is reached
            if (digit->stepper.state == STEPPER_ARRIVED) {
                digit->stepper.state = STEPPER_IDLE;

                // Update flap index and displayed character
                int32_t step = digit->stepper.current_step;
                // Rounding to nearest integer to prevent off-by-one truncation errors
                digit->current_flap_index = (int16_t)(((int64_t)step * digit->num_flaps + (digit->stepper.steps_per_rev / 2))
                                                      / digit->stepper.steps_per_rev);
                if (digit->current_flap_index >= digit->num_flaps) {
                    digit->current_flap_index = 0;
                }

                const char* cp = utf8_at(digit->char_set, digit->current_flap_index);
                if (cp) {
                    utf8_copy_char(digit->current_char, cp);
                }

                digit->state = DIGIT_IDLE;
                digit->idle_since_ms = now_ms;

                printf("[DIGIT %d] Target reached: '%s' (flap=%d)\n",
                       digit->digit_index, digit->current_char, digit->current_flap_index);
            }
            break;

        case DIGIT_IDLE:
            // Power off coils after delay
            if (digit->stepper.coils_powered &&
                (now_ms - digit->idle_since_ms) >= digit->sleep_delay_ms) {
                stepper_disable_coils(&digit->stepper);
            }
            break;
    }
}

const char* digit_get_current_char(const SplitFlapDigit* digit) {
    return digit->current_char;
}

bool digit_is_idle(const SplitFlapDigit* digit) {
    return (digit->state == DIGIT_IDLE) && !digit->delay_active;
}

bool digit_is_active(const SplitFlapDigit* digit) {
    switch (digit->state) {
        case DIGIT_CALIB_SEARCH:
        case DIGIT_CALIB_OFFSET:
            return true;
        case DIGIT_MOVING:
            // A digit parked for thermal cooldown has its coils off and
            // must not keep the register outputs (and thus power) enabled
            return !digit->cooling || digit->stepper.coils_powered;
        default:
            return digit->delay_active || digit->stepper.coils_powered;
    }
}

int32_t digit_remaining_steps(const SplitFlapDigit* digit) {
    return stepper_remaining_steps(&digit->stepper);
}

uint32_t digit_estimate_move_time(const SplitFlapDigit* digit, const char* target) {
    int target_index = digit_find_char_index(digit, target);
    if (target_index < 0 || target_index == digit->current_flap_index) return 0;

    int32_t target_step = flap_to_step(target_index, digit->num_flaps,
                                       digit->stepper.steps_per_rev);
    int32_t distance = target_step - digit->stepper.current_step;
    if (distance <= 0) distance += digit->stepper.steps_per_rev;

    return stepper_estimate_time_ms(&digit->stepper, distance);
}

int digit_find_char_index(const SplitFlapDigit* digit, const char* c) {
    if (!c || !*c) return -1;
    const char* p = digit->char_set;
    int idx = 0;
    while (*p && idx < digit->num_flaps) {
        if (utf8_char_eq_ci(p, c)) return idx;
        p += utf8_seq_len(*p);
        idx++;
    }
    return -1;
}
