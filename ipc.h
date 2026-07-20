#ifndef IPC_H
#define IPC_H

#include "config/config_manager.h"
#include "hardware/sync.h"
#include <cstdint>

/*
 * Cross-context communication between network callbacks and the main loop.
 *
 * The firmware links pico_cyw43_arch_lwip_threadsafe_background, so all lwIP
 * callbacks (HTTP/UDP/MQTT handlers) run in IRQ context and can preempt the
 * main loop at any point. Anything they share with the main loop must
 * therefore be handed over atomically:
 *  - DisplayMailbox: single-slot message box, popped with IRQs disabled.
 *  - Pending actions: bitmask of work requests executed by the main loop.
 */

enum ShowCommand {
    CMD_PUSH_SHOW,   ///< Push (or replace by name) a show on the stack
    CMD_DELETE_SHOW, ///< Delete a show from the stack by name
    CMD_MOVE_SHOW,   ///< Move a show one position up/down the stack
    CMD_CLEAR        ///< Blank the display and clear the whole stack
};

/**
 * Message sent to the show controller to change the show stack.
 */
struct ShowMessage {
    ShowCommand cmd;
    Show show;                 ///< CMD_PUSH_SHOW: the complete show
    char name[MAX_SHOW_NAME];  ///< CMD_DELETE_SHOW / CMD_MOVE_SHOW: target name
    bool in_place;             ///< CMD_PUSH_SHOW: replace an existing show at its
                               ///< stack position instead of moving it to the top
    int8_t move_dir;           ///< CMD_MOVE_SHOW: +1 = toward top, -1 = toward bottom
};

/**
 * Simple single-slot mailbox replacing the FreeRTOS queue.
 * Written by network callbacks (IRQ context), consumed by the main loop.
 * The consumer must copy msg and clear pending with IRQs disabled
 * (see ipc_take_show_message) so a concurrent write cannot tear the copy.
 */
struct ShowMailbox {
    ShowMessage msg;
    volatile bool pending;  ///< true = new message available
};

extern ShowMailbox g_show_mailbox;

/**
 * Atomically pops a pending show message (main loop side).
 *
 * @param out  Receives the message if one was pending
 * @return     true if a message was popped
 */
static inline bool ipc_take_show_message(ShowMessage* out) {
    if (!g_show_mailbox.pending) return false;
    uint32_t irq = save_and_disable_interrupts();
    bool have = g_show_mailbox.pending;
    if (have) {
        *out = g_show_mailbox.msg;
        g_show_mailbox.pending = false;
    }
    restore_interrupts(irq);
    return have;
}

/** Posts a show message from a network callback (IRQ context). A message
 *  still pending is overwritten — last command wins, same as before. */
static inline void ipc_post_show_message(const ShowMessage* msg) {
    uint32_t irq = save_and_disable_interrupts();
    g_show_mailbox.msg = *msg;
    g_show_mailbox.pending = true;
    restore_interrupts(irq);
}

// ============================================================================
// --- SCOREBOARD ---
// ============================================================================

/**
 * Pending scoreboard update, separate from the show mailbox so rapid
 * +1 button presses cannot overwrite a queued show push. Deltas accumulate
 * until the main loop consumes them; an absolute set resets accumulation.
 */
struct ScoreUpdate {
    int16_t left;
    int16_t right;
    bool    is_delta;       ///< true = add to current score, false = set
    volatile bool pending;
};

extern ScoreUpdate g_score_update;

/** Requests a score change (safe from IRQ context). */
static inline void ipc_request_score(int16_t left, int16_t right, bool is_delta) {
    uint32_t irq = save_and_disable_interrupts();
    if (is_delta && g_score_update.pending && g_score_update.is_delta) {
        g_score_update.left += left;    // merge consecutive deltas
        g_score_update.right += right;
    } else {
        g_score_update.left = left;
        g_score_update.right = right;
        g_score_update.is_delta = is_delta;
    }
    g_score_update.pending = true;
    restore_interrupts(irq);
}

/** Atomically fetches a pending score update (main loop side). */
static inline bool ipc_take_score(int16_t* left, int16_t* right, bool* is_delta) {
    if (!g_score_update.pending) return false;
    uint32_t irq = save_and_disable_interrupts();
    bool have = g_score_update.pending;
    if (have) {
        *left = g_score_update.left;
        *right = g_score_update.right;
        *is_delta = g_score_update.is_delta;
        g_score_update.pending = false;
    }
    restore_interrupts(irq);
    return have;
}

// ============================================================================
// --- DEFERRED ACTIONS ---
// ============================================================================

/**
 * Work requests from network callbacks (IRQ context) that must not run there
 * because they mutate state owned by the main loop (digit state machines,
 * stepper parameters, SPI peripheral) or touch lwIP outside its lock.
 * Handlers set a bit; the main loop executes and clears it.
 */
enum PendingAction : uint32_t {
    ACTION_CALIBRATE     = 1u << 0, ///< Recalibrate all digits
    ACTION_APPLY_MOTION  = 1u << 1, ///< Apply motion config to steppers
    ACTION_APPLY_SPI     = 1u << 2, ///< Apply SPI speed/duplex config
    ACTION_APPLY_DISPLAY = 1u << 3, ///< Apply display config (clock settings, boot show)
    ACTION_PROTO_RELOAD  = 1u << 4, ///< Start/stop protocol servers per config
};

extern volatile uint32_t g_pending_actions;

/** Requests an action to be executed by the main loop (safe from IRQ context). */
static inline void ipc_request_action(uint32_t mask) {
    uint32_t irq = save_and_disable_interrupts();
    g_pending_actions |= mask;
    restore_interrupts(irq);
}

/** Atomically fetches and clears all pending actions (main loop side). */
static inline uint32_t ipc_take_actions() {
    if (!g_pending_actions) return 0;
    uint32_t irq = save_and_disable_interrupts();
    uint32_t actions = g_pending_actions;
    g_pending_actions = 0;
    restore_interrupts(irq);
    return actions;
}

// ============================================================================
// --- MANUAL DIGIT STEPPING ---
// ============================================================================

/**
 * Pending manual step requests per digit (Web UI ▲ arrows).
 * Incremented from network callbacks, consumed by the main loop.
 */
extern volatile uint8_t g_pending_digit_steps[MAX_DIGITS];

/** Requests one manual flap step for a digit (safe from IRQ context). */
static inline void ipc_request_digit_step(uint8_t digit_index) {
    if (digit_index >= MAX_DIGITS) return;
    uint32_t irq = save_and_disable_interrupts();
    if (g_pending_digit_steps[digit_index] < 255) {
        g_pending_digit_steps[digit_index]++;
    }
    restore_interrupts(irq);
}

/** Atomically fetches and clears pending steps for a digit (main loop side). */
static inline uint8_t ipc_take_digit_steps(uint8_t digit_index) {
    if (digit_index >= MAX_DIGITS || !g_pending_digit_steps[digit_index]) return 0;
    uint32_t irq = save_and_disable_interrupts();
    uint8_t steps = g_pending_digit_steps[digit_index];
    g_pending_digit_steps[digit_index] = 0;
    restore_interrupts(irq);
    return steps;
}

#endif // IPC_H
