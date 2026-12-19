#include "bank.h"
#include <stdio.h>
#include <string.h>

/* Member B: read-only audit statistics (rule v1.1 section 6).
 *
 * Average and longest waiting times use DONE requests only.
 * Waiting minutes are (serviceStartTick - arrivalTick) / 12.0.
 * Window utilization is busyTicks / (nowTick - pausedTicks - maintTicks).
 * A negative double in AuditSummary means no sample or zero denominator;
 * the report prints it as N/A. Nothing here changes state or saves data.
 */

#define AUDIT_CLOCK_BUFFER 16

void audit_build_summary(AuditSummary *out)
{
    int i;
    int doneWaitSamples = 0;
    long long doneWaitTicks = 0;
    int longestWaitTicks = 0;
    long long typeWaitTicks[REQ_TYPE_COUNT];
    int typeWaitSamples[REQ_TYPE_COUNT];
    long long totalBusy = 0;
    long long totalAvailable = 0;

    if (out == 0) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->averageWaitMinutes = -1.0;
    out->longestWaitMinutes = -1.0;
    out->totalUtilization = -1.0;
    for (i = 0; i < WINDOW_COUNT; ++i) {
        out->windowUtilization[i] = -1.0;
    }
    for (i = 0; i < REQ_TYPE_COUNT; ++i) {
        out->typeAverageWaitMinutes[i] = -1.0;
        typeWaitTicks[i] = 0;
        typeWaitSamples[i] = 0;
    }

    /* Requests: counts, waiting-time samples and per-type statistics. */
    for (i = 0; i < requestCount; ++i) {
        const Request *request = &requests[i];

        if (request->state == REQ_STATE_DONE) {
            out->requestDoneCount++;
            if (request->type >= 0 && request->type < REQ_TYPE_COUNT) {
                out->typeDoneCount[request->type]++;
            }
            if (request->serviceStartTick >= request->arrivalTick) {
                int waitTicks = request->serviceStartTick - request->arrivalTick;

                doneWaitTicks += (long long)waitTicks;
                doneWaitSamples++;
                if (waitTicks > longestWaitTicks) {
                    longestWaitTicks = waitTicks;
                }
                if (request->type >= 0 && request->type < REQ_TYPE_COUNT) {
                    typeWaitTicks[request->type] += (long long)waitTicks;
                    typeWaitSamples[request->type]++;
                }
            }
        } else if (request->state == REQ_STATE_TIMEOUT) {
            out->requestTimeoutCount++;
            if (request->type >= 0 && request->type < REQ_TYPE_COUNT) {
                out->typeTimeoutCount[request->type]++;
            }
        } else if (request->state == REQ_STATE_WAITING) {
            out->requestUnfinishedCount++;
            out->requestWaitingCount++;
        } else if (request->state == REQ_STATE_SCHEDULED ||
                   request->state == REQ_STATE_SERVING) {
            out->requestUnfinishedCount++;
        }
    }
    if (doneWaitSamples > 0) {
        out->averageWaitMinutes =
            (double)doneWaitTicks / (double)doneWaitSamples / (double)TICKS_PER_MINUTE;
        out->longestWaitMinutes =
            (double)longestWaitTicks / (double)TICKS_PER_MINUTE;
    }
    for (i = 0; i < REQ_TYPE_COUNT; ++i) {
        if (typeWaitSamples[i] > 0) {
            out->typeAverageWaitMinutes[i] =
                (double)typeWaitTicks[i] / (double)typeWaitSamples[i] /
                (double)TICKS_PER_MINUTE;
        }
    }

    /* Windows and the overall utilization. */
    for (i = 0; i < WINDOW_COUNT; ++i) {
        const ServiceWindow *win = &windows[i];
        int available = nowTick - win->pausedTicks - win->maintTicks;

        out->windowBusyTicks[i] = win->busyTicks;
        out->windowPausedTicks[i] = win->pausedTicks;
        out->windowMaintTicks[i] = win->maintTicks;
        out->windowAvailableTicks[i] = available;
        if (available > 0) {
            out->windowUtilization[i] =
                (double)win->busyTicks * 100.0 / (double)available;
        }
        totalBusy += (long long)win->busyTicks;
        totalAvailable += (long long)available;
    }
    if (totalAvailable > 0) {
        out->totalUtilization =
            (double)totalBusy * 100.0 / (double)totalAvailable;
    }

    /* Guide tasks and elevator counters. */
    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_WAITING) {
            out->guideWaitingCount++;
        } else if (guideTasks[i].state == GUIDE_TASK_RUNNING) {
            out->guideRunningCount++;
        } else if (guideTasks[i].state == GUIDE_TASK_DONE) {
            out->guideDoneCount++;
        }
    }
    out->elevatorEmptyRunCount = elevator.emptyRunCount;
    out->elevatorOverloadCount = elevator.overloadCount;
}

static void audit_print_double(double value, int width, int decimals, const char *suffix)
{
    char number[32];

    if (value < 0.0) {
        printf("%*s%s", width, "N/A", suffix);
        return;
    }
    if (decimals == 0) {
        snprintf(number, sizeof(number), "%.0f", value);
    } else {
        snprintf(number, sizeof(number), "%.2f", value);
    }
    printf("%*s%s", width, number, suffix);
}

void audit_menu(void)
{
    AuditSummary summary;
    char clockText[AUDIT_CLOCK_BUFFER];
    int i;

    audit_build_summary(&summary);
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));

    printf("\n=== Audit statistics ===\n");
    printf("Current time: %s (ticks %d, %s)\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("Requests: DONE=%d  TIMEOUT=%d  unfinished=%d  waiting=%d\n",
           summary.requestDoneCount, summary.requestTimeoutCount,
           summary.requestUnfinishedCount, summary.requestWaitingCount);
    printf("Average waiting time (DONE only): ");
    audit_print_double(summary.averageWaitMinutes, 0, 2, " min\n");
    printf("Longest waiting time (DONE only): ");
    audit_print_double(summary.longestWaitMinutes, 0, 2, " min\n");

    printf("\nWindow utilization (ticks / available ticks):\n");
    printf("%-4s %-7s %-8s %-8s %-9s %-9s %-8s\n",
           "Win", "Busy", "Paused", "Maint", "Available", "Busy%", "");
    for (i = 0; i < WINDOW_COUNT; ++i) {
        printf("W%-3d %-7d %-8d %-8d %-9d ",
               i + 1, summary.windowBusyTicks[i],
               summary.windowPausedTicks[i], summary.windowMaintTicks[i],
               summary.windowAvailableTicks[i]);
        audit_print_double(summary.windowUtilization[i], 7, 2, "%\n");
    }
    printf("Total utilization: ");
    audit_print_double(summary.totalUtilization, 0, 2, "%\n");

    printf("\nGuide tasks: WAITING=%d  RUNNING=%d  DONE=%d\n",
           summary.guideWaitingCount, summary.guideRunningCount,
           summary.guideDoneCount);
    printf("Elevator: empty runs=%d  overload rejections=%d\n",
           summary.elevatorEmptyRunCount, summary.elevatorOverloadCount);

    printf("\nBy business type (waiting averages use DONE samples only):\n");
    printf("%-14s %-6s %-8s %-10s\n", "Type", "DONE", "TIMEOUT", "AvgWait");
    for (i = 0; i < REQ_TYPE_COUNT; ++i) {
        printf("%-14s %-6d %-8d ",
               req_type_name(i), summary.typeDoneCount[i],
               summary.typeTimeoutCount[i]);
        audit_print_double(summary.typeAverageWaitMinutes[i], 0, 2, " min\n");
    }
}
