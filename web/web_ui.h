/**
 * @file web_ui.h
 * @brief HTML/CSS/JS generator for the web interface.
 *
 * This module contains the complete web interface for configuration
 * and control of the split-flap display. HTML, CSS, and JavaScript are
 * embedded directly in the code as constant strings.
 *
 * ## Web UI Features
 *
 * - Dashboard: live digit view, quick controls, show stack, scoreboard
 * - Motion: speed, acceleration, animation mode, motor guard
 * - Digits: digit management (add/remove, per-digit settings)
 * - Charsets: named character sets assignable to digits
 * - Hardware: shift register / SPI configuration
 * - Network: WiFi configuration (SSID, password, AP mode)
 * - Protocols: enable/disable HTTP, UDP, MQTT + parameters
 * - System: clock, quiet hours, scheduler, security, firmware, reset
 *
 * ## Architecture
 *
 * The Web UI is a Single Page Application (SPA) implemented purely in
 * vanilla HTML/CSS/JS (no frameworks — memory saving).
 * It talks to the REST API via fetch().
 *
 * @note The HTML is stored in flash (const char[]) — it does not consume RAM.
 */

#ifndef WEB_UI_H
#define WEB_UI_H

// ============================================================================
// --- WEB UI API ---
// ============================================================================

/**
 * @brief Returns a direct pointer to the HTML page in flash memory.
 *
 * Does not copy data — returns a pointer directly to the const char[]
 * in flash. Ideal for chunked TCP sending.
 *
 * @param out_len  Output: length of HTML in bytes
 * @return         Pointer to HTML string (null-terminated, in flash)
 */
const char* web_ui_get_html_ptr(int* out_len);

#endif // WEB_UI_H
