/**
 * @file ntp_client.h
 * @brief NTP client for internet time synchronization.
 *
 * Implements a simple SNTP (Simple Network Time Protocol) client,
 * which periodically synchronizes time from a configurable NTP server.
 *
 * ## Principle of operation
 *
 * 1. Sends UDP packet to NTP server (port 123)
 * 2. Server replies with precise time (Unix epoch)
 * 3. Client saves epoch time and receive time (local timer)
 * 4. Current time = epoch + (now - receive_time)
 *
 * ## Synchronization
 *
 * - On startup: immediately after WiFi connection
 * - Periodically: every 30 minutes (configurable)
 * - On failure: retry after 60 seconds
 *
 * @note SNTP does not have sub-second precision, but for split-flap
 *       display a precision of ±1 second is completely sufficient.
 */

#ifndef NTP_CLIENT_H
#define NTP_CLIENT_H

#include <cstdint>

// ============================================================================
// --- NTP CLIENT API ---
// ============================================================================

/** Default NTP server */
#define NTP_DEFAULT_SERVER "pool.ntp.org"

/** Default synchronization interval [ms] — 30 minutes */
#define NTP_SYNC_INTERVAL_MS (30 * 60 * 1000)

/** Retry interval on failure [ms] — 60 seconds */
#define NTP_RETRY_INTERVAL_MS (60 * 1000)

/**
 * @brief Initializes NTP client.
 *
 * Starts DNS resolve of NTP server and first synchronization.
 */
void ntp_client_init();

/**
 * @brief Periodic update of NTP client.
 *
 * Checks if it's time to synchronize, and if so,
 * starts NTP request. Should be called in main loop.
 */
void ntp_client_update();

/**
 * @brief Returns current Unix epoch time.
 *
 * @return Seconds since Jan 1, 1970 00:00:00 UTC, or 0 if time wasn't synchronized
 */
uint32_t ntp_get_epoch();

/**
 * @brief Checks if time was successfully synchronized.
 *
 * @return true if time was synchronized at least once
 */
bool ntp_is_synced();

#endif // NTP_CLIENT_H
