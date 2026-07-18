/**
 * @file scheduler.h
 * @brief Cron-style scheduler — runs stored JSON commands at set times.
 *
 * Each SchedEntry (see SchedulerConfig in config_manager.h) holds a
 * weekday mask, a local time (hh:mm) and a JSON command from the shared
 * show grammar (show_request.h). When the NTP-synchronized local time
 * matches an enabled entry, its command is executed exactly once for
 * that minute — e.g. push a "GOOD MORNING" text at 07:00 on weekdays
 * and clear it again at 09:00.
 *
 * Without NTP sync the scheduler idles (no valid wall-clock time).
 */

#ifndef SCHEDULER_H
#define SCHEDULER_H

/**
 * @brief Initializes the scheduler (resets the fired-minute latches).
 */
void scheduler_init();

/**
 * @brief Checks the schedule table; call from the main loop.
 *
 * Cheap: does real work at most every few seconds.
 */
void scheduler_update();

#endif // SCHEDULER_H
