#include "bank.h"

/* Member B: scheduling and service start (rule v1.1 sections 3.4-3.5).
 *
 * 1. Unassigned WAITING requests are assigned in ascending id order.
 * 2. Each request is assigned to the eligible window with the smallest
 *    (workload, waiting queue length, window number). Workload is the
 *    remaining service ticks of the current job plus the durations of
 *    WAITING requests already assigned to that window.
 * 3. Each IDLE window then starts one of its WAITING requests, chosen
 *    by req_precedes() (effective urgency desc, arrival asc, id asc).
 *
 * This function never saves snapshots. It is a tick step called by
 * sim.c after the timeout check and by request/window commands.
 */

/* Remaining ticks of the job currently being served by a window. */
static int window_remaining_service(int windowId)
{
    const ServiceWindow *win = &windows[windowId];
    const Request *request;
    int remaining;

    if (win->status != WINDOW_SERVING || win->currentRequestId < 0) {
        return 0;
    }
    request = 0;
    {
        int i;
        for (i = 0; i < requestCount; ++i) {
            if (requests[i].id == win->currentRequestId) {
                request = &requests[i];
                break;
            }
        }
    }
    if (request == 0) {
        return 0;
    }
    remaining = request->finishTick - nowTick;
    return remaining > 0 ? remaining : 0;
}

static int window_waiting_count(int windowId)
{
    int i;
    int count = 0;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            requests[i].windowId == windowId) {
            count++;
        }
    }
    return count;
}

static int window_workload(int windowId)
{
    int i;
    int load = window_remaining_service(windowId);

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            requests[i].windowId == windowId) {
            load += requests[i].durationTick;
        }
    }
    return load;
}

static int window_eligible(int windowId, int type)
{
    const ServiceWindow *win = &windows[windowId];

    if (win->status != WINDOW_IDLE && win->status != WINDOW_SERVING) {
        return 0;
    }
    if (win->pausePending) {
        return 0;
    }
    return req_window_can_serve(type, windowId);
}

static int find_best_window(int type)
{
    int best = -1;
    int bestLoad = 0;
    int bestQueue = 0;
    int w;

    for (w = 0; w < WINDOW_COUNT; ++w) {
        int load;
        int queue;

        if (!window_eligible(w, type)) {
            continue;
        }
        load = window_workload(w);
        queue = window_waiting_count(w);
        if (best < 0 || load < bestLoad ||
            (load == bestLoad && queue < bestQueue)) {
            best = w;
            bestLoad = load;
            bestQueue = queue;
        }
        /* Equal load and queue: the smaller window number wins because
         * windows are scanned in ascending order. */
    }
    return best;
}

/* Choose the first WAITING request of one window by req_precedes(). */
static int choose_next_for_window(int windowId)
{
    int bestId = -1;
    int i;

    for (i = 0; i < requestCount; ++i) {
        const Request *request = &requests[i];

        if (request->state != REQ_STATE_WAITING ||
            request->windowId != windowId) {
            continue;
        }
        if (bestId < 0 || req_precedes(request->id, bestId)) {
            bestId = request->id;
        }
    }
    return bestId;
}

static Request *find_request(int id)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return 0;
}

void schedule_dispatch(void)
{
    int i;
    int w;

    if (dayClosed) {
        return;
    }

    /* Assign every unassigned WAITING request, smallest id first. */
    for (i = 1; i < nextRequestId; ++i) {
        Request *request = find_request(i);
        int windowId;

        if (request == 0 || request->state != REQ_STATE_WAITING ||
            request->windowId != -1) {
            continue;
        }
        windowId = find_best_window(request->type);
        if (windowId < 0) {
            continue;
        }
        request->windowId = windowId;
        log_event("REQ_ASSIGN id=%d window=W%d workload=%d queue=%d",
                  request->id, windowId + 1,
                  window_workload(windowId), window_waiting_count(windowId));
    }

    /* Start one service on each IDLE window that has waiting work. */
    for (w = 0; w < WINDOW_COUNT; ++w) {
        ServiceWindow *win = &windows[w];
        int requestId;
        Request *request;

        if (win->status != WINDOW_IDLE || win->pausePending) {
            continue;
        }
        requestId = choose_next_for_window(w);
        if (requestId < 0) {
            continue;
        }
        request = find_request(requestId);
        if (request == 0) {
            continue;
        }
        request->state = REQ_STATE_SERVING;
        request->serviceStartTick = nowTick;
        request->finishTick = nowTick + request->durationTick;
        win->status = WINDOW_SERVING;
        win->pausePending = 0;
        win->currentRequestId = request->id;
        log_event("REQ_START id=%d window=W%d serviceStartTick=%d finishTick=%d",
                  request->id, w + 1, request->serviceStartTick, request->finishTick);
    }
}
