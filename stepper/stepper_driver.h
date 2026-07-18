/**
 * @file stepper_driver.h
 * @brief Stepper motor driver with smooth acceleration (trapezoidal kinematic profile).
 *
 * This module implements low-level control of a unipolar stepper motor
 * (typically 28BYJ-48) with smooth acceleration and deceleration. Unlike
 * simple linear ramping with fixed steps, this driver uses a physical
 * kinematic model to calculate speed at each step.
 *
 * ## Kinematic Model
 *
 * Motor motion is divided into three phases (trapezoidal profile):
 *
 * ```
 * Speed (v)
 *   ^
 *   |     ___________________
 * vmax   /                   \
 *   |   /                     \
 *   |  /                       \
 *    /                         \
 *   | /                           \
 *   |/                             \
 *   +-------------------------------+---> steps (s)
 *   0   s_accel    s_cruise    s_decel   s_total
 * ```
 *
 * **Kinematic Profile (Trapezoidal/Triangular)**:
 * - **Phase 1 (Acceleration)**: Motor accelerates from `0` to `max_speed`
 *   according to given acceleration (`acceleration`).
 * - **Phase 2 (Cruise)**: Motor moves at constant `max_speed`.
 *   This phase might be missing if the move is too short (triangular profile).
 * - **Phase 3 (Deceleration)**: Motor decelerates from current speed to `0`
 *   according to given deceleration (`deceleration`).
 * - During calibration, `calibration_speed` and constant speed without acceleration is used.
 *
 * If the total number of steps is too small to reach max_speed,
 * the profile is triangular (without cruise phase).
 *
 * ## Timing
 *
 * The interval between steps is calculated as `dt = 1 / v(s)`, where v(s)
 * is current speed in steps per second. This naturally creates
 * smooth speed change without the need for discrete "ramp steps".
 *
 * @note Motor is controlled via shift register. This driver only
 *       determines timing and phase sequence, physical write to registers
 *       is handled by io/shift_register module.
 */

#ifndef STEPPER_DRIVER_H
#define STEPPER_DRIVER_H

#include <cstdint>

// ============================================================================
// --- STEPPER DRIVER API ---
// ============================================================================

/**
 * @brief Stepper motor state.
 */
enum StepperState : uint8_t {
    STEPPER_IDLE    = 0, ///< Motor idle, coils active or disabled
    STEPPER_MOVING  = 1, ///< Motor moving to target
    STEPPER_ARRIVED = 2  ///< Motor just reached target (one-shot state)
};

/**
 * @brief Stepper motor instance.
 *
 * Contains complete state of one motor including motion profile.
 * Does not contain info about calibration or characters — handled by SplitFlapDigit.
 */
struct StepperDriver {
    // --- Configuration (set before calling stepper_init) ---
    uint8_t  motor_bit_offset;  ///< Position of 4 coil bits in output shift register
    const uint8_t* coil_seq;    ///< Pointer to sequence of coil patterns
    uint8_t  coil_phases;       ///< Number of phases in sequence (4 or 8)
    uint16_t steps_per_rev;     ///< Steps per revolution

    // --- Motion parameters ---
    float max_speed;           ///< Maximum stepping speed [steps/s]
    float calibration_speed;   ///< Speed for calibration [steps/s]
    float acceleration;        ///< Acceleration [steps/s²]
    float deceleration;        ///< Deceleration [steps/s²]

    // --- Internal state (do not modify directly) ---
    StepperState state;         ///< Current motor state
    int32_t  current_step;      ///< Current absolute position [steps, 0..steps_per_rev-1]
    int32_t  target_step;       ///< Target absolute position [steps]
    int32_t  start_step;        ///< Position at start of movement
    int32_t  total_steps;       ///< Total number of steps for current move
    int32_t  steps_taken;       ///< Number of steps since start of movement

    float    current_speed;     ///< Current speed [steps/s]
    uint8_t  phase_index;       ///< Index in coil sequence [0..coil_phases-1]

    uint64_t last_step_us;      ///< Time of last step [µs]
    uint32_t last_move_ms;      ///< Time of last move [ms] (for sleep delay)
    bool     coils_powered;     ///< Whether coils are powered

    // --- Precalculated values for kinematics ---
    uint32_t decel_start_step; ///< Step where deceleration starts
    float two_a;               ///< 2 * acceleration (precalculated)
    float two_d;               ///< 2 * deceleration (precalculated)
    float peak_speed;          ///< Actually reached max speed in profile (can be < max_speed for short moves)

    // --- Diagnostics ---
    uint32_t slip_steps_accum; ///< Total |hall-sync correction| [steps] — mechanical slip indicator
};

/**
 * @brief Initializes stepper motor driver.
 *
 * Sets default state, calculates precalculated values.
 * Motor must have configuration values set (motor_bit_offset, coil_seq, etc.)
 * BEFORE calling this function.
 *
 * @param drv  Pointer to StepperDriver instance
 */
void stepper_init(StepperDriver* drv);

/**
 * @brief Sets target position and starts movement.
 *
 * Calculates kinematic profile (acceleration, cruise, deceleration)
 * and starts movement. Motor always moves forward (clockwise)
 * — if target is "behind" current position, it does a full revolution.
 * If the motor is already at the target, state goes directly to
 * STEPPER_ARRIVED (one-shot), so waiting callers always complete.
 *
 * @param drv          Pointer to StepperDriver
 * @param target_step  Target absolute position [0..steps_per_rev-1]
 */
void stepper_move_to(StepperDriver* drv, int32_t target_step);

/**
 * @brief Like stepper_move_to(), but adds full extra revolutions.
 *
 * With extra_revs > 0 the motor moves to the target the long way round:
 * the forward distance to the target plus extra_revs full revolutions.
 * A move to the current position with extra_revs > 0 performs exactly
 * extra_revs revolutions (used by slot-machine style animations and the
 * idle breathing spin).
 *
 * @param drv          Pointer to StepperDriver
 * @param target_step  Target absolute position [0..steps_per_rev-1]
 * @param extra_revs   Number of additional full revolutions
 */
void stepper_move_to_ex(StepperDriver* drv, int32_t target_step, uint8_t extra_revs);

/**
 * @brief Synchronizes current position with sensor on the fly.
 * If motor is moving, dynamically recalculates remaining distance.
 */
void stepper_sync_position(StepperDriver* drv, int32_t real_step);

/**
 * @brief Updates motor state (call periodically, ideally in main loop).
 *
 * Checks if required interval since last step has elapsed.
 * If so, performs one step and updates speed according
 * to kinematic profile.
 *
 * This function should be called as often as possible in main loop.
 * Calling frequency does not affect motor speed — that is controlled
 * entirely by calculated interval.
 *
 * @param drv  Pointer to StepperDriver
 */
void stepper_update(StepperDriver* drv);

/**
 * @brief Disables motor coils (energy saving).
 *
 * @warning Motor without powered coils won't hold position.
 *          Call only when motor is idle.
 *
 * @param drv  Pointer to StepperDriver
 */
void stepper_disable_coils(StepperDriver* drv);

/**
 * @brief Activates motor coils in current phase.
 *
 * @param drv  Pointer to StepperDriver
 */
void stepper_enable_coils(StepperDriver* drv);

/**
 * @brief Performs single motor step forward (without kinematics).
 *
 * Direct control for calibration. Does not affect state machine.
 * Step is performed immediately regardless of speed profile.
 *
 * @param drv  Pointer to StepperDriver
 */
void stepper_single_step(StepperDriver* drv);

/**
 * @brief Returns number of remaining steps to target.
 *
 * Useful for animation synchronization.
 *
 * @param drv  Pointer to StepperDriver
 * @return     Remaining steps (0 if motor is idle)
 */
int32_t stepper_remaining_steps(const StepperDriver* drv);

/**
 * @brief Estimates time (in ms) needed to travel given number of steps.
 *
 * Calculates time considering acceleration profile. Used
 * for ALL_FINISH_TOGETHER animation mode.
 *
 * @param drv    Pointer to StepperDriver
 * @param steps  Number of steps
 * @return       Estimated time [ms]
 */
uint32_t stepper_estimate_time_ms(const StepperDriver* drv, int32_t steps);

#endif // STEPPER_DRIVER_H
