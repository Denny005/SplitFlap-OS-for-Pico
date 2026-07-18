/**
 * @file splitflap_digit.h
 * @brief Class for a single split-flap digit with a state machine.
 *
 * Encapsulates all logic of a single digit:
 * - Calibration (searching for magnet with hall sensor)
 * - Translating character to target position
 * - Movement control via StepperDriver
 * - Sensor reading (via shift register)
 * - Tracking current displayed character
 *
 * ## State Machine
 *
 * ```
 * INIT ──> CALIB_SEARCH ──(magnet found)──> CALIB_OFFSET ──(offset done)──> IDLE
 *                                                                             |
 *                                                               set_target ───┘
 *                                                                             |
 *                                                                             v
 *                                                                         MOVING
 *                                                                             |
 *                                                               (target hit) ─┘
 *                                                                             |
 *                                                                             v
 *                                                                           IDLE
 * ```
 *
 * **INIT**: Initial state after creation. Waits for calibrate() call.
 *
 * **CALIB_SEARCH**: Motor turns slowly searching for hall sensor.
 * On magnet detection (falling edge), position is zeroed and goes
 * to CALIB_OFFSET.
 *
 * **CALIB_OFFSET**: Motor moves to position 0 (considering magnet_offset).
 * Upon reaching it, goes to IDLE.
 *
 * **IDLE**: Digit is stopped, displaying a character. After sleep_delay
 * coils are powered off.
 *
 * **MOVING**: Digit is moving to target character using StepperDriver.
 * Upon reaching it, goes to IDLE.
 *
 * @note Digit does not control shift register directly — it only updates
 *       its StepperDriver, which writes to the output buffer.
 *       Physical flush is done by the main loop.
 */

#ifndef SPLITFLAP_DIGIT_H
#define SPLITFLAP_DIGIT_H

#include <cstdint>
#include "../stepper/stepper_driver.h"
#include "../config/config_manager.h"
#include "../util/utf8.h"

// ============================================================================
// --- DIGIT STATES ---
// ============================================================================

/**
 * @brief States of the split-flap digit state machine.
 */
enum DigitState : uint8_t {
    DIGIT_INIT          = 0, ///< Initial state — uninitialized
    DIGIT_CALIB_SEARCH  = 1, ///< Calibration — searching for magnet
    DIGIT_CALIB_OFFSET  = 2, ///< Calibration — moving to zero position
    DIGIT_IDLE          = 3, ///< Idle state — displaying character
    DIGIT_MOVING        = 4, ///< Moving to target character
    DIGIT_ERROR         = 5  ///< Error — calibration failed
};

// ============================================================================
// --- SPLITFLAP DIGIT ---
// ============================================================================

/**
 * @brief Instance of a single split-flap digit.
 *
 * Combines stepper motor, hall sensor, and character set
 * into one logical unit.
 */
struct SplitFlapDigit {
    // --- Motor ---
    StepperDriver  stepper;            ///< Stepper motor instance

    // --- Configuration (auto-calculated from digit index) ---
    uint8_t  sensor_shift_bit;         ///< Bit in input shift register (auto-calculated)
    int16_t  magnet_offset;            ///< Offset from magnet [steps]
    uint8_t  num_flaps;                ///< Number of flaps = code points in char_set
    char     char_set[CHARSET_MAX_BYTES]; ///< Character set (UTF-8, one code point per flap)

    // --- State ---
    DigitState  state;                 ///< Current state of the state machine
    int16_t     current_flap_index;    ///< Index of currently displayed flap (-1 = unknown)
    char        current_char[UTF8_CHAR_BUF]; ///< Currently displayed character (UTF-8)
    char        target_char[UTF8_CHAR_BUF];  ///< Target character (set via web/API)

    // --- Sensor ---
    bool     last_sensor_state;        ///< Previous sensor state (for edge detection)

    // --- Timing ---
    uint16_t sleep_delay_ms;           ///< Delay before powering off coils
    uint32_t idle_since_ms;            ///< Time of transition to IDLE [ms]

    // --- Delay for animations ---
    uint32_t start_delay_ms;           ///< Start delay (set by animation controller)
    uint32_t delay_start_ms;           ///< Time when delay waiting started
    bool     delay_active;             ///< Whether start delay is active
    uint8_t  pending_extra_revs;       ///< Extra revolutions applied when the delay expires
    uint32_t calib_steps_taken;        ///< Protection against calibration stall (step count)

    // --- Motor guard (thermal protection, see MotorGuardConfig) ---
    float    heat_ms;                  ///< Leaky-bucket heat level [ms of running]
    uint32_t total_run_ms;             ///< Total stepping time since boot [ms]
    uint32_t guard_update_ms;          ///< Last heat-model update timestamp
    bool     cooling;                  ///< Move paused for thermal cooldown
    int32_t  resume_target_step;       ///< Stepper target to resume after cooling

    // --- Move watchdog ---
    uint32_t move_deadline_ms;         ///< A move still running past this time => ERROR

    // --- Index in digits array ---
    uint8_t  digit_index;              ///< Index of this digit (0-based)
};

// ============================================================================
// --- DIGIT API ---
// ============================================================================

/**
 * @brief Initializes digit according to configuration.
 *
 * Sets GPIO pins, initializes stepper, sets character set.
 * The number of flaps is derived from the charset (one code point = one
 * flap). Motor bit offset and sensor shift bit are auto-calculated
 * from the digit index based on the PCB layout.
 *
 * @param digit     Pointer to SplitFlapDigit
 * @param cfg       Pointer to digit configuration
 * @param charset   UTF-8 charset string assigned to this digit
 * @param motion    Pointer to motion configuration
 * @param coil_seq  Pointer to coil sequence
 * @param coil_ph   Number of coil phases
 * @param index     Index of the digit in the array (0-based)
 */
void digit_init(SplitFlapDigit* digit, const DigitConfig* cfg,
                const char* charset,
                const MotionConfig* motion, const uint8_t* coil_seq,
                uint8_t coil_ph, uint8_t index);

/**
 * @brief Starts digit calibration (searching for magnet).
 *
 * Motor starts turning slowly searching for falling edge on hall sensor.
 *
 * @param digit  Pointer to SplitFlapDigit
 */
void digit_calibrate(SplitFlapDigit* digit);

/**
 * @brief Sets target character for digit.
 *
 * If the character is found in the digit's character set, starts movement.
 * Ignored while calibrating or uncalibrated (INIT/ERROR).
 *
 * @param digit      Pointer to SplitFlapDigit
 * @param target     Target character — single UTF-8 code point
 * @param delay_ms   Movement start delay [ms] (0 = immediately)
 */
void digit_set_target(SplitFlapDigit* digit, const char* target, uint32_t delay_ms);

/**
 * @brief Like digit_set_target(), but with full extra revolutions.
 *
 * With extra_revs > 0 the digit reaches the target the long way round
 * (extra_revs additional revolutions) and a target equal to the current
 * character is NOT skipped — the digit spins full circles back to it.
 *
 * @param digit      Pointer to SplitFlapDigit
 * @param target     Target character — single UTF-8 code point
 * @param delay_ms   Movement start delay [ms] (0 = immediately)
 * @param extra_revs Number of additional full revolutions
 */
void digit_set_target_ex(SplitFlapDigit* digit, const char* target,
                         uint32_t delay_ms, uint8_t extra_revs);

/**
 * @brief Starts movement to the given flap index (no charset lookup).
 *
 * @param digit       Pointer to SplitFlapDigit
 * @param flap_index  Target flap [0..num_flaps-1]
 */
void digit_move_to_flap(SplitFlapDigit* digit, int flap_index);

/**
 * @brief Like digit_move_to_flap(), but with full extra revolutions.
 *
 * @param digit       Pointer to SplitFlapDigit
 * @param flap_index  Target flap [0..num_flaps-1]
 * @param extra_revs  Number of additional full revolutions
 */
void digit_move_to_flap_ex(SplitFlapDigit* digit, int flap_index, uint8_t extra_revs);

/**
 * @brief Advances the digit by one flap (manual stepping from the Web UI).
 *
 * Only acts when the digit is IDLE — presses during movement or
 * calibration are ignored.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @return       true if a move to the next flap was started
 */
bool digit_step_next(SplitFlapDigit* digit);

/**
 * @brief Non-blocking digit state update.
 *
 * Handles state machine: calibration, movement, sleep.
 * Should be called as frequently as possible in the main loop.
 *
 * @param digit  Pointer to SplitFlapDigit
 */
void digit_update(SplitFlapDigit* digit);

/**
 * @brief Returns currently displayed character.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @return       Current character as UTF-8 string ("?" if unknown)
 */
const char* digit_get_current_char(const SplitFlapDigit* digit);

/**
 * @brief Checks if digit is in idle state.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @return       true if digit is IDLE
 */
bool digit_is_idle(const SplitFlapDigit* digit);

/**
 * @brief Checks if digit needs the shift register outputs enabled.
 *
 * True while the digit is calibrating, moving, waiting on a start delay,
 * or still has its coils energized. Unlike digit_is_idle(), a digit in
 * ERROR or INIT state counts as inactive, so one failed digit does not
 * keep the whole display powered.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @return       true if digit is actively driving its motor
 */
bool digit_is_active(const SplitFlapDigit* digit);

/**
 * @brief Returns remaining steps to target.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @return       Number of remaining steps (0 = idle)
 */
int32_t digit_remaining_steps(const SplitFlapDigit* digit);

/**
 * @brief Estimates time to move to a given character in ms.
 *
 * @param digit    Pointer to SplitFlapDigit
 * @param target   Target character — single UTF-8 code point
 * @return         Estimated time [ms], 0 if character not found
 */
uint32_t digit_estimate_move_time(const SplitFlapDigit* digit, const char* target);

/**
 * @brief Finds index of a character in the digit's character set.
 *
 * ASCII letters match case-insensitively.
 *
 * @param digit  Pointer to SplitFlapDigit
 * @param c      Character to search for — single UTF-8 code point
 * @return       Flap index [0..num_flaps-1], or -1 if not found
 */
int digit_find_char_index(const SplitFlapDigit* digit, const char* c);

#endif // SPLITFLAP_DIGIT_H
