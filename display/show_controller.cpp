/**
 * @file show_controller.cpp
 * @brief Implementation of the show-stack controller.
 *
 * ## Screen sequencing
 *
 * The active (top) show walks its screens with a small state machine:
 *
 *   render screen → animate → (all digits settled) → dwell duration_s
 *        ↑                                                |
 *        └──────────────── next screen ←──────────────────┘
 *
 * The dwell timer starts only after the entry animation has completely
 * finished. Live content (clock/countdown/score) is re-rendered at a
 * 250 ms cadence and re-animated when it changes; such refreshes do NOT
 * restart the dwell timer.
 *
 * Wrapping past the last screen counts one rotation; a rotation-limited
 * show is popped when its count is reached. Timed shows expire relative
 * to their push time — even while buried under other shows.
 *
 * ## Formatting
 *
 * All rendered content passes through format_text(): uppercase ASCII,
 * center to the digit count, truncate. Operates on UTF-8 code points.
 */

#include "show_controller.h"
#include "../animation/animation_controller.h"
#include "../network/ntp_client.h"
#include "../network/wifi_manager.h"
#include "../util/utf8.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cctype>

#include "../digit/splitflap_digit.h"
#include "../ipc.h"
extern SplitFlapDigit g_all_digits[];

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** Byte size of a formatted display text buffer:
 *  one UTF-8 code point (≤ 4 bytes) per digit + terminator */
#define DISPLAY_TEXT_BYTES (MAX_DIGITS * 4 + 1)

/** Live content re-render cadence [ms] */
#define RENDER_INTERVAL_MS 250

/** Copy of display configuration (clock settings + boot show) */
static DisplayConfig g_display_config;

/** Number of digits on display */
static uint8_t g_num_digits = 0;

/** The show stack — index 0 = bottom, g_stack_size-1 = top (active) */
static Show g_stack[MAX_SHOWS];
static uint32_t g_push_ms[MAX_SHOWS];   ///< Push time for LIFETIME_TIMED expiry
static uint8_t g_stack_size = 0;

/** Active screen state */
static uint8_t g_screen_idx = 0;        ///< Current screen of the top show
static uint16_t g_rotations_done = 0;   ///< Completed rotations of the top show
static bool g_dwell_started = false;    ///< Dwell timer running (animation done)
static uint32_t g_dwell_start_ms = 0;
static bool g_force_render = false;     ///< Screen changed — render unconditionally
static uint32_t g_last_render_ms = 0;

/** Long-text paging: texts wider than the display walk through pages */
static uint8_t g_text_page = 0;         ///< Current page of the active TEXT screen
static uint8_t g_text_pages = 1;        ///< Total pages of the active TEXT screen

/** Page dwell used when a multi-page text screen has duration_s == 0 */
#define TEXT_PAGE_DWELL_S 5

/** Currently displayed text (UTF-8, one code point per digit) */
static char g_current_text[DISPLAY_TEXT_BYTES];

/** Previously applied text (for change detection) */
static char g_last_text[DISPLAY_TEXT_BYTES];

/** Scoreboard state */
static int16_t g_score_left = 0;
static int16_t g_score_right = 0;

// ============================================================================
// --- TIME & FORMAT HELPERS ---
// ============================================================================

/**
 * @brief Gets current local time from the NTP-synchronized epoch.
 */
static struct tm get_local_tm() {
    uint32_t epoch = ntp_get_epoch();
    epoch += (int32_t)g_display_config.timezone_offset * 3600;

    time_t t = (time_t)epoch;
    struct tm* tm_info = gmtime(&t);
    if (tm_info) return *tm_info;

    struct tm zero = {};
    zero.tm_mday = 1;
    return zero;
}

/**
 * @brief Formats text for the digit count (UTF-8 code-point aware).
 *
 * Shorter text is centered with spaces, longer text truncated, ASCII
 * uppercased, multi-byte characters passed through.
 */
static void format_text(const char* input, char* output, int num_digits) {
    int input_len = utf8_strlen(input);
    int padding = (input_len >= num_digits) ? 0 : (num_digits - input_len) / 2;

    int out_pos = 0;
    for (int i = 0; i < num_digits; i++) {
        int src_idx = i - padding;
        const char* cp = (src_idx >= 0 && src_idx < input_len)
                         ? utf8_at(input, src_idx) : nullptr;
        if (cp) {
            int len = utf8_seq_len(*cp);
            if (len == 1) {
                output[out_pos++] = (char)toupper((unsigned char)*cp);
            } else {
                for (int b = 0; b < len; b++) output[out_pos++] = cp[b];
            }
        } else {
            output[out_pos++] = ' ';
        }
    }
    output[out_pos] = '\0';
}

/** One token → value substitution for expand_tokens(). */
struct TokenValue {
    const char* token;  ///< e.g. "{d}"
    char value[12];
};

/**
 * @brief Expands {x} tokens in a format string.
 *
 * Unknown tokens are copied through verbatim, so a format typo is visible
 * on the display instead of silently vanishing.
 */
static void expand_tokens(const char* fmt, const TokenValue* tokens, int num_tokens,
                          char* out, int out_len) {
    int pos = 0;
    while (*fmt && pos < out_len - 1) {
        bool matched = false;
        if (*fmt == '{') {
            for (int t = 0; t < num_tokens; t++) {
                int tl = strlen(tokens[t].token);
                if (strncmp(fmt, tokens[t].token, tl) == 0) {
                    int vl = strlen(tokens[t].value);
                    if (pos + vl >= out_len - 1) vl = out_len - 1 - pos;
                    memcpy(out + pos, tokens[t].value, vl);
                    pos += vl;
                    fmt += tl;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) out[pos++] = *fmt++;
    }
    out[pos] = '\0';
}

// ============================================================================
// --- SCREEN RENDERING ---
// ============================================================================

/**
 * @brief Renders the content of one screen into a formatted display string.
 */
static void generate_screen_text(const ShowScreen* s, char* output) {
    char raw[MAX_TEXT_LEN];

    g_text_pages = 1; // only SCREEN_TEXT pages; reset for all other types

    switch (s->type) {
        case SCREEN_TEXT: {
            // Texts wider than the display are shown page by page; the
            // dwell logic advances g_text_page after each page's dwell
            int len = utf8_strlen(s->text);
            g_text_pages = (len > g_num_digits && g_num_digits > 0)
                           ? (uint8_t)((len + g_num_digits - 1) / g_num_digits)
                           : 1;
            if (g_text_page >= g_text_pages) g_text_page = 0;

            if (g_text_pages > 1) {
                const char* start = utf8_at(s->text, g_text_page * g_num_digits);
                format_text(start ? start : "", output, g_num_digits);
            } else {
                format_text(s->text, output, g_num_digits);
            }
            return;
        }

        case SCREEN_CLOCK:
        case SCREEN_DATE: {
            struct tm t = get_local_tm();
            int h12 = t.tm_hour % 12;
            if (h12 == 0) h12 = 12; // 12h clock has no hour 0

            if (s->text[0]) {
                // Per-screen format — clock and date share one token set,
                // so a single screen can combine time and date
                TokenValue tokens[9];
                tokens[0].token = "{hh}";
                snprintf(tokens[0].value, sizeof(tokens[0].value), "%02d", t.tm_hour);
                tokens[1].token = "{h12}";
                snprintf(tokens[1].value, sizeof(tokens[1].value), "%d", h12);
                tokens[2].token = "{mm}";
                snprintf(tokens[2].value, sizeof(tokens[2].value), "%02d", t.tm_min);
                tokens[3].token = "{ss}";
                snprintf(tokens[3].value, sizeof(tokens[3].value), "%02d", t.tm_sec);
                tokens[4].token = "{ap}";
                snprintf(tokens[4].value, sizeof(tokens[4].value), "%s",
                         t.tm_hour < 12 ? "AM" : "PM");
                tokens[5].token = "{DD}";
                snprintf(tokens[5].value, sizeof(tokens[5].value), "%02d", t.tm_mday);
                tokens[6].token = "{MM}";
                snprintf(tokens[6].value, sizeof(tokens[6].value), "%02d", t.tm_mon + 1);
                tokens[7].token = "{YYYY}";
                snprintf(tokens[7].value, sizeof(tokens[7].value), "%d", t.tm_year + 1900);
                tokens[8].token = "{YY}";
                snprintf(tokens[8].value, sizeof(tokens[8].value), "%02d", t.tm_year % 100);

                expand_tokens(s->text, tokens, 9, raw, sizeof(raw));
            } else if (s->type == SCREEN_CLOCK) {
                // Default: auto-fit to digit count, honor the 24h setting
                int h = g_display_config.clock_24h ? t.tm_hour : h12;
                if (g_num_digits >= 8) {
                    snprintf(raw, sizeof(raw), "%02d:%02d:%02d", h, t.tm_min, t.tm_sec);
                } else if (g_num_digits >= 5) {
                    snprintf(raw, sizeof(raw), "%02d:%02d", h, t.tm_min);
                } else {
                    snprintf(raw, sizeof(raw), "%02d%02d", h, t.tm_min);
                }
            } else {
                // Default date: auto-fit to digit count
                if (g_num_digits >= 8) {
                    snprintf(raw, sizeof(raw), "%02d.%02d.%02d",
                             t.tm_mday, t.tm_mon + 1, t.tm_year % 100);
                } else {
                    snprintf(raw, sizeof(raw), "%02d.%02d.", t.tm_mday, t.tm_mon + 1);
                }
            }
            break;
        }

        case SCREEN_COUNTDOWN: {
            uint32_t now = ntp_get_epoch();
            int64_t rem_signed = (int64_t)s->target_epoch - (int64_t)now;
            bool negative = (rem_signed < 0) && (s->countdown_end == CDEND_NEGATIVE);
            // STOP and DELETE both clamp at zero (deletion itself is
            // handled by expire_countdown_shows)
            uint32_t rem = (rem_signed > 0) ? (uint32_t)rem_signed
                          : (negative ? (uint32_t)(-rem_signed) : 0);

            TokenValue tokens[6];
            tokens[0].token = "{d}";
            snprintf(tokens[0].value, sizeof(tokens[0].value), "%u", (unsigned)(rem / 86400));
            tokens[1].token = "{h}";
            snprintf(tokens[1].value, sizeof(tokens[1].value), "%02u", (unsigned)((rem % 86400) / 3600));
            tokens[2].token = "{m}";
            snprintf(tokens[2].value, sizeof(tokens[2].value), "%02u", (unsigned)((rem % 3600) / 60));
            tokens[3].token = "{s}";
            snprintf(tokens[3].value, sizeof(tokens[3].value), "%02u", (unsigned)(rem % 60));
            tokens[4].token = "{H}"; // total hours — for "hours:minutes only" formats
            snprintf(tokens[4].value, sizeof(tokens[4].value), "%u", (unsigned)(rem / 3600));
            tokens[5].token = "{M}"; // total minutes
            snprintf(tokens[5].value, sizeof(tokens[5].value), "%u", (unsigned)(rem / 60));

            const char* fmt = s->text[0] ? s->text : "{d}D {h}:{m}";
            if (negative) {
                // Minus sign prepends the whole rendered value, so it works
                // with any format string
                raw[0] = '-';
                expand_tokens(fmt, tokens, 6, raw + 1, sizeof(raw) - 1);
            } else {
                expand_tokens(fmt, tokens, 6, raw, sizeof(raw));
            }
            break;
        }

        case SCREEN_TIMER: {
            // Stopwatch — elapsed time since target_epoch (start moment)
            uint32_t now = ntp_get_epoch();
            uint32_t rem = (now > s->target_epoch) ? (now - s->target_epoch) : 0;

            TokenValue tokens[6];
            tokens[0].token = "{d}";
            snprintf(tokens[0].value, sizeof(tokens[0].value), "%u", (unsigned)(rem / 86400));
            tokens[1].token = "{h}";
            snprintf(tokens[1].value, sizeof(tokens[1].value), "%02u", (unsigned)((rem % 86400) / 3600));
            tokens[2].token = "{m}";
            snprintf(tokens[2].value, sizeof(tokens[2].value), "%02u", (unsigned)((rem % 3600) / 60));
            tokens[3].token = "{s}";
            snprintf(tokens[3].value, sizeof(tokens[3].value), "%02u", (unsigned)(rem % 60));
            tokens[4].token = "{H}"; // total hours
            snprintf(tokens[4].value, sizeof(tokens[4].value), "%u", (unsigned)(rem / 3600));
            tokens[5].token = "{M}"; // total minutes
            snprintf(tokens[5].value, sizeof(tokens[5].value), "%u", (unsigned)(rem / 60));

            const char* fmt = s->text[0] ? s->text : "{H}:{m}:{s}";
            expand_tokens(fmt, tokens, 6, raw, sizeof(raw));
            break;
        }

        case SCREEN_STATUS: {
            // System state, most urgent first. While digits calibrate the
            // controller is paused entirely, so CALIBRATING only appears
            // for late recalibrations — but it keeps the priority explicit.
            bool calibrating = false, sensor_error = false;
            for (int i = 0; i < g_num_digits; i++) {
                DigitState ds = g_all_digits[i].state;
                if (ds == DIGIT_CALIB_SEARCH || ds == DIGIT_CALIB_OFFSET) calibrating = true;
                if (ds == DIGIT_ERROR) sensor_error = true;
            }
            WiFiState wifi = wifi_manager_get_state();

            const char* status;
            if (calibrating)                          status = "CALIBRATING";
            else if (sensor_error)                    status = "SENSOR ERR";
            else if (wifi == WIFI_STATE_AP_ACTIVE)    status = "AP MODE";
            else if (wifi == WIFI_STATE_CONNECTING)   status = "WIFI...";
            else if (wifi != WIFI_STATE_CONNECTED)    status = "NO WIFI";
            else if (!ntp_is_synced())                status = "NO TIME";
            else                                      status = "READY";

            snprintf(raw, sizeof(raw), "%s", status);
            break;
        }

        case SCREEN_SCORE: {
            TokenValue tokens[2];
            tokens[0].token = "{l}";
            snprintf(tokens[0].value, sizeof(tokens[0].value), "%d", g_score_left);
            tokens[1].token = "{r}";
            snprintf(tokens[1].value, sizeof(tokens[1].value), "%d", g_score_right);

            const char* fmt = s->text[0] ? s->text : "{l}:{r}";
            expand_tokens(fmt, tokens, 2, raw, sizeof(raw));
            break;
        }

        default:
            raw[0] = '\0';
            break;
    }

    format_text(raw, output, g_num_digits);
}

/**
 * @brief Applies new display text via the animation controller.
 *
 * No-op when the text equals the last applied one, so live screens only
 * animate when their content actually changes.
 */
static void apply_text(const char* new_text, const AnimationConfig* custom_anim) {
    if (strcmp(new_text, g_last_text) != 0) {
        strncpy(g_current_text, new_text, sizeof(g_current_text) - 1);
        g_current_text[sizeof(g_current_text) - 1] = '\0';
        strncpy(g_last_text, new_text, sizeof(g_last_text) - 1);
        g_last_text[sizeof(g_last_text) - 1] = '\0';

        printf("[SHOW] New text: \"%s\"\n", g_current_text);
        animation_set_text(g_current_text, custom_anim);
    }
}

/**
 * @brief Renders and applies the active screen's content.
 */
static void render_active_screen() {
    if (g_stack_size == 0) return;
    Show* show = &g_stack[g_stack_size - 1];
    if (show->num_screens == 0) return;
    if (g_screen_idx >= show->num_screens) g_screen_idx = 0;

    const ShowScreen* s = &show->screens[g_screen_idx];

    char text[DISPLAY_TEXT_BYTES];
    generate_screen_text(s, text);

    // Per-screen animation override: global config with replaced mode
    AnimationConfig anim = config_manager_get()->animation;
    if (s->anim_mode >= 0 && s->anim_mode <= ANIM_MODE_MAX) {
        anim.mode = (AnimationMode)s->anim_mode;
    }
    apply_text(text, &anim);
}

/**
 * @brief Blanks the display (all spaces).
 */
static void apply_blank() {
    char blank[MAX_DIGITS + 1];
    memset(blank, ' ', g_num_digits);
    blank[g_num_digits] = '\0';
    apply_text(blank, nullptr);
}

/**
 * @brief True while inside the configured quiet-hours window.
 *
 * During quiet hours no new content is applied — live screens freeze and
 * idle breathing is suppressed (split-flaps are loud). The window may
 * cross midnight; start == end disables it. Without NTP time the window
 * cannot be evaluated and is treated as inactive.
 */
static bool in_quiet_hours() {
    const QuietHoursConfig* q = &config_manager_get()->quiet;
    if (q->start_min == q->end_min) return false;
    if (!ntp_is_synced()) return false;

    struct tm t = get_local_tm();
    uint16_t now_min = (uint16_t)(t.tm_hour * 60 + t.tm_min);

    if (q->start_min < q->end_min) {
        return now_min >= q->start_min && now_min < q->end_min;
    }
    return now_min >= q->start_min || now_min < q->end_min; // crosses midnight
}

// ============================================================================
// --- DIGIT READINESS ---
// ============================================================================

/** Calibrating digits block all content updates (messages stay pending). */
static bool all_digits_ready() {
    for (int i = 0; i < g_num_digits; i++) {
        if (g_all_digits[i].state == DIGIT_INIT ||
            g_all_digits[i].state == DIGIT_CALIB_SEARCH ||
            g_all_digits[i].state == DIGIT_CALIB_OFFSET) {
            return false;
        }
    }
    return true;
}

/**
 * @brief True when the entry animation is completely finished.
 *
 * ERROR digits count as settled — digit_set_target() refuses to move them,
 * so a failed sensor cannot freeze the dwell timer of the whole display.
 * Multi-phase animations (typewriter, blank wipe, ...) count as unsettled
 * between their phases even while no digit is moving.
 */
static bool all_digits_settled() {
    if (animation_transition_active()) return false;
    for (int i = 0; i < g_num_digits; i++) {
        if (g_all_digits[i].delay_active) return false;
        if (g_all_digits[i].state == DIGIT_MOVING) return false;
    }
    return true;
}

// ============================================================================
// --- STACK OPERATIONS ---
// ============================================================================

/**
 * @brief Starts displaying the current top show from its first screen.
 */
static void activate_top() {
    g_screen_idx = 0;
    g_rotations_done = 0;
    g_dwell_started = false;
    g_force_render = true;
    g_text_page = 0;

    if (g_stack_size == 0) {
        apply_blank();
    } else {
        printf("[SHOW] Active: \"%s\" (%d screens)\n",
               g_stack[g_stack_size - 1].name, g_stack[g_stack_size - 1].num_screens);
    }
}

/**
 * @brief Removes the show at stack index i (0 = bottom).
 *
 * @return true if the removed show was the active (top) one
 */
static bool stack_remove_at(uint8_t i) {
    if (i >= g_stack_size) return false;
    bool was_top = (i == g_stack_size - 1);
    for (uint8_t k = i; k + 1 < g_stack_size; k++) {
        g_stack[k] = g_stack[k + 1];
        g_push_ms[k] = g_push_ms[k + 1];
    }
    g_stack_size--;
    return was_top;
}

/** Finds a show by name. @return stack index or -1 */
static int stack_find(const char* name) {
    for (int i = 0; i < g_stack_size; i++) {
        if (strcmp(g_stack[i].name, name) == 0) return i;
    }
    return -1;
}

/**
 * @brief Pushes a show on top of the stack.
 *
 * An existing show with the same name is removed first (re-pushing brings
 * it to the top with fresh lifetime). On overflow the oldest non-permanent
 * show is evicted; if all are permanent, the current top is replaced.
 */
static void stack_push(const Show* show) {
    int existing = stack_find(show->name);
    if (existing >= 0) stack_remove_at((uint8_t)existing);

    if (g_stack_size >= MAX_SHOWS) {
        int evict = -1;
        for (int i = 0; i < g_stack_size; i++) {
            if (g_stack[i].lifetime != LIFETIME_PERMANENT) { evict = i; break; }
        }
        if (evict < 0) evict = g_stack_size - 1;
        printf("[SHOW] Stack full — evicting \"%s\"\n", g_stack[evict].name);
        stack_remove_at((uint8_t)evict);
    }

    g_stack[g_stack_size] = *show;
    g_push_ms[g_stack_size] = to_ms_since_boot(get_absolute_time());
    g_stack_size++;

    printf("[SHOW] Pushed \"%s\" (lifetime=%d, screens=%d, stack=%d)\n",
           show->name, (int)show->lifetime, show->num_screens, g_stack_size);
    activate_top();
}

/**
 * @brief Removes shows whose LIFETIME_TIMED duration elapsed (any position).
 */
static void expire_timed_shows() {
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    bool top_changed = false;

    for (int i = g_stack_size - 1; i >= 0; i--) {
        if (g_stack[i].lifetime != LIFETIME_TIMED) continue;
        uint32_t life_ms = g_stack[i].duration_s * 1000u;
        if ((now_ms - g_push_ms[i]) >= life_ms) {
            printf("[SHOW] \"%s\" expired (time)\n", g_stack[i].name);
            top_changed |= stack_remove_at((uint8_t)i);
        }
    }
    if (top_changed) activate_top();
}

/**
 * @brief Removes shows containing a countdown screen with CDEND_DELETE
 *        whose target has been reached (any stack position).
 *
 * Skipped until NTP has synced — without valid time every target would
 * look expired.
 */
static void expire_countdown_shows() {
    if (!ntp_is_synced()) return;
    uint32_t now = ntp_get_epoch();
    bool top_changed = false;

    for (int i = g_stack_size - 1; i >= 0; i--) {
        bool expired = false;
        for (int sc = 0; sc < g_stack[i].num_screens; sc++) {
            const ShowScreen* s = &g_stack[i].screens[sc];
            if (s->type == SCREEN_COUNTDOWN &&
                s->countdown_end == CDEND_DELETE &&
                s->target_epoch != 0 && now >= s->target_epoch) {
                expired = true;
                break;
            }
        }
        if (expired) {
            printf("[SHOW] \"%s\" expired (countdown reached zero)\n", g_stack[i].name);
            top_changed |= stack_remove_at((uint8_t)i);
        }
    }
    if (top_changed) activate_top();
}

/**
 * @brief Pops the active show (rotations complete) and reverts to the one below.
 */
static void pop_active_show() {
    if (g_stack_size == 0) return;
    printf("[SHOW] \"%s\" finished (%d rotations)\n",
           g_stack[g_stack_size - 1].name, g_rotations_done);
    stack_remove_at(g_stack_size - 1);
    activate_top();
}

// ============================================================================
// --- SHOW CONTROLLER — IMPLEMENTATION ---
// ============================================================================

void show_controller_init(const DisplayConfig* display_cfg, uint8_t num_digits) {
    g_display_config = *display_cfg;
    g_num_digits = num_digits;
    g_stack_size = 0;
    g_score_left = 0;
    g_score_right = 0;

    memset(g_current_text, ' ', num_digits);
    g_current_text[num_digits] = '\0';
    memset(g_last_text, 0, sizeof(g_last_text));

    if (g_display_config.boot_show.num_screens > 0) {
        stack_push(&g_display_config.boot_show);
    }

    printf("[SHOW] Initialized (%d digits, boot show \"%s\", %d screens)\n",
           num_digits, g_display_config.boot_show.name,
           g_display_config.boot_show.num_screens);
}

void show_controller_update() {
    if (g_num_digits == 0) return;

    // Block all updates (mailbox and automatic) while digits calibrate.
    // Messages stay pending in the mailbox until digits are ready.
    if (!all_digits_ready()) return;

    // 1. Scoreboard updates (independent of the show mailbox)
    int16_t sl, sr;
    bool is_delta;
    if (ipc_take_score(&sl, &sr, &is_delta)) {
        if (is_delta) {
            g_score_left += sl;
            g_score_right += sr;
        } else {
            g_score_left = sl;
            g_score_right = sr;
        }
        if (g_score_left < 0) g_score_left = 0;
        if (g_score_right < 0) g_score_right = 0;
        printf("[SHOW] Score: %d:%d\n", g_score_left, g_score_right);
        // A visible SCORE screen re-renders at the next live-render tick
    }

    // 2. Show stack commands from network callbacks
    ShowMessage msg;
    if (ipc_take_show_message(&msg)) {
        switch (msg.cmd) {
            case CMD_PUSH_SHOW: {
                if (msg.show.num_screens == 0) break;
                int existing = msg.in_place ? stack_find(msg.show.name) : -1;
                if (existing >= 0) {
                    // In-place edit — keep the stack position, restart the
                    // timed lifetime from the edit
                    g_stack[existing] = msg.show;
                    g_push_ms[existing] = to_ms_since_boot(get_absolute_time());
                    printf("[SHOW] Updated \"%s\" in place (pos %d)\n",
                           msg.show.name, existing);
                    if (existing == g_stack_size - 1) activate_top();
                } else {
                    stack_push(&msg.show);
                }
                break;
            }

            case CMD_DELETE_SHOW: {
                int idx = stack_find(msg.name);
                if (idx >= 0) {
                    printf("[SHOW] Deleting \"%s\"\n", msg.name);
                    if (stack_remove_at((uint8_t)idx)) activate_top();
                }
                break;
            }

            case CMD_MOVE_SHOW: {
                int idx = stack_find(msg.name);
                if (idx < 0) break;
                int to = idx + (msg.move_dir > 0 ? 1 : -1);
                if (to < 0 || to >= g_stack_size) break;

                Show tmp_show = g_stack[idx];
                g_stack[idx] = g_stack[to];
                g_stack[to] = tmp_show;
                uint32_t tmp_ms = g_push_ms[idx];
                g_push_ms[idx] = g_push_ms[to];
                g_push_ms[to] = tmp_ms;

                printf("[SHOW] Moved \"%s\" %d -> %d\n", msg.name, idx, to);
                // If the swap touched the top, the displayed show changed
                if (idx == g_stack_size - 1 || to == g_stack_size - 1) activate_top();
                break;
            }

            case CMD_CLEAR:
                printf("[SHOW] Clear — stack emptied\n");
                g_stack_size = 0;
                activate_top(); // blanks the display
                break;
        }
    }

    // 3. Timed lifetime expiry (applies to buried shows too), and
    //    countdown screens set to delete their show at zero
    expire_timed_shows();
    expire_countdown_shows();

    if (g_stack_size == 0) return; // blank display, nothing to sequence

    Show* show = &g_stack[g_stack_size - 1];
    if (show->num_screens == 0) return;
    if (g_screen_idx >= show->num_screens) g_screen_idx = 0;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // 4. Quiet hours — hold all content changes (stack commands above have
    //    already been processed; they take effect when the window ends)
    bool quiet = in_quiet_hours();
    animation_set_suppressed(quiet);
    if (quiet) return;

    // 5. Render content — immediately on screen change, then at the live
    //    cadence so clock/countdown/score screens update in place
    if (g_force_render || (now_ms - g_last_render_ms) >= RENDER_INTERVAL_MS) {
        g_force_render = false;
        g_last_render_ms = now_ms;
        render_active_screen();
    }

    // 6. The dwell timer starts only after the animation completely finished
    if (!all_digits_settled()) return;

    if (!g_dwell_started) {
        g_dwell_started = true;
        g_dwell_start_ms = now_ms;
        return;
    }

    // 7. Dwell expiry → advance page / next screen / count rotation
    uint16_t duration_s = show->screens[g_screen_idx].duration_s;

    // Multi-page text keeps paging even on "forever" screens
    uint32_t dwell_s = duration_s;
    if (g_text_pages > 1 && dwell_s == 0) dwell_s = TEXT_PAGE_DWELL_S;
    if (dwell_s == 0) return; // indefinite single-page screen

    if ((now_ms - g_dwell_start_ms) < dwell_s * 1000u) return;

    // More pages of the current text screen → next page, same screen
    if (g_text_page + 1 < g_text_pages) {
        g_text_page++;
        g_dwell_started = false;
        g_force_render = true;
        return;
    }
    g_text_page = 0;

    // A "forever" multi-page screen wraps around its pages endlessly
    if (duration_s == 0) {
        g_dwell_started = false;
        g_force_render = true;
        return;
    }

    g_screen_idx++;
    if (g_screen_idx >= show->num_screens) {
        g_screen_idx = 0;
        g_rotations_done++;
        if (show->lifetime == LIFETIME_ROTATIONS &&
            g_rotations_done >= show->rotations) {
            pop_active_show();
            return;
        }
    }
    g_dwell_started = false;
    g_force_render = true;
}

void show_controller_set_config(const DisplayConfig* display_cfg, uint8_t num_digits) {
    g_display_config = *display_cfg;
    g_num_digits = num_digits;

    // Replace the boot show wherever it sits (or restore it at the bottom
    // if the stack was cleared) without touching the other shows
    const Show* boot = &g_display_config.boot_show;
    if (boot->num_screens == 0) return;

    int idx = stack_find(boot->name);
    if (idx >= 0) {
        g_stack[idx] = *boot;
        g_push_ms[idx] = to_ms_since_boot(get_absolute_time());
        if (idx == g_stack_size - 1) activate_top(); // visible — restart from screen 0
    } else if (g_stack_size < MAX_SHOWS) {
        // Insert at the bottom
        for (int k = g_stack_size; k > 0; k--) {
            g_stack[k] = g_stack[k - 1];
            g_push_ms[k] = g_push_ms[k - 1];
        }
        g_stack[0] = *boot;
        g_push_ms[0] = to_ms_since_boot(get_absolute_time());
        g_stack_size++;
        if (g_stack_size == 1) activate_top();
    }
    printf("[SHOW] Display config applied (boot show \"%s\")\n", boot->name);
}

const char* show_controller_get_current_text() {
    return g_current_text;
}

/**
 * @brief Replaces the index-th code point of a UTF-8 string in place.
 *
 * Old and new code point can have different byte lengths — the tail is
 * shifted. Does nothing if the result would not fit in buf_size bytes.
 */
static void replace_code_point(char* buf, int buf_size, int index, const char* new_cp) {
    const char* cp = utf8_at(buf, index);
    if (!cp || !new_cp || !*new_cp) return;

    int offset = (int)(cp - buf);
    int old_len = utf8_seq_len(*cp);
    int new_len = utf8_seq_len(*new_cp);
    int tail_len = (int)strlen(cp + old_len);

    if (offset + new_len + tail_len + 1 > buf_size) return;

    memmove(buf + offset + new_len, cp + old_len, tail_len + 1);
    memcpy(buf + offset, new_cp, new_len);
}

void show_controller_note_manual_step(uint8_t digit_index, const char* new_char) {
    if (digit_index >= g_num_digits) return;

    // Keep the reported current text in sync with the physical flaps, and
    // g_last_text with it so the change detector doesn't animate the digit
    // back at the next render tick
    replace_code_point(g_current_text, sizeof(g_current_text), digit_index, new_char);
    replace_code_point(g_last_text, sizeof(g_last_text), digit_index, new_char);

    // On a TEXT screen the manual step edits the displayed string: store the
    // formatted current text as the screen content (stable under format_text,
    // since its length equals the digit count), so screen wraps or rotations
    // don't revert the digit
    if (g_stack_size > 0) {
        Show* show = &g_stack[g_stack_size - 1];
        if (g_screen_idx < show->num_screens &&
            show->screens[g_screen_idx].type == SCREEN_TEXT) {
            strncpy(show->screens[g_screen_idx].text, g_current_text,
                    sizeof(show->screens[g_screen_idx].text) - 1);
            show->screens[g_screen_idx].text[sizeof(show->screens[g_screen_idx].text) - 1] = '\0';
        }
    }
}

// ============================================================================
// --- STATUS INTROSPECTION ---
// ============================================================================

uint8_t show_controller_stack_size() {
    return g_stack_size;
}

const Show* show_controller_stack_at(uint8_t i) {
    if (i >= g_stack_size) return nullptr;
    return &g_stack[i];
}

uint8_t show_controller_active_screen() {
    return g_screen_idx;
}

void show_controller_get_score(int16_t* left, int16_t* right) {
    if (left) *left = g_score_left;
    if (right) *right = g_score_right;
}
