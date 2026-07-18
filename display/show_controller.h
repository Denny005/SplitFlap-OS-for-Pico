/**
 * @file show_controller.h
 * @brief Show-stack controller — decides WHAT the split-flap display shows.
 *
 * Replaces the old mode-based display manager. Content is organized into
 * **shows** living on a **stack**:
 *
 * - A show has a name, a lifetime, and 1..MAX_SHOW_SCREENS screens.
 * - The show on TOP of the stack is displayed; the ones below wait.
 * - Pushing a show puts it on top (a show with the same name is replaced).
 * - When a show expires it is removed and the display reverts to the show
 *   below it. Expiration: rotation count reached (counted while active),
 *   lifetime timer elapsed (counted from push, even while buried), or an
 *   explicit delete-by-name request.
 * - Clear blanks the display and empties the whole stack.
 * - The persisted boot show (DisplayConfig::boot_show) is pushed as a
 *   permanent show at the bottom on startup.
 *
 * ## Screens
 *
 * Each screen renders one content type (text / clock / date / countdown /
 * score), plays its entry animation, then dwells for duration_s seconds —
 * the dwell timer starts only after the animation has completely finished.
 * duration_s = 0 means the screen stays indefinitely (live content such as
 * clock or score keeps updating in place).
 *
 * A full pass through all screens of the active show is one **rotation**.
 *
 * ## Scoreboard
 *
 * The controller owns a global left/right score, updated via ipc_request_score
 * from HTTP/UDP/MQTT. SCREEN_SCORE screens re-render live when it changes.
 */

#ifndef SHOW_CONTROLLER_H
#define SHOW_CONTROLLER_H

#include <cstdint>
#include "../config/config_manager.h"

/**
 * @brief Initializes the show controller and pushes the boot show.
 *
 * @param display_cfg  Display configuration (clock settings + boot show)
 * @param num_digits   Number of digits on display
 */
void show_controller_init(const DisplayConfig* display_cfg, uint8_t num_digits);

/**
 * @brief Non-blocking update — call from the main loop.
 *
 * Consumes show/score messages from IPC, expires timed shows, advances
 * screens and rotations, and re-renders live content (clock, countdown,
 * score) when it changes.
 */
void show_controller_update();

/**
 * @brief Applies a new display configuration (after change via Web UI).
 *
 * Updates clock settings and replaces (or restores) the boot show at the
 * bottom of the stack. Shows stacked above it are not affected.
 *
 * @param display_cfg  New configuration
 * @param num_digits   New number of digits
 */
void show_controller_set_config(const DisplayConfig* display_cfg, uint8_t num_digits);

/**
 * @brief Returns currently displayed text (formatted, one code point per digit).
 */
const char* show_controller_get_current_text();

/**
 * @brief Records a manual flap step (▲ arrow) in the displayed text.
 *
 * Keeps the tracked text in sync with the physical flaps. If the active
 * screen is a TEXT screen, its content is updated too, so the manual step
 * acts as an edit of the displayed string instead of being reverted.
 *
 * @param digit_index  Index of the stepped digit
 * @param new_char     Character now shown on that digit (UTF-8 code point)
 */
void show_controller_note_manual_step(uint8_t digit_index, const char* new_char);

// ============================================================================
// --- STATUS INTROSPECTION (read-only, used by /api/status) ---
// ============================================================================

/** Number of shows on the stack (0 = blank display). */
uint8_t show_controller_stack_size();

/**
 * @brief Returns a pointer to the show at stack position i (0 = bottom).
 *
 * Read-only; may be momentarily inconsistent when called from a network
 * callback while the main loop mutates the stack (tolerated for status).
 */
const Show* show_controller_stack_at(uint8_t i);

/** Screen index the active (top) show is currently displaying. */
uint8_t show_controller_active_screen();

/** Current scoreboard value. */
void show_controller_get_score(int16_t* left, int16_t* right);

#endif // SHOW_CONTROLLER_H
