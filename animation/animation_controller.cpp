/**
 * @file animation_controller.cpp
 * @brief Implementation of split-flap display animation controller.
 *
 * Main logic for individual animation modes:
 *
 * **ALL_START_TOGETHER**: Trivial — all digits get delay=0.
 *
 * **ALL_FINISH_TOGETHER**:
 *   1. For each digit estimate movement time (stepper_estimate_time_ms)
 *   2. Find maximum (longest movement)
 *   3. Delay for digit i = max_time - time_i
 *
 * **SAME_POSITION**:
 *   1. Find digit with maximum steps (longest movement)
 *   2. For other digits temporarily reduce max_speed proportionally
 *      to the ratio of their distance to max distance
 *   3. Upon completion restore original max_speed
 *
 * **SEQUENTIAL**: Delay for digit i = i * sequential_delay_ms
 *
 * **RANDOM_DELAY**: Delay for digit i = random(0, random_delay_max_ms)
 *
 * **CENTER_OUT**: Delay proportional to the distance from display center.
 *
 * **CHECKERBOARD**: Even digits delay 0, odd digits sequential_delay_ms.
 *
 * **EASED_WAVE**: Delay = ease_out(i / (n-1)) * (n-1) * sequential_delay_ms
 *   — the stagger between starts shrinks along the row.
 *
 * **SHORTEST_FIRST**: Digits ranked by estimated move time; delay =
 *   rank * sequential_delay_ms, so short moves go first.
 *
 * **SNAKE**: SEQUENTIAL whose direction flips on every text change.
 *
 * **SLOT_MACHINE**: Every digit takes one extra revolution; delays are
 *   chosen so finish times are staggered left to right.
 *
 * **RANDOM_LOCKIN**: 0-2 random extra revolutions + random delay per digit.
 *
 * **FULL_SWEEP**: Every digit does distance + one full revolution
 *   (unchanged digits sweep once around back to their character).
 *
 * Multi-phase modes are driven by animation_update():
 *
 * **TYPEWRITER**: Digit i+1 is started only after digit i has settled.
 *
 * **AIRPORT_DECODE**: Phase 1 spins every digit to a random character;
 *   phase 2 locks the real text in sequentially from the left.
 *
 * **SUSPENSE**: Phase 1 moves every changing digit one flap short of its
 *   target; after suspense_pause_ms the final flap ticks over.
 *
 * **ODOMETER**: If old and new text are integers, intermediate values are
 *   applied one by one (max 20 ticks); otherwise ALL_START_TOGETHER.
 *
 * **BLANK_WIPE**: Phase 1 waves the display to spaces, phase 2 waves the
 *   new text in.
 *
 * Idle breathing (independent of mode): after idle_breathe_s seconds of
 * inactivity a random digit does one full revolution back to itself.
 */

#include "animation_controller.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstring>
#include <cctype>
#include <cstdlib>

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** Reference to digit array */
static SplitFlapDigit* g_digits = nullptr;
static uint8_t g_num_digits = 0;

/** Copy of animation configuration */
static AnimationConfig g_anim_config;

/** Saved original speeds for SAME_POSITION mode */
static float g_original_max_speeds[MAX_DIGITS];
static bool g_speed_modified = false;

/** Phases of multi-phase animation modes */
enum AnimPhase : uint8_t {
    PH_IDLE = 0,        ///< No multi-phase animation running
    PH_TYPEWRITER,      ///< Starting digits one at a time
    PH_SPIN,            ///< AIRPORT_DECODE: random spin in progress
    PH_APPROACH,        ///< SUSPENSE: moving one flap short of targets
    PH_PAUSE,           ///< SUSPENSE: dramatic pause before the final tick
    PH_WIPE,            ///< BLANK_WIPE: wiping to blank
    PH_ODOMETER,        ///< Counting through intermediate values
    PH_FINAL            ///< Last leg of a multi-phase animation running
};

static AnimPhase g_phase = PH_IDLE;

/** Validated per-digit target characters of the pending final text */
static char g_finals[MAX_DIGITS][UTF8_CHAR_BUF];

/** Animation config captured for the phases of the current transition */
static AnimationConfig g_phase_anim;

/** TYPEWRITER: index of the next digit to start */
static uint8_t g_tw_next = 0;

/** SNAKE: current wave direction (flips on every text change) */
static bool g_snake_reverse = false;

/** SUSPENSE pause / ODOMETER tick deadline */
static uint32_t g_next_step_ms = 0;

/** ODOMETER counting state */
static long g_odo_value = 0;
static long g_odo_target = 0;
static long g_odo_step = 0;
/** ODOMETER: exact final text (applied on the last tick verbatim) */
static char g_odo_final_text[MAX_TEXT_LEN];

/** Idle breathing: time of last observed digit activity */
static uint32_t g_last_activity_ms = 0;

/** Quiet hours: idle breathing suppressed while true */
static bool g_suppressed = false;

/** ODOMETER: cap on the number of intermediate updates */
#define ODOMETER_MAX_TICKS 20

// ============================================================================
// --- HELPERS ---
// ============================================================================

/**
 * @brief Settled = not moving, not calibrating, no pending delay.
 *
 * Unlike digit_is_idle(), ERROR/INIT digits count as settled so a failed
 * sensor cannot freeze a multi-phase animation forever.
 */
static bool digit_settled(const SplitFlapDigit* d) {
    if (d->delay_active) return false;
    return d->state != DIGIT_MOVING &&
           d->state != DIGIT_CALIB_SEARCH &&
           d->state != DIGIT_CALIB_OFFSET;
}

/** True when every digit has settled (error-tolerant). */
static bool all_settled() {
    for (int i = 0; i < g_num_digits; i++) {
        if (!digit_settled(&g_digits[i])) return false;
    }
    return true;
}

/**
 * @brief Splits text into per-digit target characters.
 *
 * Pads with spaces, uppercases ASCII, and replaces characters missing
 * from a digit's charset with space.
 */
static void split_text(const char* text, char targets[][UTF8_CHAR_BUF]) {
    const char* text_pos = text;

    for (int i = 0; i < g_num_digits; i++) {
        char* cp = targets[i];
        if (*text_pos) {
            utf8_copy_char(cp, text_pos);
            text_pos += utf8_seq_len(*text_pos);
        } else {
            strcpy(cp, " ");
        }

        // Uppercase ASCII characters (charsets are uppercase)
        if (cp[1] == '\0') {
            cp[0] = (char)toupper((unsigned char)cp[0]);
        }

        // Verify character exists in set
        if (digit_find_char_index(&g_digits[i], cp) < 0) {
            strcpy(cp, " "); // Replace with space
        }
    }
}

/** Applies per-digit targets with delay 0 (plain ALL_START_TOGETHER). */
static void apply_targets_immediate(char targets[][UTF8_CHAR_BUF]) {
    for (int i = 0; i < g_num_digits; i++) {
        digit_set_target(&g_digits[i], targets[i], 0);
    }
}

/**
 * @brief Parses a display text as an integer (for ODOMETER).
 *
 * Accepts optional surrounding spaces and an optional minus sign; the
 * whole remainder must be digits.
 */
static bool parse_display_number(const char* s, long* out) {
    while (*s == ' ') s++;
    if (*s == '\0') return false;

    char* end = nullptr;
    long val = strtol(s, &end, 10);
    if (end == s) return false;

    while (*end == ' ') end++;
    if (*end != '\0') return false;

    *out = val;
    return true;
}

/** Applies one odometer value right-aligned across the display. */
static void apply_odometer_value(long value) {
    char buf[MAX_TEXT_LEN];
    char targets[MAX_DIGITS][UTF8_CHAR_BUF];
    snprintf(buf, sizeof(buf), "%*ld", (int)g_num_digits, value);
    split_text(buf, targets);
    apply_targets_immediate(targets);
}

// ============================================================================
// --- ANIMATION CONTROLLER — IMPLEMENTATION ---
// ============================================================================

void animation_init(SplitFlapDigit* digits, uint8_t num_digits,
                    const AnimationConfig* anim_cfg) {
    g_digits = digits;
    g_num_digits = num_digits;
    g_anim_config = *anim_cfg;
    g_speed_modified = false;
    g_phase = PH_IDLE;
    g_last_activity_ms = to_ms_since_boot(get_absolute_time());

    printf("[ANIM] Initialized (mode=%d, %d digits)\n",
           (int)g_anim_config.mode, g_num_digits);
}

void animation_set_text(const char* text, const AnimationConfig* custom_anim) {
    if (!g_digits || g_num_digits == 0) return;

    AnimationConfig active_anim = custom_anim ? *custom_anim : g_anim_config;

    printf("[ANIM] Setting text: \"%s\" (mode=%d)\n", text, (int)active_anim.mode);

    // A new text always cancels a multi-phase animation in progress
    g_phase = PH_IDLE;
    g_phase_anim = active_anim;

    // Cancel pending delayed starts from the previous transition — a digit
    // the new mode skips (target == current) must not fire a stale move
    for (int i = 0; i < g_num_digits; i++) {
        g_digits[i].delay_active = false;
        g_digits[i].pending_extra_revs = 0;
    }

    // Restore original speeds if they were modified (SAME_POSITION)
    if (g_speed_modified) {
        for (int i = 0; i < g_num_digits; i++) {
            g_digits[i].stepper.max_speed = g_original_max_speeds[i];
        }
        g_speed_modified = false;
    }

    // --- Preparation: for each digit find target character and move time ---
    // Text is iterated by UTF-8 code point — one code point = one digit
    char targets[MAX_DIGITS][UTF8_CHAR_BUF];
    uint32_t move_times[MAX_DIGITS];
    int32_t move_steps[MAX_DIGITS];
    uint32_t max_time = 0;
    int32_t max_steps = 0;

    split_text(text, targets);

    for (int i = 0; i < g_num_digits; i++) {
        char* cp = targets[i];

        // Estimate move time and distance
        move_times[i] = digit_estimate_move_time(&g_digits[i], cp);

        // Calculate distance in steps
        int target_idx = digit_find_char_index(&g_digits[i], cp);
        if (target_idx >= 0 && target_idx != g_digits[i].current_flap_index) {
            int32_t target_step = (int32_t)((int64_t)target_idx * g_digits[i].stepper.steps_per_rev
                                            / g_digits[i].num_flaps);
            move_steps[i] = target_step - g_digits[i].stepper.current_step;
            if (move_steps[i] <= 0) move_steps[i] += g_digits[i].stepper.steps_per_rev;
        } else {
            move_steps[i] = 0;
        }

        if (move_times[i] > max_time) max_time = move_times[i];
        if (move_steps[i] > max_steps) max_steps = move_steps[i];
    }

    const uint16_t seq_delay = active_anim.sequential_delay_ms;
    const int n = g_num_digits;

    // --- Apply animation mode ---
    switch (active_anim.mode) {
        case ANIM_ALL_START_TOGETHER:
            // All start simultaneously without delay
            apply_targets_immediate(targets);
            break;

        case ANIM_ALL_FINISH_TOGETHER:
            // Delay = max_time - time_i
            for (int i = 0; i < n; i++) {
                uint32_t delay = (max_time > move_times[i]) ? (max_time - move_times[i]) : 0;
                digit_set_target(&g_digits[i], targets[i], delay);
            }
            break;

        case ANIM_SAME_POSITION:
            // Adjust max_speed of each digit so that all
            // take as long as the slowest one
            for (int i = 0; i < n; i++) {
                g_original_max_speeds[i] = g_digits[i].stepper.max_speed;
            }
            g_speed_modified = true;

            if (max_steps > 0) {
                for (int i = 0; i < n; i++) {
                    if (move_steps[i] > 0) {
                        // Distance ratio — reduce speed proportionally
                        float ratio = (float)move_steps[i] / (float)max_steps;
                        float new_speed = g_digits[i].stepper.max_speed * ratio;
                        // Minimum calibration_speed
                        if (new_speed < g_digits[i].stepper.calibration_speed) {
                            new_speed = g_digits[i].stepper.calibration_speed;
                        }
                        g_digits[i].stepper.max_speed = new_speed;
                    }
                }
            }

            // All start simultaneously
            apply_targets_immediate(targets);
            break;

        case ANIM_SEQUENTIAL:
            // Sequential start from left to right
            for (int i = 0; i < n; i++) {
                digit_set_target(&g_digits[i], targets[i], (uint32_t)i * seq_delay);
            }
            break;

        case ANIM_RANDOM_DELAY:
            // Random delay for each digit
            for (int i = 0; i < n; i++) {
                uint32_t delay = 0;
                if (active_anim.random_delay_max_ms > 0) {
                    delay = (uint32_t)(rand() % (active_anim.random_delay_max_ms + 1));
                }
                digit_set_target(&g_digits[i], targets[i], delay);
            }
            break;

        case ANIM_CENTER_OUT:
            // Delay grows with the distance from the display center.
            // |2i - (n-1)| is twice that distance, so halve the stagger.
            for (int i = 0; i < n; i++) {
                int dist2 = 2 * i - (n - 1);
                if (dist2 < 0) dist2 = -dist2;
                digit_set_target(&g_digits[i], targets[i],
                                 (uint32_t)dist2 * seq_delay / 2);
            }
            break;

        case ANIM_CHECKERBOARD:
            // Even digits first, odd digits one stagger later
            for (int i = 0; i < n; i++) {
                digit_set_target(&g_digits[i], targets[i], (i & 1) ? seq_delay : 0);
            }
            break;

        case ANIM_EASED_WAVE:
            // Ease-out stagger: same total span as SEQUENTIAL, but the
            // gaps between starts shrink along the row
            for (int i = 0; i < n; i++) {
                float t = (n > 1) ? (float)i / (float)(n - 1) : 0.0f;
                float eased = 1.0f - (1.0f - t) * (1.0f - t);
                uint32_t delay = (uint32_t)(eased * (float)(n - 1) * (float)seq_delay);
                digit_set_target(&g_digits[i], targets[i], delay);
            }
            break;

        case ANIM_SHORTEST_FIRST:
            // Start order by ascending move time (ties resolved by index)
            for (int i = 0; i < n; i++) {
                int rank = 0;
                for (int j = 0; j < n; j++) {
                    if (move_times[j] < move_times[i] ||
                        (move_times[j] == move_times[i] && j < i)) {
                        rank++;
                    }
                }
                digit_set_target(&g_digits[i], targets[i], (uint32_t)rank * seq_delay);
            }
            break;

        case ANIM_SNAKE:
            // Sequential wave, direction flips on every text change
            for (int i = 0; i < n; i++) {
                int pos = g_snake_reverse ? (n - 1 - i) : i;
                digit_set_target(&g_digits[i], targets[i], (uint32_t)pos * seq_delay);
            }
            g_snake_reverse = !g_snake_reverse;
            break;

        case ANIM_SLOT_MACHINE:
            // Every digit spins one extra revolution; delays are chosen so
            // finish times land left to right, seq_delay apart
            {
                uint32_t times_ex[MAX_DIGITS];
                uint32_t max_ex = 0;
                for (int i = 0; i < n; i++) {
                    times_ex[i] = stepper_estimate_time_ms(
                        &g_digits[i].stepper,
                        move_steps[i] + g_digits[i].stepper.steps_per_rev);
                    if (times_ex[i] > max_ex) max_ex = times_ex[i];
                }
                for (int i = 0; i < n; i++) {
                    uint32_t finish = max_ex + (uint32_t)i * seq_delay;
                    digit_set_target_ex(&g_digits[i], targets[i],
                                        finish - times_ex[i], 1);
                }
            }
            break;

        case ANIM_RANDOM_LOCKIN:
            // 0-2 random extra revolutions + random delay per digit
            for (int i = 0; i < n; i++) {
                uint8_t revs = (uint8_t)(rand() % 3);
                uint32_t delay = 0;
                if (active_anim.random_delay_max_ms > 0) {
                    delay = (uint32_t)(rand() % (active_anim.random_delay_max_ms + 1));
                }
                digit_set_target_ex(&g_digits[i], targets[i], delay, revs);
            }
            break;

        case ANIM_FULL_SWEEP:
            // Everyone does distance + one full revolution — including
            // digits whose character does not change
            for (int i = 0; i < n; i++) {
                digit_set_target_ex(&g_digits[i], targets[i], 0, 1);
            }
            break;

        case ANIM_TYPEWRITER:
            // Digits are started one at a time by animation_update()
            for (int i = 0; i < n; i++) {
                utf8_copy_char(g_finals[i], targets[i]);
            }
            g_tw_next = 0;
            g_phase = PH_TYPEWRITER;
            break;

        case ANIM_AIRPORT_DECODE:
            // Phase 1: spin every digit to a random character
            for (int i = 0; i < n; i++) {
                utf8_copy_char(g_finals[i], targets[i]);

                SplitFlapDigit* d = &g_digits[i];
                if (d->state != DIGIT_IDLE && d->state != DIGIT_MOVING) continue;
                if (d->num_flaps < 2) continue;

                int cur = d->current_flap_index;
                int r;
                if (cur >= 0) {
                    // Guarantee an actual spin (random flap != current)
                    r = (cur + 1 + rand() % (d->num_flaps - 1)) % d->num_flaps;
                } else {
                    r = rand() % d->num_flaps;
                }
                digit_move_to_flap(d, r);
            }
            g_phase = PH_SPIN;
            break;

        case ANIM_SUSPENSE:
            // Phase 1: every changing digit stops one flap short
            for (int i = 0; i < n; i++) {
                utf8_copy_char(g_finals[i], targets[i]);

                SplitFlapDigit* d = &g_digits[i];
                if (d->state != DIGIT_IDLE && d->state != DIGIT_MOVING) continue;

                int tidx = digit_find_char_index(d, targets[i]);
                if (tidx < 0 || tidx == d->current_flap_index) continue;

                int prev = (tidx - 1 + d->num_flaps) % d->num_flaps;
                if (prev != d->current_flap_index) {
                    digit_move_to_flap(d, prev);
                }
            }
            g_phase = PH_APPROACH;
            break;

        case ANIM_ODOMETER:
            // Count through intermediate values when both the displayed
            // and the target text are integers
            {
                char cur_text[MAX_DIGITS * (UTF8_CHAR_BUF - 1) + 1];
                int pos = 0;
                cur_text[0] = '\0';
                for (int i = 0; i < n; i++) {
                    const char* cc = digit_get_current_char(&g_digits[i]);
                    int len = (int)strlen(cc);
                    if (pos + len < (int)sizeof(cur_text)) {
                        memcpy(cur_text + pos, cc, (size_t)len);
                        pos += len;
                    }
                }
                cur_text[pos] = '\0';

                long cur_val, target_val;
                if (!parse_display_number(cur_text, &cur_val) ||
                    !parse_display_number(text, &target_val) ||
                    cur_val == target_val) {
                    // Not numeric (or no change) — plain transition
                    apply_targets_immediate(targets);
                    break;
                }

                for (int i = 0; i < n; i++) {
                    utf8_copy_char(g_finals[i], targets[i]);
                }
                strncpy(g_odo_final_text, text, sizeof(g_odo_final_text) - 1);
                g_odo_final_text[sizeof(g_odo_final_text) - 1] = '\0';

                long diff = target_val - cur_val;
                long ticks = (diff > 0) ? diff : -diff;
                if (ticks > ODOMETER_MAX_TICKS) ticks = ODOMETER_MAX_TICKS;
                // Ceil division so |step| * ticks >= |diff|
                g_odo_step = (diff > 0)
                             ? (diff + ticks - 1) / ticks
                             : (diff - ticks + 1) / ticks;
                g_odo_value = cur_val;
                g_odo_target = target_val;
                g_next_step_ms = to_ms_since_boot(get_absolute_time());
                g_phase = PH_ODOMETER;
            }
            break;

        case ANIM_BLANK_WIPE:
            // Phase 1: wave the display to blank
            for (int i = 0; i < n; i++) {
                utf8_copy_char(g_finals[i], targets[i]);
                digit_set_target(&g_digits[i], " ", (uint32_t)i * seq_delay);
            }
            g_phase = PH_WIPE;
            break;
    }
}

void animation_update() {
    if (!g_digits || g_num_digits == 0) return;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // For SAME_POSITION mode: restore original speeds upon completion
    if (g_speed_modified && all_settled()) {
        for (int i = 0; i < g_num_digits; i++) {
            g_digits[i].stepper.max_speed = g_original_max_speeds[i];
        }
        g_speed_modified = false;
    }

    const uint16_t seq_delay = g_phase_anim.sequential_delay_ms;

    // --- Drive multi-phase animation modes ---
    switch (g_phase) {
        case PH_IDLE:
            break;

        case PH_TYPEWRITER:
            // Start the next digit as soon as the previous one settles.
            // Unchanged digits settle instantly, so the loop skips past them.
            while (g_tw_next < g_num_digits &&
                   (g_tw_next == 0 || digit_settled(&g_digits[g_tw_next - 1]))) {
                digit_set_target(&g_digits[g_tw_next], g_finals[g_tw_next], 0);
                g_tw_next++;
            }
            if (g_tw_next >= g_num_digits && all_settled()) {
                g_phase = PH_IDLE;
            }
            break;

        case PH_SPIN:
            // Random spin finished — lock the real text in from the left
            if (all_settled()) {
                for (int i = 0; i < g_num_digits; i++) {
                    digit_set_target(&g_digits[i], g_finals[i],
                                     (uint32_t)i * seq_delay);
                }
                g_phase = PH_FINAL;
            }
            break;

        case PH_APPROACH:
            // All digits one flap short — hold for the dramatic pause
            if (all_settled()) {
                g_next_step_ms = now_ms + g_phase_anim.suspense_pause_ms;
                g_phase = PH_PAUSE;
            }
            break;

        case PH_PAUSE:
            if ((int32_t)(now_ms - g_next_step_ms) >= 0) {
                for (int i = 0; i < g_num_digits; i++) {
                    digit_set_target(&g_digits[i], g_finals[i], 0);
                }
                g_phase = PH_FINAL;
            }
            break;

        case PH_WIPE:
            // Display blank — wave the new text in
            if (all_settled()) {
                for (int i = 0; i < g_num_digits; i++) {
                    digit_set_target(&g_digits[i], g_finals[i],
                                     (uint32_t)i * seq_delay);
                }
                g_phase = PH_FINAL;
            }
            break;

        case PH_ODOMETER:
            if (all_settled() && (int32_t)(now_ms - g_next_step_ms) >= 0) {
                g_odo_value += g_odo_step;
                bool done = (g_odo_step > 0) ? (g_odo_value >= g_odo_target)
                                             : (g_odo_value <= g_odo_target);
                if (done) {
                    // Last tick uses the original text verbatim, so any
                    // caller formatting survives
                    char targets[MAX_DIGITS][UTF8_CHAR_BUF];
                    split_text(g_odo_final_text, targets);
                    apply_targets_immediate(targets);
                    g_phase = PH_FINAL;
                } else {
                    apply_odometer_value(g_odo_value);
                    g_next_step_ms = now_ms + seq_delay;
                }
            }
            break;

        case PH_FINAL:
            if (all_settled()) {
                g_phase = PH_IDLE;
            }
            break;
    }

    // --- Idle breathing ---
    if (g_phase != PH_IDLE || !all_settled() || g_suppressed) {
        g_last_activity_ms = now_ms;
    } else if (g_anim_config.idle_breathe_s > 0 &&
               (now_ms - g_last_activity_ms) >=
                   (uint32_t)g_anim_config.idle_breathe_s * 1000u) {
        // Spin a random calibrated digit one full revolution back to its
        // current character
        int candidates[MAX_DIGITS];
        int num_candidates = 0;
        for (int i = 0; i < g_num_digits; i++) {
            if (g_digits[i].state == DIGIT_IDLE &&
                g_digits[i].current_flap_index >= 0) {
                candidates[num_candidates++] = i;
            }
        }
        if (num_candidates > 0) {
            SplitFlapDigit* d = &g_digits[candidates[rand() % num_candidates]];
            printf("[ANIM] Idle breathe: digit %d\n", d->digit_index);
            digit_move_to_flap_ex(d, d->current_flap_index, 1);
        }
        g_last_activity_ms = now_ms;
    }
}

bool animation_is_complete() {
    if (g_phase != PH_IDLE) return false;
    for (int i = 0; i < g_num_digits; i++) {
        if (!digit_is_idle(&g_digits[i])) return false;
    }
    return true;
}

bool animation_transition_active() {
    return g_phase != PH_IDLE;
}

void animation_set_config(const AnimationConfig* anim_cfg) {
    g_anim_config = *anim_cfg;
    printf("[ANIM] Configuration updated (mode=%d)\n", (int)g_anim_config.mode);
}

void animation_set_suppressed(bool suppressed) {
    g_suppressed = suppressed;
}
