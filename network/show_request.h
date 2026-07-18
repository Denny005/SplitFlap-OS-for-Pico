/**
 * @file show_request.h
 * @brief Shared flat-JSON command grammar for HTTP, UDP and MQTT.
 *
 * All three protocols accept the same JSON commands. The parser runs in
 * lwIP IRQ context — it only does string work and posts the resulting
 * action to the main loop via IPC (ipc.h), it never touches display or
 * digit state directly.
 *
 * ## Command grammar (flat JSON — nested arrays are not supported by the
 * lightweight parser, screens use prefixed keys)
 *
 * Push a show (cmd may be omitted when "name" and "screens" are present):
 * ```json
 * {
 *   "cmd": "show",
 *   "name": "goal",              // omitted/empty = a unique name is generated
 *   "lifetime": "once",          // "permanent" | "timed" | "rotations" | "once"
 *   "duration": 60,              // [s] for "timed"
 *   "rotations": 3,              // for "rotations"
 *   "screens": 2,
 *   "s0_type": "text",           // "text"|"clock"|"date"|"countdown"|"score"|"status"|"timer" (or 0-6)
 *   "s0_text": "GOAL!",          // text content / countdown/score format string
 *   "s0_dur": 5,                 // dwell [s] AFTER the animation finished; 0 = forever
 *   "s0_anim": 3,                // animation mode 0-17; -1/omitted = global setting
 *   "s1_type": "countdown",
 *   "s1_target": 1798761600,     // countdown target as UTC epoch seconds, or:
 *   "s1_target_iso": "2026-12-31T18:00",  // local time (display timezone)
 *   "s1_cdend": "stop",          // at zero: "stop" (0) | "delete" show (1) | "negative" (2)
 *   "s1_dur": 5
 * }
 * ```
 *
 * The "status" screen type shows the live system state (CALIBRATING /
 * SENSOR ERR / AP MODE / WIFI... / NO WIFI / NO TIME / READY) and ignores
 * the text field. A push without a name never replaces an existing show —
 * every unnamed push creates a new one (delete them by the generated name
 * shown in the reply/stack).
 *
 * A push with `"in_place": true` replaces an existing show of that name at
 * its current stack position (used by the Web UI editor) instead of moving
 * it to the top.
 *
 * Screen format tokens (in s{i}_text):
 * - Countdown: {d} days, {h} hours (00-23), {m} minutes, {s} seconds,
 *   {H} total hours, {M} total minutes. Default "{d}D {h}:{m}".
 * - Clock/date (shared set — one screen can combine both): {hh} 00-23,
 *   {h12} 1-12, {mm}, {ss}, {ap} AM/PM, {DD}, {MM}, {YY}, {YYYY}.
 *   Empty = auto format fitted to the digit count (24h setting applies).
 * - Score: {l}, {r}. Default "{l}:{r}".
 *
 * Other commands:
 * ```json
 * {"cmd":"delete","name":"goal"}
 * {"cmd":"move","name":"goal","dir":1}     // 1 = toward top, -1 = toward bottom
 * {"cmd":"clear"}
 * {"cmd":"text","text":"HELLO"}            // permanent single-screen show "text"
 * {"cmd":"score","left":3,"right":2}       // set absolute
 * {"cmd":"score","dl":1,"dr":0}            // increment/decrement
 * {"cmd":"calibrate"}
 * {"cmd":"status"}                          // reply only (UDP/MQTT)
 * ```
 */

#ifndef SHOW_REQUEST_H
#define SHOW_REQUEST_H

#include "../config/config_manager.h"

/**
 * @brief Parses a JSON command and posts the action via IPC.
 *
 * Safe to call from lwIP IRQ context.
 *
 * @param json      JSON command string
 * @param json_len  Length of json
 * @param resp      Output buffer for the JSON response
 * @param resp_len  Size of resp
 * @return          true if the command was accepted (resp = ok/status),
 *                  false on error (resp = {"error":...})
 */
bool show_request_handle_json(const char* json, int json_len,
                              char* resp, int resp_len);

/**
 * @brief Parses only a show push out of a JSON body (used by POST /api/show).
 *
 * @param json      JSON string
 * @param json_len  Length of json
 * @param out       Receives the parsed show
 * @param err       Output buffer for an error description
 * @param err_len   Size of err
 * @return          true if a valid show was parsed
 */
bool show_request_parse_show(const char* json, int json_len, Show* out,
                             char* err, int err_len);

/**
 * @brief Pushes a permanent single-TEXT-screen show named "text".
 *
 * Backing for the quick-text box and the {"cmd":"text"} command.
 */
void show_request_quick_text(const char* text);

/**
 * @brief Builds a compact status JSON (used as UDP/MQTT status reply).
 */
int show_request_build_status(char* buf, int buf_len);

#endif // SHOW_REQUEST_H
