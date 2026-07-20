/**
 * @file version.h
 * @brief Firmware version identification.
 *
 * FW_VERSION is shown in the Web UI (System tab) and /api/status so the
 * user can always tell which build is running — important now that the
 * firmware can be updated from the UI (reboot-to-BOOTSEL flow).
 *
 * Bump the version when releasing a build worth distinguishing.
 */

#ifndef VERSION_H
#define VERSION_H

/** Human-readable firmware version */
#define FW_VERSION "1.0.0"

/** Build timestamp, filled by the compiler */
#define FW_BUILD_DATE __DATE__ " " __TIME__

/**
 * Reset reason of the current boot ("power-on", "watchdog", "software"),
 * captured once in main() before the watchdog is enabled.
 */
extern const char* g_reset_reason;

#endif // VERSION_H
