#include "bank.h"
#include <string.h>

/* Shared state: each variable is defined exactly once, in this file.    */
int nowTick;
int dayClosed;
int nextRequestId;
int nextGuideTaskId;
int requestCount;
Request requests[MAX_REQUESTS];
ServiceWindow windows[WINDOW_COUNT];
Elevator elevator;
int guideTaskCount;
GuideTask guideTasks[MAX_GUIDE_TASKS];

/* Reset all shared state to the defaults of a new business day.
 * The run log is owned by storage.c and is intentionally not touched. */
void state_reset(void)
{
    int i;

    nowTick = OPEN_TIME_TICK;
    dayClosed = 0;
    nextRequestId = 1;
    nextGuideTaskId = 1;

    requestCount = 0;
    memset(requests, 0, sizeof(requests));

    for (i = 0; i < WINDOW_COUNT; ++i) {
        windows[i].status = WINDOW_IDLE;
        windows[i].pausePending = 0;
        windows[i].currentRequestId = -1;
        windows[i].completedCount = 0;
        windows[i].busyTicks = 0;
        windows[i].pausedTicks = 0;
        windows[i].maintTicks = 0;
    }

    guideTaskCount = 0;
    memset(guideTasks, 0, sizeof(guideTasks));

    elevator.floor = 1;
    elevator.targetFloor = 1;
    elevator.direction = ELEVATOR_DIR_IDLE;
    elevator.occupancy = 0;
    elevator.status = ELEVATOR_IDLE;
    elevator.capacity = ELEVATOR_CAPACITY;
    elevator.emptyRunCount = 0;
    elevator.overloadCount = 0;
}
