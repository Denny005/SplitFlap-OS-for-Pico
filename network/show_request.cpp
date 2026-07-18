/**
 * @file show_request.cpp
 * @brief Implementation of the shared show command parser.
 *
 * See show_request.h for the command grammar. Everything here runs in
 * lwIP IRQ context: parse strings, build a Show, post it to the main loop
 * through the IPC mailbox.
 */

#include "show_request.h"
#include "../display/show_controller.h"
#include "../network/wifi_manager.h"
#include "../network/ntp_client.h"
#include "../util/json_mini.h"
#include "../ipc.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstring>

extern uint8_t g_num_active_digits;

// ============================================================================
// --- PARSE HELPERS ---
// ============================================================================

/** Maps a screen type given as string or number to ScreenType. @return -1 on error */
static int parse_screen_type(const char* json, int json_len, const char* key) {
    char str[16];
    if (json_find_string(json, json_len, key, str, sizeof(str))) {
        if (strcmp(str, "text") == 0) return SCREEN_TEXT;
        if (strcmp(str, "clock") == 0 || strcmp(str, "time") == 0) return SCREEN_CLOCK;
        if (strcmp(str, "date") == 0) return SCREEN_DATE;
        if (strcmp(str, "countdown") == 0) return SCREEN_COUNTDOWN;
        if (strcmp(str, "score") == 0) return SCREEN_SCORE;
        if (strcmp(str, "status") == 0) return SCREEN_STATUS;
        if (strcmp(str, "timer") == 0) return SCREEN_TIMER;
        // Numeric value — json_find_string fails on numbers, so this branch
        // only sees unknown words
        return -1;
    }
    int v;
    if (json_find_int(json, json_len, key, &v) && v >= 0 && v <= SCREEN_TYPE_MAX) return v;
    return SCREEN_TEXT; // key absent — default
}

/** Maps a countdown end behavior given as string or number. @return -1 on error */
static int parse_countdown_end(const char* json, int json_len, const char* key) {
    char str[16];
    if (json_find_string(json, json_len, key, str, sizeof(str))) {
        if (strcmp(str, "stop") == 0) return CDEND_STOP;
        if (strcmp(str, "delete") == 0) return CDEND_DELETE;
        if (strcmp(str, "negative") == 0) return CDEND_NEGATIVE;
        return -1;
    }
    int v;
    if (json_find_int(json, json_len, key, &v) && v >= 0 && v <= CDEND_NEGATIVE) return v;
    return CDEND_STOP; // key absent — default
}

/**
 * @brief Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
 */
static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int)doe - 719468;
}

/**
 * @brief Parses "YYYY-MM-DDTHH:MM[:SS]" (also with a space separator) as
 *        display-local time and converts to UTC epoch seconds.
 *
 * @return epoch, or 0 on parse error
 */
static uint32_t parse_iso_local(const char* iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    int n = sscanf(iso, "%d-%d-%d%*[T ]%d:%d:%d", &y, &mo, &d, &h, &mi, &s);
    if (n < 5 || y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;

    int64_t epoch = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
    epoch -= (int64_t)config_manager_get()->display.timezone_offset * 3600;
    return (epoch > 0) ? (uint32_t)epoch : 0;
}

// ============================================================================
// --- SHOW PARSING ---
// ============================================================================

bool show_request_parse_show(const char* json, int json_len, Show* out,
                             char* err, int err_len) {
    out->set_defaults();

    if (!json_find_string(json, json_len, "name", out->name, sizeof(out->name))
        || out->name[0] == '\0') {
        // No name given — generate a unique one. Time and a counter are
        // mixed so rapid pushes and pushes across reboots both differ.
        static uint16_t name_seq = 0;
        name_seq++;
        snprintf(out->name, sizeof(out->name), "show-%04x",
                 (unsigned)((to_ms_since_boot(get_absolute_time()) ^
                             ((uint32_t)name_seq << 4)) & 0xFFFF));
    }

    // --- Lifetime ---
    char life[16];
    int int_val;
    if (json_find_string(json, json_len, "lifetime", life, sizeof(life))) {
        if (strcmp(life, "permanent") == 0) {
            out->lifetime = LIFETIME_PERMANENT;
        } else if (strcmp(life, "timed") == 0 || strcmp(life, "time") == 0) {
            out->lifetime = LIFETIME_TIMED;
        } else if (strcmp(life, "rotations") == 0) {
            out->lifetime = LIFETIME_ROTATIONS;
        } else if (strcmp(life, "once") == 0) {
            out->lifetime = LIFETIME_ROTATIONS;
            out->rotations = 1;
        } else {
            snprintf(err, err_len, "unknown lifetime");
            return false;
        }
    } else if (json_find_int(json, json_len, "lifetime", &int_val)) {
        if (int_val < 0 || int_val > LIFETIME_ROTATIONS) {
            snprintf(err, err_len, "unknown lifetime");
            return false;
        }
        out->lifetime = (ShowLifetime)int_val;
    } // absent → permanent

    if (json_find_int(json, json_len, "duration", &int_val) && int_val > 0)
        out->duration_s = (uint32_t)int_val;
    if (json_find_int(json, json_len, "rotations", &int_val) && int_val > 0)
        out->rotations = (uint16_t)int_val;

    if (out->lifetime == LIFETIME_TIMED && out->duration_s == 0) {
        snprintf(err, err_len, "timed show needs duration");
        return false;
    }

    // --- Screens ---
    int num_screens = 1;
    json_find_int(json, json_len, "screens", &num_screens);
    if (num_screens < 1) num_screens = 1;
    if (num_screens > MAX_SHOW_SCREENS) num_screens = MAX_SHOW_SCREENS;
    out->num_screens = (uint8_t)num_screens;

    for (int i = 0; i < num_screens; i++) {
        ShowScreen* s = &out->screens[i];
        char key[24];
        char str[MAX_TEXT_LEN];
        uint32_t u32_val;

        snprintf(key, sizeof(key), "s%d_type", i);
        int type = parse_screen_type(json, json_len, key);
        if (type < 0) {
            snprintf(err, err_len, "bad s%d_type", i);
            return false;
        }
        s->type = (ScreenType)type;

        snprintf(key, sizeof(key), "s%d_text", i);
        if (json_find_string(json, json_len, key, str, sizeof(str))) {
            strncpy(s->text, str, sizeof(s->text) - 1);
            s->text[sizeof(s->text) - 1] = '\0';
        }

        snprintf(key, sizeof(key), "s%d_dur", i);
        if (json_find_int(json, json_len, key, &int_val) && int_val >= 0)
            s->duration_s = (uint16_t)((int_val > 65535) ? 65535 : int_val);

        snprintf(key, sizeof(key), "s%d_anim", i);
        if (json_find_int(json, json_len, key, &int_val) &&
            int_val >= -1 && int_val <= ANIM_MODE_MAX)
            s->anim_mode = (int8_t)int_val;

        snprintf(key, sizeof(key), "s%d_cdend", i);
        int cdend = parse_countdown_end(json, json_len, key);
        if (cdend < 0) {
            snprintf(err, err_len, "bad s%d_cdend", i);
            return false;
        }
        s->countdown_end = (uint8_t)cdend;

        snprintf(key, sizeof(key), "s%d_target", i);
        if (json_find_u32(json, json_len, key, &u32_val))
            s->target_epoch = u32_val;

        snprintf(key, sizeof(key), "s%d_target_iso", i);
        if (json_find_string(json, json_len, key, str, sizeof(str))) {
            uint32_t epoch = parse_iso_local(str);
            if (epoch == 0) {
                snprintf(err, err_len, "bad s%d_target_iso", i);
                return false;
            }
            s->target_epoch = epoch;
        }

        if (s->type == SCREEN_COUNTDOWN && s->target_epoch == 0) {
            snprintf(err, err_len, "countdown s%d needs target", i);
            return false;
        }

        // Timer without an explicit start time starts counting from "now"
        if (s->type == SCREEN_TIMER && s->target_epoch == 0) {
            s->target_epoch = ntp_get_epoch();
        }
    }

    return true;
}

// ============================================================================
// --- COMMANDS ---
// ============================================================================

void show_request_quick_text(const char* text) {
    ShowMessage msg;
    msg.cmd = CMD_PUSH_SHOW;
    msg.in_place = false;
    msg.move_dir = 0;
    msg.show.set_defaults();
    strncpy(msg.show.name, "text", sizeof(msg.show.name) - 1);
    msg.show.lifetime = LIFETIME_PERMANENT;
    msg.show.num_screens = 1;
    msg.show.screens[0].type = SCREEN_TEXT;
    msg.show.screens[0].duration_s = 0;
    strncpy(msg.show.screens[0].text, text, sizeof(msg.show.screens[0].text) - 1);
    msg.show.screens[0].text[sizeof(msg.show.screens[0].text) - 1] = '\0';
    ipc_post_show_message(&msg);
}

int show_request_build_status(char* buf, int buf_len) {
    int16_t sl, sr;
    show_controller_get_score(&sl, &sr);

    uint8_t stack = show_controller_stack_size();
    const Show* top = stack ? show_controller_stack_at(stack - 1) : nullptr;

    return snprintf(buf, buf_len,
        "{\"status\":\"ok\",\"ip\":\"%s\",\"text\":\"%s\",\"show\":\"%s\","
        "\"stack\":%d,\"score\":[%d,%d],\"digits\":%d,\"ntp\":%s}",
        wifi_manager_get_ip(),
        show_controller_get_current_text(),
        top ? top->name : "",
        stack, sl, sr,
        g_num_active_digits,
        ntp_is_synced() ? "true" : "false");
}

bool show_request_handle_json(const char* json, int json_len,
                              char* resp, int resp_len) {
    char cmd[16] = "";
    json_find_string(json, json_len, "cmd", cmd, sizeof(cmd));

    // Push show — explicit cmd or implied by presence of a name
    if (strcmp(cmd, "show") == 0 || (cmd[0] == '\0' && strstr(json, "\"name\""))) {
        ShowMessage msg;
        msg.cmd = CMD_PUSH_SHOW;
        msg.move_dir = 0;
        msg.in_place = false;
        json_find_bool(json, json_len, "in_place", &msg.in_place);
        char err[48];
        if (!show_request_parse_show(json, json_len, &msg.show, err, sizeof(err))) {
            snprintf(resp, resp_len, "{\"error\":\"%s\"}", err);
            return false;
        }
        ipc_post_show_message(&msg);
        snprintf(resp, resp_len, "{\"status\":\"ok\",\"show\":\"%s\"}", msg.show.name);
        return true;
    }

    if (strcmp(cmd, "delete") == 0) {
        ShowMessage msg;
        msg.cmd = CMD_DELETE_SHOW;
        msg.in_place = false;
        msg.move_dir = 0;
        if (!json_find_string(json, json_len, "name", msg.name, sizeof(msg.name))
            || msg.name[0] == '\0') {
            snprintf(resp, resp_len, "{\"error\":\"missing show name\"}");
            return false;
        }
        ipc_post_show_message(&msg);
        snprintf(resp, resp_len, "{\"status\":\"ok\"}");
        return true;
    }

    if (strcmp(cmd, "move") == 0) {
        ShowMessage msg;
        msg.cmd = CMD_MOVE_SHOW;
        msg.in_place = false;
        int dir = 0;
        if (!json_find_string(json, json_len, "name", msg.name, sizeof(msg.name))
            || msg.name[0] == '\0' || !json_find_int(json, json_len, "dir", &dir)
            || dir == 0) {
            snprintf(resp, resp_len, "{\"error\":\"move needs name and dir\"}");
            return false;
        }
        msg.move_dir = (dir > 0) ? 1 : -1;
        ipc_post_show_message(&msg);
        snprintf(resp, resp_len, "{\"status\":\"ok\"}");
        return true;
    }

    if (strcmp(cmd, "clear") == 0) {
        ShowMessage msg;
        msg.cmd = CMD_CLEAR;
        msg.in_place = false;
        msg.move_dir = 0;
        ipc_post_show_message(&msg);
        snprintf(resp, resp_len, "{\"status\":\"ok\"}");
        return true;
    }

    if (strcmp(cmd, "text") == 0) {
        char text[MAX_TEXT_LEN];
        if (!json_find_string(json, json_len, "text", text, sizeof(text))
            || text[0] == '\0') {
            snprintf(resp, resp_len, "{\"error\":\"missing text\"}");
            return false;
        }
        show_request_quick_text(text);
        snprintf(resp, resp_len, "{\"status\":\"ok\"}");
        return true;
    }

    if (strcmp(cmd, "score") == 0) {
        int l, r, dl, dr;
        bool has_set = json_find_int(json, json_len, "left", &l)
                     | json_find_int(json, json_len, "right", &r);
        bool has_delta = json_find_int(json, json_len, "dl", &dl)
                       | json_find_int(json, json_len, "dr", &dr);
        if (has_delta) {
            if (!json_find_int(json, json_len, "dl", &dl)) dl = 0;
            if (!json_find_int(json, json_len, "dr", &dr)) dr = 0;
            ipc_request_score((int16_t)dl, (int16_t)dr, true);
        } else if (has_set) {
            if (!json_find_int(json, json_len, "left", &l)) l = 0;
            if (!json_find_int(json, json_len, "right", &r)) r = 0;
            ipc_request_score((int16_t)l, (int16_t)r, false);
        } else {
            snprintf(resp, resp_len, "{\"error\":\"score needs left/right or dl/dr\"}");
            return false;
        }
        snprintf(resp, resp_len, "{\"status\":\"ok\"}");
        return true;
    }

    if (strcmp(cmd, "calibrate") == 0) {
        // Executed by the main loop — digit state is not IRQ-safe
        ipc_request_action(ACTION_CALIBRATE);
        snprintf(resp, resp_len, "{\"status\":\"ok\"}");
        return true;
    }

    if (strcmp(cmd, "status") == 0) {
        show_request_build_status(resp, resp_len);
        return true;
    }

    snprintf(resp, resp_len, "{\"error\":\"unknown command\"}");
    return false;
}
