/**
 * @file animation_controller.h
 * @brief Controls text transition animations on the split-flap display.
 *
 * This module coordinates the movement of all digits when text changes.
 * It supports 18 animation modes, each creating a different visual effect.
 * Modes 0-9 are pure start-delay/speed patterns; modes 10-12 add full
 * extra revolutions; modes 13-17 are multi-phase animations driven by
 * animation_update().
 *
 * ## Animation Modes (sorted by typical duration, shortest first)
 *
 * ### ALL_START_TOGETHER (0)
 * The simplest mode. All digits receive their target at the same time
 * and start moving simultaneously. Each digit finishes its movement
 * at a different time (depending on distance to target character).
 *
 * ### ALL_FINISH_TOGETHER (1)
 * All digits finish their movement at the exact same time. Animation
 * controller precalculates movement time for each digit and sets delays
 * so that the digit with longest movement starts first and others are
 * proportionally delayed.
 *
 * ### SAME_POSITION (2)
 * All digits are forced to be at the same relative position at all times
 * (synchronous movement). The slowest digit (longest distance) dictates
 * the pace. Implemented by adjusting max_speed of individual digits.
 *
 * ### CHECKERBOARD (6)
 * Even digits start immediately, odd digits after sequential_delay_ms.
 *
 * ### CENTER_OUT (5)
 * Wave starting at the middle digit and spreading outward; the delay of
 * a digit is proportional to its distance from the display center.
 *
 * ### RANDOM_DELAY (4)
 * Each digit has a random start delay (0 to random_delay_max_ms).
 *
 * ### SEQUENTIAL (3)
 * Digits start sequentially from left to right with a configurable
 * delay. Creates a wave effect.
 *
 * ### SNAKE (9)
 * Sequential wave that alternates direction on every text change
 * (left→right, then right→left, ...).
 *
 * ### EASED_WAVE (7)
 * Sequential wave with an ease-out stagger: the gaps between digit
 * starts shrink along the row, so the cascade accelerates.
 *
 * ### SHORTEST_FIRST (8)
 * Digits are ranked by travel distance; the ones with the least to do
 * start first, so the text resolves progressively.
 *
 * ### SUSPENSE (15)
 * Two phases: every changing digit stops one flap before its target,
 * holds for suspense_pause_ms, then ticks the final flap.
 *
 * ### ODOMETER (16)
 * When both the displayed and the new text are integers, the display
 * counts through intermediate values (capped at 20 ticks, pacing
 * sequential_delay_ms per tick) instead of jumping. Non-numeric texts
 * fall back to ALL_START_TOGETHER.
 *
 * ### FULL_SWEEP (12)
 * Every digit does its distance plus one full revolution — even digits
 * whose character does not change sweep once around.
 *
 * ### AIRPORT_DECODE (14)
 * Two phases: all digits spin to random characters, then lock onto the
 * real text sequentially from the left.
 *
 * ### SLOT_MACHINE (10)
 * Every digit does one extra revolution; start delays are computed so
 * the digits land on their targets in order, left to right.
 *
 * ### BLANK_WIPE (17)
 * Two phases: a wave flips the display to blank, then a second wave
 * brings in the new text.
 *
 * ### RANDOM_LOCKIN (11)
 * Each digit gets 0-2 random extra revolutions plus a random start
 * delay, so digits settle in unpredictable order.
 *
 * ### TYPEWRITER (13)
 * Digits settle strictly one at a time, left to right — each digit
 * starts only after the previous one has finished. Duration grows with
 * the number of digits.
 *
 * ## Idle breathing
 * Independent of the transition mode: when AnimationConfig::idle_breathe_s
 * is non-zero and the display has been idle for that many seconds, a
 * random digit does one full revolution back to its character.
 *
 * @note Animation controller does not control motors directly. It only sets
 *       targets and delays for individual SplitFlapDigit instances.
 */

#ifndef ANIMATION_CONTROLLER_H
#define ANIMATION_CONTROLLER_H

#include <cstdint>
#include "../digit/splitflap_digit.h"
#include "../config/config_manager.h"

// ============================================================================
// --- ANIMATION CONTROLLER API ---
// ============================================================================

/**
 * @brief Initializes animation controller.
 *
 * Sets references to digit array and current animation configuration.
 *
 * @param digits      Pointer to array of SplitFlapDigit instances
 * @param num_digits  Number of digits in array
 * @param anim_cfg    Pointer to animation configuration
 */
void animation_init(SplitFlapDigit* digits, uint8_t num_digits,
                    const AnimationConfig* anim_cfg);

/**
 * @brief Sets new text on display with current animation.
 *
 * Splits text into individual digits and coordinates their movement
 * according to selected animation mode.
 *
 * Text is automatically:
 * - Converted to uppercase
 * - Padded or truncated to number of digits
 * - Invalid characters replaced with space
 *
 * Any multi-phase animation still in progress is cancelled — the new
 * text always wins.
 *
 * @param text        Target text (null-terminated)
 * @param custom_anim Optional custom animation for this text transition
 */
void animation_set_text(const char* text, const AnimationConfig* custom_anim = nullptr);

/**
 * @brief Non-blocking animation controller update.
 *
 * Drives the phases of multi-phase modes (TYPEWRITER, AIRPORT_DECODE,
 * SUSPENSE, ODOMETER, BLANK_WIPE), restores speeds after SAME_POSITION,
 * and triggers the idle breathing spin. Call from the main loop.
 */
void animation_update();

/**
 * @brief Checks if animation is complete (all digits idle, no phase pending).
 *
 * @return true if all digits are IDLE and no multi-phase step is pending
 */
bool animation_is_complete();

/**
 * @brief True while a multi-phase transition still has phases to run.
 *
 * Used by the show controller so the dwell timer does not start in the
 * settled gap between two phases (e.g. blank-wipe after the wipe).
 */
bool animation_transition_active();

/**
 * @brief Updates animation configuration (after change via Web UI).
 *
 * @param anim_cfg  New animation configuration
 */
void animation_set_config(const AnimationConfig* anim_cfg);

/**
 * @brief Suppresses autonomous motion (idle breathing) — used by quiet hours.
 *
 * Explicit transitions still run; only self-initiated motion is held.
 *
 * @param suppressed  true while inside the quiet-hours window
 */
void animation_set_suppressed(bool suppressed);

#endif // ANIMATION_CONTROLLER_H
