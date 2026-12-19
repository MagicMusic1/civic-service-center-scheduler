#include "bank.h"
#include <stdio.h>

#define REQ_SHORT_BUFFER 16
#define REQ_WINDOW_BUFFER 16

static Request *req_find(int id)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return NULL;
}

static void req_log_reject(const char *reason, int type, int arrivalTick, int urgency)
{
    log_event("REQ_REJECT reason=%s type=%d arrivalTick=%d urgency=%d",
              reason, type, arrivalTick, urgency);
}

static void req_format_hm(int tick, char *buffer, int size)
{
    int totalSeconds;
    int hour;
    int minute;

    if (tick < 0) {
        snprintf(buffer, (size_t)size, "--:--");
        return;
    }
    totalSeconds = OPEN_TIME_SECONDS + tick * SECONDS_PER_TICK;
    hour = totalSeconds / 3600;
    minute = (totalSeconds % 3600) / 60;
    snprintf(buffer, (size_t)size, "%02d:%02d", hour, minute);
}

static const char *req_error_text(int code)
{
    switch (code) {
    case REQ_ERR_INPUT:
        return "invalid type, urgency, or arrival time (not a multiple of 12 ticks)";
    case REQ_ERR_CLOSED:
        return "new requests are closed (at/after 18:00 or after closing)";
    case REQ_ERR_TIME:
        return "arrival time must be at or after the current time and not after 18:00";
    case REQ_ERR_FULL:
        return "request table is full (limit 500)";
    default:
        return "unknown error";
    }
}

/* Return 1 if type is one of the four frozen business types. */
int req_type_valid(int type)
{
    return (type >= REQ_TYPE_SOCIAL && type < REQ_TYPE_COUNT) ? 1 : 0;
}

/* Return the service duration in ticks for a business type, or 0. */
int req_service_ticks(int type)
{
    switch (type) {
    case REQ_TYPE_SOCIAL:
        return SERVICE_TICKS_SOCIAL;
    case REQ_TYPE_MEDICAL:
        return SERVICE_TICKS_MEDICAL;
    case REQ_TYPE_HOUSEHOLD:
        return SERVICE_TICKS_HOUSEHOLD;
    case REQ_TYPE_ENTERPRISE:
        return SERVICE_TICKS_ENTERPRISE;
    default:
        return 0;
    }
}

/* Fixed window skills of rule v1.1 section 3.1. The single skill table
 * lives here so window.c and schedule.c never duplicate it. */
int req_window_can_serve(int type, int windowId)
{
    static const int skillMask[WINDOW_COUNT] = {
        (1 << REQ_TYPE_SOCIAL) | (1 << REQ_TYPE_MEDICAL),
        (1 << REQ_TYPE_SOCIAL) | (1 << REQ_TYPE_MEDICAL) | (1 << REQ_TYPE_HOUSEHOLD),
        (1 << REQ_TYPE_MEDICAL) | (1 << REQ_TYPE_HOUSEHOLD),
        (1 << REQ_TYPE_ENTERPRISE)
    };

    if (!req_type_valid(type) || windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    return (skillMask[windowId] & (1 << type)) != 0 ? 1 : 0;
}

/* Return a printable business type name. */
const char *req_type_name(int type)
{
    switch (type) {
    case REQ_TYPE_SOCIAL:
        return "SOCIAL";
    case REQ_TYPE_MEDICAL:
        return "MEDICAL";
    case REQ_TYPE_HOUSEHOLD:
        return "HOUSEHOLD";
    case REQ_TYPE_ENTERPRISE:
        return "ENTERPRISE";
    default:
        return "UNKNOWN";
    }
}

/* Return a printable request state name. */
const char *req_state_name(int state)
{
    switch (state) {
    case REQ_STATE_SCHEDULED:
        return "SCHEDULED";
    case REQ_STATE_WAITING:
        return "WAITING";
    case REQ_STATE_SERVING:
        return "SERVING";
    case REQ_STATE_DONE:
        return "DONE";
    case REQ_STATE_TIMEOUT:
        return "TIMEOUT";
    default:
        return "UNKNOWN";
    }
}

/* Effective urgency for the same-window selection order (S1 aging):
 * min(3, urgency + full 10-minute periods waited). The stored urgency
 * is read-only here. Return -1 when the request id does not exist. */
int req_effective_urgency(int id)
{
    Request *request;
    int waitedTicks;
    int effective;

    request = req_find(id);
    if (request == NULL) {
        return -1;
    }
    waitedTicks = nowTick - request->arrivalTick;
    if (waitedTicks < 0) {
        waitedTicks = 0;
    }
    effective = request->urgency + waitedTicks / AGING_INTERVAL_TICKS;
    if (effective > MAX_URGENCY) {
        effective = MAX_URGENCY;
    }
    return effective;
}

/* Compare two WAITING requests for one window's queue.
 * Order: effective urgency (high first), arrivalTick (early first), id
 * (small first). Return 0 for invalid ids or non-WAITING requests. */
int req_precedes(int aId, int bId)
{
    Request *a;
    Request *b;
    int aEffective;
    int bEffective;

    if (aId == bId) {
        return 0;
    }
    a = req_find(aId);
    b = req_find(bId);
    if (a == NULL || b == NULL ||
        a->state != REQ_STATE_WAITING || b->state != REQ_STATE_WAITING) {
        return 0;
    }

    aEffective = req_effective_urgency(aId);
    bEffective = req_effective_urgency(bId);
    if (aEffective != bEffective) {
        return (aEffective > bEffective) ? 1 : 0;
    }
    if (a->arrivalTick != b->arrivalTick) {
        return (a->arrivalTick < b->arrivalTick) ? 1 : 0;
    }
    return (a->id < b->id) ? 1 : 0;
}

/* Validate and append a new request.
 * Validation order is frozen: closed/18:00, fields, arrival range, then
 * capacity. Failed calls consume no id and change no state. */
int req_add(int type, int arrivalTick, int urgency)
{
    Request *request;
    int id;
    int state;

    if (dayClosed || nowTick >= ENTRY_CLOSE_TICK) {
        req_log_reject("CLOSED", type, arrivalTick, urgency);
        return REQ_ERR_CLOSED;
    }
    if (!req_type_valid(type) || urgency < 1 || urgency > MAX_URGENCY ||
        arrivalTick % TICKS_PER_MINUTE != 0) {
        req_log_reject("INPUT", type, arrivalTick, urgency);
        return REQ_ERR_INPUT;
    }
    if (arrivalTick < nowTick || arrivalTick > ENTRY_CLOSE_TICK) {
        req_log_reject("TIME", type, arrivalTick, urgency);
        return REQ_ERR_TIME;
    }
    if (requestCount >= MAX_REQUESTS) {
        req_log_reject("FULL", type, arrivalTick, urgency);
        return REQ_ERR_FULL;
    }

    id = nextRequestId;
    state = (arrivalTick == nowTick) ? REQ_STATE_WAITING : REQ_STATE_SCHEDULED;
    request = &requests[requestCount];
    request->id = id;
    request->type = type;
    request->arrivalTick = arrivalTick;
    request->urgency = urgency;
    request->durationTick = req_service_ticks(type);
    request->state = state;
    request->windowId = -1;
    request->serviceStartTick = -1;
    request->finishTick = -1;

    requestCount++;
    nextRequestId++;
    log_event("REQ_ACCEPT id=%d type=%s arrivalTick=%d urgency=%d durationTick=%d state=%s",
              id, req_type_name(type), arrivalTick, urgency,
              request->durationTick, req_state_name(state));
    return id;
}

/* Tick step 1: SCHEDULED requests whose arrivalTick == nowTick become
 * WAITING. Called by sim.c after nowTick has advanced. */
void req_release_due(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];

        if (request->state == REQ_STATE_SCHEDULED &&
            request->arrivalTick == nowTick) {
            request->state = REQ_STATE_WAITING;
            request->windowId = -1;
            log_event("REQ_RELEASE id=%d state=WAITING", request->id);
        }
    }
}

/* Tick step 3: a WAITING request whose wait reaches 30 minutes times
 * out. This runs before schedule_dispatch, so a request reaching 360
 * ticks can never be taken for service in the same tick. */
void req_timeout_waiting(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];

        if (request->state == REQ_STATE_WAITING &&
            nowTick - request->arrivalTick >= WAIT_TIMEOUT_TICKS) {
            request->state = REQ_STATE_TIMEOUT;
            request->windowId = -1;
            log_event("REQ_TIMEOUT id=%d arrivalTick=%d nowTick=%d",
                      request->id, request->arrivalTick, nowTick);
        }
    }
}

/* Print all requests as a plain ASCII table. */
void req_list(void)
{
    int i;

    printf("\n--- Requests (%d total) ---\n", requestCount);
    if (requestCount == 0) {
        printf("No requests.\n");
        return;
    }
    printf("%-4s %-11s %-6s %-3s %-4s %-10s %-5s %-9s %-9s\n",
           "ID", "Type", "Arrive", "Urg", "Min", "State", "Win", "Start", "Finish");
    for (i = 0; i < requestCount; ++i) {
        const Request *request = &requests[i];
        char arrival[REQ_SHORT_BUFFER];
        char start[REQ_SHORT_BUFFER];
        char finish[REQ_SHORT_BUFFER];
        char window[REQ_WINDOW_BUFFER];

        req_format_hm(request->arrivalTick, arrival, (int)sizeof(arrival));
        if (request->serviceStartTick >= 0) {
            ui_format_clock(request->serviceStartTick, start, (int)sizeof(start));
        } else {
            snprintf(start, sizeof(start), "-");
        }
        if (request->finishTick >= 0) {
            ui_format_clock(request->finishTick, finish, (int)sizeof(finish));
        } else {
            snprintf(finish, sizeof(finish), "-");
        }
        if (request->windowId >= 0) {
            snprintf(window, sizeof(window), "W%d", request->windowId + 1);
        } else {
            snprintf(window, sizeof(window), "-");
        }
        printf("%-4d %-11s %-6s %-3d %-4d %-10s %-5s %-9s %-9s\n",
               request->id, req_type_name(request->type), arrival,
               request->urgency, request->durationTick / TICKS_PER_MINUTE,
               req_state_name(request->state), window, start, finish);
    }
}

/* Request submenu. Adding a request follows the frozen command flow:
 * req_add -> schedule_dispatch -> report state -> storage_save. */
void req_menu(void)
{
    int choice;

    for (;;) {
        int typeChoice;
        int arrivalTick;
        int urgency;
        int id;
        Request *request;

        printf("\n--- Request management ---\n");
        printf("1. Add request\n");
        printf("2. List requests\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 2, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 2) {
            req_list();
            continue;
        }

        if (dayClosed || nowTick >= ENTRY_CLOSE_TICK) {
            printf("New requests are closed (at/after 18:00 or after closing).\n");
            continue;
        }
        printf("\nBusiness types:\n");
        printf("  1. SOCIAL     (social security, 6 min, W1/W2)\n");
        printf("  2. MEDICAL    (medical insurance, 8 min, W1/W2/W3)\n");
        printf("  3. HOUSEHOLD  (household registration, 12 min, W2/W3)\n");
        printf("  4. ENTERPRISE (enterprise services, 15 min, W4)\n");
        if (!ui_input_range("Business type (1-4): ", 1, 4, &typeChoice)) {
            return;
        }
        if (!ui_input_time("Arrival time (HH:MM): ", &arrivalTick)) {
            return;
        }
        if (!ui_input_range("Urgency (1 normal, 2 priority, 3 green channel): ", 1, 3, &urgency)) {
            return;
        }

        id = req_add(typeChoice - 1, arrivalTick, urgency);
        if (id <= 0) {
            printf("Request rejected: %s.\n", req_error_text(id));
            continue;
        }
        printf("Request #%d accepted.\n", id);
        schedule_dispatch();
        request = req_find(id);
        if (request != NULL) {
            if (request->windowId >= 0) {
                printf("Current state: %s (window W%d).\n",
                       req_state_name(request->state), request->windowId + 1);
            } else {
                printf("Current state: %s.\n", req_state_name(request->state));
            }
        }
        if (storage_save() != 0) {
            printf("Warning: snapshot could not be saved; state remains in memory.\n");
        }
    }
}
