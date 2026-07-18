/**
 * @file scheduler.cpp
 * @brief Implementation of the cron-style command scheduler.
 *
 * Time base: NTP epoch + configured timezone offset (same as the clock
 * screens). Every entry remembers the last minute-of-epoch it fired in,
 * so a match executes exactly once even though the check runs often.
 */

#include "scheduler.h"
#include "../config/config_manager.h"
#include "../network/ntp_client.h"
#include "../network/show_request.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <ctime>

/** How often the schedule table is evaluated [ms] */
#define SCHED_CHECK_INTERVAL_MS 2000

/** Last epoch-minute each entry fired in (0 = never) */
static uint32_t g_last_fired_min[MAX_SCHED_ENTRIES];

static uint32_t g_last_check_ms = 0;

void scheduler_init() {
    for (int i = 0; i < MAX_SCHED_ENTRIES; i++) g_last_fired_min[i] = 0;
    printf("[SCHED] Scheduler initialized (%d slots)\n", MAX_SCHED_ENTRIES);
}

void scheduler_update() {
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    if ((now_ms - g_last_check_ms) < SCHED_CHECK_INTERVAL_MS) return;
    g_last_check_ms = now_ms;

    if (!ntp_is_synced()) return; // no wall-clock time — nothing to match

    const SystemConfig* cfg = config_manager_get();

    // Local time of the display (same offset the clock screens use)
    uint32_t epoch = ntp_get_epoch() + (int32_t)cfg->display.timezone_offset * 3600;
    uint32_t epoch_min = epoch / 60;

    time_t t = (time_t)epoch;
    struct tm* tm_info = gmtime(&t);
    if (!tm_info) return;

    // days_mask: bit0 = Monday ... bit6 = Sunday; tm_wday: 0 = Sunday
    uint8_t today_bit = (uint8_t)(1u << ((tm_info->tm_wday + 6) % 7));

    for (int i = 0; i < MAX_SCHED_ENTRIES; i++) {
        const SchedEntry* e = &cfg->scheduler.entries[i];
        if (!e->enabled || e->cmd[0] == '\0') continue;
        if (!(e->days_mask & today_bit)) continue;
        if (e->hour != tm_info->tm_hour || e->minute != tm_info->tm_min) continue;
        if (g_last_fired_min[i] == epoch_min) continue; // already ran this minute

        g_last_fired_min[i] = epoch_min;
        printf("[SCHED] Entry %d fired: %s\n", i, e->cmd);

        char resp[128];
        show_request_handle_json(e->cmd, (int)strlen(e->cmd), resp, sizeof(resp));
        printf("[SCHED] -> %s\n", resp);
    }
}
