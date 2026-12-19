#include "bank.h"
#include <stdio.h>

/* Member B: window state machine and window menu (rule v1.1 section 3.3).
 * All legal transitions follow the frozen table. A successful command
 * changes state, logs, releases/keeps waiting assignments as required,
 * and calls schedule_dispatch(). Snapshot saving is done by window_menu
 * once per successful command (never inside the tick-step functions). */

#define WINDOW_CLOCK_BUFFER 16

static const char *window_status_name(int status)
{
    switch (status) {
    case WINDOW_IDLE: return "IDLE";
    case WINDOW_SERVING: return "SERVING";
    case WINDOW_PAUSED: return "PAUSED";
    case WINDOW_MAINTENANCE: return "MAINTENANCE";
    default: return "UNKNOWN";
    }
}

/* Log a rejected window command and print a short reason. Rejections
 * never change state, never dispatch and never save a snapshot. */
static int window_reject(int windowId, const char *action,
                         const char *reason, const char *message)
{
    printf("Window W%d %s rejected: %s.\n", windowId + 1, action, message);
    log_event("WINDOW_REJECT window=W%d action=%s reason=%s",
              windowId + 1, action, reason);
    return 0;
}

/* A window that becomes unavailable releases every WAITING request
 * currently assigned to it. The request goes back to the unassigned
 * pool and may be assigned to another eligible window by the next
 * schedule_dispatch() call. SERVING requests are never released. */
static void window_release_waiting(int windowId, const char *reason)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];

        if (request->state == REQ_STATE_WAITING &&
            request->windowId == windowId) {
            request->windowId = -1;
            log_event("REQ_REASSIGN id=%d from=W%d reason=%s",
                      request->id, windowId + 1, reason);
        }
    }
}

/* Tick step 0: account the 5 seconds that just passed using each
 * window's status before nowTick is incremented. */
void window_account_tick(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < WINDOW_COUNT; ++i) {
        ServiceWindow *win = &windows[i];

        if (win->status == WINDOW_SERVING) {
            win->busyTicks++;
        } else if (win->status == WINDOW_PAUSED) {
            win->pausedTicks++;
        } else if (win->status == WINDOW_MAINTENANCE) {
            win->maintTicks++;
        }
    }
}

/* Tick step 2: finish every SERVING request whose finishTick equals
 * nowTick. A pending pause takes effect when the current job ends;
 * otherwise the window becomes IDLE. No dispatch and no save here. */
void window_complete_services(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];
        int windowId;

        if (request->state != REQ_STATE_SERVING ||
            request->finishTick != nowTick) {
            continue;
        }

        request->state = REQ_STATE_DONE;
        windowId = request->windowId;
        if (windowId < 0 || windowId >= WINDOW_COUNT) {
            log_event("REQ_DONE id=%d window=NONE finishTick=%d",
                      request->id, request->finishTick);
            continue;
        }

        {
            ServiceWindow *win = &windows[windowId];

            if (win->currentRequestId == request->id) {
                win->currentRequestId = -1;
                win->completedCount++;
                if (win->pausePending) {
                    win->status = WINDOW_PAUSED;
                    win->pausePending = 0;
                    log_event("WINDOW_PAUSE_EFFECTIVE window=W%d state=PAUSED",
                              windowId + 1);
                } else if (win->status == WINDOW_SERVING) {
                    win->status = WINDOW_IDLE;
                }
            }
        }
        log_event("REQ_DONE id=%d window=W%d finishTick=%d",
                  request->id, windowId + 1, request->finishTick);
    }
}

/* IDLE -> PAUSED; SERVING -> SERVING with pausePending = 1.
 * Both legal branches release waiting assignments and dispatch. */
int window_pause(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "PAUSE", "CLOSED",
                             "the center is closed");
    }

    if (win->status == WINDOW_IDLE) {
        win->status = WINDOW_PAUSED;
        win->pausePending = 0;
        log_event("WINDOW_PAUSE window=W%d state=PAUSED", windowId + 1);
        window_release_waiting(windowId, "PAUSE");
        schedule_dispatch();
        printf("Window W%d paused.\n", windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_SERVING) {
        if (win->pausePending) {
            return window_reject(windowId, "PAUSE", "ALREADY_PENDING",
                                 "a pause is already pending");
        }
        win->pausePending = 1;
        log_event("WINDOW_PAUSE_PENDING window=W%d state=SERVING pausePending=1",
                  windowId + 1);
        window_release_waiting(windowId, "PAUSE_PENDING");
        schedule_dispatch();
        printf("Window W%d pause is pending; current service continues.\n",
               windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_PAUSED) {
        return window_reject(windowId, "PAUSE", "ALREADY_PAUSED",
                             "the window is already paused");
    }
    if (win->status == WINDOW_MAINTENANCE) {
        return window_reject(windowId, "PAUSE", "MAINTENANCE",
                             "the window is under maintenance");
    }
    return window_reject(windowId, "PAUSE", "BAD_STATE", "invalid window state");
}

/* PAUSED -> IDLE; SERVING with pausePending = 1 -> cancel the pending
 * pause and remain SERVING. IDLE, plain SERVING and MAINTENANCE reject. */
int window_resume(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "RESUME", "CLOSED",
                             "the center is closed");
    }

    if (win->status == WINDOW_PAUSED) {
        win->status = WINDOW_IDLE;
        win->pausePending = 0;
        log_event("WINDOW_RESUME window=W%d state=IDLE", windowId + 1);
        schedule_dispatch();
        printf("Window W%d resumed.\n", windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_SERVING) {
        if (!win->pausePending) {
            return window_reject(windowId, "RESUME", "NOT_PENDING",
                                 "the window is serving without a pending pause");
        }
        win->pausePending = 0;
        log_event("WINDOW_PENDING_CANCEL window=W%d state=SERVING pausePending=0",
                  windowId + 1);
        schedule_dispatch();
        printf("Pending pause for W%d cancelled; the window accepts waiting work again.\n",
               windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_IDLE) {
        return window_reject(windowId, "RESUME", "ALREADY_IDLE",
                             "the window is already idle");
    }
    if (win->status == WINDOW_MAINTENANCE) {
        return window_reject(windowId, "RESUME", "MAINTENANCE",
                             "the window is under maintenance");
    }
    return window_reject(windowId, "RESUME", "BAD_STATE", "invalid window state");
}

/* IDLE or PAUSED -> MAINTENANCE. SERVING and MAINTENANCE reject. */
int window_start_maintenance(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "MAINT_START", "CLOSED",
                             "the center is closed");
    }
    if (win->status != WINDOW_IDLE && win->status != WINDOW_PAUSED) {
        if (win->status == WINDOW_SERVING) {
            return window_reject(windowId, "MAINT_START", "SERVING",
                                 "a serving window cannot enter maintenance");
        }
        if (win->status == WINDOW_MAINTENANCE) {
            return window_reject(windowId, "MAINT_START", "ALREADY_MAINTENANCE",
                                 "the window is already under maintenance");
        }
        return window_reject(windowId, "MAINT_START", "BAD_STATE",
                             "invalid window state");
    }

    win->status = WINDOW_MAINTENANCE;
    win->pausePending = 0;
    log_event("WINDOW_MAINT_START window=W%d state=MAINTENANCE", windowId + 1);
    window_release_waiting(windowId, "MAINTENANCE");
    schedule_dispatch();
    printf("Window W%d maintenance started.\n", windowId + 1);
    return 1;
}

/* MAINTENANCE -> IDLE. Anything else rejects. */
int window_end_maintenance(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "MAINT_END", "CLOSED",
                             "the center is closed");
    }
    if (win->status != WINDOW_MAINTENANCE) {
        return window_reject(windowId, "MAINT_END", "NOT_MAINTENANCE",
                             "the window is not under maintenance");
    }

    win->status = WINDOW_IDLE;
    win->pausePending = 0;
    log_event("WINDOW_MAINT_END window=W%d state=IDLE", windowId + 1);
    schedule_dispatch();
    printf("Window W%d maintenance ended.\n", windowId + 1);
    return 1;
}

static void window_show(void)
{
    char clockText[WINDOW_CLOCK_BUFFER];
    int i;

    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("\n--- Window status at %s (ticks %d, %s) ---\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("%-4s %-12s %-8s %-8s %-9s %-6s %-7s %-7s\n",
           "Win", "Status", "Paused?", "Current", "Completed", "Busy", "Paused", "Maint");
    for (i = 0; i < WINDOW_COUNT; ++i) {
        const ServiceWindow *win = &windows[i];
        char current[16];

        if (win->currentRequestId >= 0) {
            snprintf(current, sizeof(current), "#%d", win->currentRequestId);
        } else {
            snprintf(current, sizeof(current), "-");
        }
        printf("W%-3d %-12s %-8s %-8s %-9d %-6d %-7d %-7d\n",
               i + 1, window_status_name(win->status),
               win->pausePending ? "pending" : "no", current,
               win->completedCount, win->busyTicks, win->pausedTicks,
               win->maintTicks);
    }
}

void window_menu(void)
{
    int choice;

    for (;;) {
        int actionOk=0;
        int windowNumber;

        printf("\n--- Window management ---\n");
        printf("1. View window status\n");
        printf("2. Pause a window\n");
        printf("3. Resume a window / cancel pending pause\n");
        printf("4. Start maintenance\n");
        printf("5. End maintenance\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 5, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 1) {
            window_show();
            continue;
        }
        if (!ui_input_range("Window (1-4): ", 1, WINDOW_COUNT, &windowNumber)) {
            return;
        }
        switch (choice) {
        case 2:
            actionOk = window_pause(windowNumber - 1);
            break;
        case 3:
            actionOk = window_resume(windowNumber - 1);
            break;
        case 4:
            actionOk = window_start_maintenance(windowNumber - 1);
            break;
        case 5:
            actionOk = window_end_maintenance(windowNumber - 1);
            break;
        default:
            actionOk = 0;
            break;
        }
        if (actionOk) {
            if (storage_save() != 0) {
                printf("Warning: snapshot could not be saved; state remains in memory.\n");
            }
        }
    }
}
