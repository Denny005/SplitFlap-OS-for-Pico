/**
 * @file web_ui.h
 * @brief HTML/CSS/JS generator for web interface.
 *
 * This module generates the complete web interface for configuration
 * and control of the split-flap display. HTML, CSS, and JavaScript are
 * embedded directly in the code as constant strings.
 *
 * ## Web UI Features
 *
 * - Dashboard: live preview of digit state, quick controls
 * - Display: display mode setting, static text
 * - Motion: configuration of speed, acceleration, deceleration (sliders)
 * - Animation: selection of animation mode and parameters
 * - Digits: digit management (add/remove, per-digit settings)
 * - Hardware: configuration of shift registers, hall sensors
 * - Network: WiFi configuration (SSID, password, AP mode)
 * - Protocols: enable/disable HTTP, UDP, MQTT + parameters
 * - System: factory reset, reboot, firmware info
 *
 * ## Architecture
 *
 * Web UI is a Single Page Application (SPA) implemented
 * purely in vanilla HTML/CSS/JS (no frameworks — memory saving).
 * Communication with REST API via fetch().
 *
 * ## Memory Optimization
 *
 * HTML is generated in a sober style — no unnecessary
 * whitespace, compact CSS. Total size < 6 KB.
 *
 * @note HTML is stored in flash (const char[]) — does not consume RAM.
 */

#ifndef WEB_UI_H
#define WEB_UI_H

// ============================================================================
// --- WEB UI API ---
// ============================================================================

/**
 * @brief Generates complete HTML page of Web UI.
 *
 * @param buffer   Output buffer for HTML
 * @param buf_len  Buffer size
 * @return         Number of written characters
 */
int web_ui_generate(char* buffer, int buf_len);

/**
 * @brief Returns direct pointer to HTML page in flash memory.
 *
 * Unlike web_ui_generate(), this does not copy data — returns pointer
 * directly to const char[] in flash. Ideal for chunked TCP sending.
 *
 * @param out_len  Output: length of HTML in bytes
 * @return         Pointer to HTML string (null-terminated, in flash)
 */
const char* web_ui_get_html_ptr(int* out_len);

#endif // WEB_UI_H
