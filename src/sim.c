#include "bank.h"
#include <stdio.h>

#define SIM_CLOCK_BUFFER 16

/* Return 1 while any request is still SCHEDULED, WAITING or SERVING. */
static int sim_requests_unfinished(void)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_SCHEDULED ||
            requests[i].state == REQ_STATE_WAITING ||
            requests[i].state == REQ_STATE_SERVING) {
            return 1;
        }
    }
    return 0;
}

/* Return 1 while any guidance task is WAITING or RUNNING. */
static int sim_guides_unfinished(void)
{
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_WAITING ||
            guideTasks[i].state == GUIDE_TASK_RUNNING) {
            return 1;
        }
    }
    return 0;
}

/* Run the fixed tick order for a whole number of minutes.
 * The caller owns the command-level snapshot save; this function only
 * logs events. Iteration is stopped immediately at the closing tick. */
int sim_advance_minutes(int minutes)
{
    int minute;
    int step;
    int advanced;

    if (minutes <= 0 || dayClosed) {
        return 0;
    }
    if (nowTick % TICKS_PER_MINUTE != 0) {
        return 0;
    }

    advanced = 0;
    for (minute = 0; minute < minutes && !dayClosed; ++minute) {
        for (step = 0; step < TICKS_PER_MINUTE; ++step) {
            /* 0. Account the 5 seconds that just passed.             */
            window_account_tick();
            nowTick++;
            /* 1. Release scheduled requests due at the new time.    */
            req_release_due();
            /* 2. Finish services whose finishTick == nowTick.       */
            window_complete_services();
            /* 3. Time out WAITING requests at 360 ticks.            */
            req_timeout_waiting();
            /* 4. Assign windows and start service where possible.   */
            schedule_dispatch();
            /* 5. Advance the elevator by at most one floor.         */
            elevator_tick();
            advanced++;

            /* 6. Close the day only at a tick boundary when both
             *    kinds of work are empty and it is 18:00 or later.  */
            if (nowTick >= ENTRY_CLOSE_TICK &&
                !sim_requests_unfinished() &&
                !sim_guides_unfinished()) {
                dayClosed = 1;
                log_event("DAY_CLOSED nowTick=%d", nowTick);
                break;
            }
        }
    }

    if (advanced > 0) {
        log_event("TIME_ADVANCE ticks=%d nowTick=%d dayClosed=%d",
                  advanced, nowTick, dayClosed);
    }
    return advanced;
}

/* Time-advance submenu. Only whole minutes may be entered; simulation
 * stops early if the center closes during the advance. The snapshot is
 * written once after the command (or interrupted command) finishes. */
void sim_menu(void)
{
    int minutes;
    int actual;
    char clockText[SIM_CLOCK_BUFFER];

    printf("\n--- Time advancement ---\n");
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("Current time: %s (%d ticks)%s\n", clockText, nowTick,
           dayClosed ? " [CLOSED]" : "");
    if (dayClosed) {
        printf("The center is closed. Time cannot advance.\n");
        return;
    }
    if (nowTick % TICKS_PER_MINUTE != 0) {
        printf("Internal state is not on a whole-minute boundary; cannot advance.\n");
        return;
    }

    for (;;) {
        if (!ui_input_int("Minutes to advance (0 to cancel): ", &minutes)) {
            if (feof(stdin)) {
                return;
            }
            continue;
        }
        if (minutes == 0) {
            return;
        }
        if (minutes < 0) {
            printf("Minutes must be positive.\n");
            continue;
        }
        break;
    }

    actual = sim_advance_minutes(minutes);
    printf("Advanced %d tick(s).\n", actual);
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("Current time: %s. %s\n", clockText,
           dayClosed ? "The center is now closed." : "");
    if (actual > 0) {
        if (storage_save() != 0) {
            printf("Warning: snapshot could not be saved; state remains in memory.\n");
        }
    }
}
