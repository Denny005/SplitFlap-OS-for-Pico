/**
 * @file serial_console.h
 * @brief USB-serial command console.
 *
 * A zero-network setup and debug channel over the same USB cable that
 * carries the log output. Accepts one command per line:
 *
 * - `{...}`      — any JSON command from the shared show grammar
 *                  (show_request.h): push shows, text, score, clear, ...
 * - `cfg {...}`  — apply + persist a config JSON fragment (same keys as
 *                  POST /api/config), e.g.
 *                  `cfg {"wifi_ssid":"MyWiFi","wifi_password":"secret","wifi_ap_mode":false}`
 * - `status`     — print the compact status JSON
 * - `calibrate`  — recalibrate all digits
 * - `reboot`     — restart the firmware
 * - `bootsel`    — reboot into the UF2 bootloader (firmware update)
 * - `help`       — list commands
 *
 * Runs entirely in the main loop (non-blocking reads), so unlike the
 * network paths it may call config/show APIs directly.
 */

#ifndef SERIAL_CONSOLE_H
#define SERIAL_CONSOLE_H

/**
 * @brief Initializes the console (prints a hint line).
 */
void serial_console_init();

/**
 * @brief Polls stdin for input; call from the main loop.
 */
void serial_console_update();

#endif // SERIAL_CONSOLE_H
