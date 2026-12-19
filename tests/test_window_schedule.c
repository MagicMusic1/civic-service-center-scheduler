/*
 * test_window_schedule.c - window state, scheduling and aging tests.
 * Covers rule sections 3.2-3.7 and scenarios T4, T15, T21, T22.
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

static Request *request_at(int id)
{
    int i;

    for (i = 0; i < requestCount; i++) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return 0;
}

static int add_request(int type, int arrivalTick, int urgency)
{
    return req_add(type, arrivalTick, urgency);
}

static void add_request_and_dispatch(int type, int arrivalTick, int urgency)
{
    int id = req_add(type, arrivalTick, urgency);

    CHECK(id > 0);
    schedule_dispatch();
}

static void set_waiting_request(int slot, int id, int type, int arrivalTick,
                                int urgency, int windowId)
{
    Request *r = &requests[slot];

    memset(r, 0, sizeof(*r));
    r->id = id;
    r->type = type;
    r->arrivalTick = arrivalTick;
    r->urgency = urgency;
    r->durationTick = req_service_ticks(type);
    r->state = REQ_STATE_WAITING;
    r->windowId = windowId;
    r->serviceStartTick = -1;
    r->finishTick = -1;
}

static void set_serving_request(int slot, int id, int type, int arrivalTick,
                                int urgency, int windowId, int startTick,
                                int finishTick)
{
    Request *r = &requests[slot];

    memset(r, 0, sizeof(*r));
    r->id = id;
    r->type = type;
    r->arrivalTick = arrivalTick;
    r->urgency = urgency;
    r->durationTick = req_service_ticks(type);
    r->state = REQ_STATE_SERVING;
    r->windowId = windowId;
    r->serviceStartTick = startTick;
    r->finishTick = finishTick;
}

static void test_window_transitions(void)
{
    state_reset();
    CHECK(window_pause(-1) == 0);
    CHECK(window_pause(4) == 0);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(window_resume(0) == 0);
    CHECK(window_end_maintenance(0) == 0);
    CHECK(window_start_maintenance(0) == 1);
    CHECK(windows[0].status == WINDOW_MAINTENANCE);
    CHECK(window_pause(0) == 0);
    CHECK(window_resume(0) == 0);
    CHECK(window_start_maintenance(0) == 0);
    CHECK(window_end_maintenance(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(window_pause(0) == 0);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].pausePending == 0);
    CHECK(window_pause(1) == 1);
    CHECK(window_start_maintenance(1) == 1);
    CHECK(windows[1].status == WINDOW_MAINTENANCE);
    CHECK(window_pause(1) == 0);
    CHECK(window_resume(1) == 0);
    CHECK(window_end_maintenance(1) == 1);
    CHECK(windows[1].status == WINDOW_IDLE);

    state_reset();
    add_request_and_dispatch(REQ_TYPE_SOCIAL, 0, 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].pausePending == 1);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].pausePending == 0);
    CHECK(window_resume(0) == 0);
    CHECK(window_start_maintenance(0) == 0);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].currentRequestId == 1);
}

static void test_pending_pause_cancel_and_effective(void)
{
    state_reset();
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 2);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(request_at(1)->state == REQ_STATE_SERVING);
    CHECK(request_at(1)->windowId == 0);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->windowId == 1);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
    CHECK(request_at(3)->windowId == 0);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].pausePending == 1);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(request_at(3)->windowId == 1);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
    CHECK(window_pause(0) == 0);
    CHECK(windows[0].pausePending == 1);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].pausePending == 0);
    CHECK(window_resume(0) == 0);
    CHECK(request_at(3)->windowId == 1);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].pausePending == 1);
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 72);
    CHECK(request_at(1)->state == REQ_STATE_DONE);
    CHECK(request_at(2)->state == REQ_STATE_DONE);
    CHECK(request_at(3)->state == REQ_STATE_SERVING);
    CHECK(request_at(3)->windowId == 1);
    CHECK(request_at(3)->serviceStartTick == 72);
    CHECK(request_at(3)->finishTick == 144);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(windows[0].pausePending == 0);
    CHECK(windows[0].currentRequestId == -1);
    CHECK(windows[0].completedCount == 1);
    CHECK(windows[0].busyTicks == 72);
    CHECK(windows[0].pausedTicks == 0);
    CHECK(windows[1].status == WINDOW_SERVING);
    CHECK(windows[1].currentRequestId == 3);
    CHECK(windows[1].completedCount == 1);
    CHECK(windows[1].busyTicks == 72);
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 144);
    CHECK(request_at(3)->state == REQ_STATE_DONE);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(windows[0].busyTicks == 72);
    CHECK(windows[0].pausedTicks == 72);
    CHECK(windows[1].status == WINDOW_IDLE);
    CHECK(windows[1].completedCount == 2);
    CHECK(windows[1].busyTicks == 144);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[1].status == WINDOW_IDLE);
}

static void test_pending_pause_without_alternative(void)
{
    state_reset();
    CHECK(window_pause(1) == 1);
    CHECK(windows[1].status == WINDOW_PAUSED);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 2);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 1);
    CHECK(request_at(2)->windowId == 0);
    CHECK(request_at(3)->windowId == 0);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].pausePending == 1);
    CHECK(request_at(2)->windowId == -1);
    CHECK(request_at(3)->windowId == -1);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].pausePending == 0);
    CHECK(request_at(2)->windowId == 0);
    CHECK(request_at(3)->windowId == 0);
    CHECK(request_at(2)->state == REQ_STATE_WAITING);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
}

static void test_allocation_rules(void)
{
    int id;

    state_reset();
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 2);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(request_at(1)->state == REQ_STATE_SERVING);
    CHECK(request_at(1)->windowId == 0);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->windowId == 1);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
    CHECK(request_at(3)->windowId == 0);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(windows[1].currentRequestId == 2);
    id = add_request(REQ_TYPE_SOCIAL, 0, 1);
    CHECK(id == 4);
    CHECK(request_at(4)->windowId == -1);
    CHECK(request_at(4)->state == REQ_STATE_WAITING);
    schedule_dispatch();
    CHECK(request_at(4)->windowId == 1);
    id = add_request(REQ_TYPE_MEDICAL, 0, 1);
    CHECK(id == 5);
    schedule_dispatch();
    CHECK(request_at(5)->state == REQ_STATE_SERVING);
    CHECK(request_at(5)->windowId == 2);
    CHECK(request_at(5)->serviceStartTick == 0);
    CHECK(request_at(5)->finishTick == 96);
    CHECK(windows[2].status == WINDOW_SERVING);
    CHECK(windows[2].currentRequestId == 5);
    id = add_request(REQ_TYPE_SOCIAL, 0, 1);
    CHECK(id == 6);
    schedule_dispatch();
    CHECK(request_at(6)->windowId == 0);
    CHECK(request_at(6)->state == REQ_STATE_WAITING);

    /* Equal workload: the shorter queue wins even when it is on W2. */
    state_reset();
    nowTick = 0;
    windows[0].status = WINDOW_SERVING;
    windows[0].currentRequestId = 1;
    windows[1].status = WINDOW_SERVING;
    windows[1].currentRequestId = 2;
    set_serving_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0, 0, 72);
    set_serving_request(1, 2, REQ_TYPE_HOUSEHOLD, 0, 1, 1, 0, 144);
    set_waiting_request(2, 3, REQ_TYPE_SOCIAL, 0, 1, 0);
    requestCount = 3;
    nextRequestId = 4;
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 4);
    schedule_dispatch();
    CHECK(request_at(4)->state == REQ_STATE_WAITING);
    CHECK(request_at(4)->windowId == 1);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(windows[1].currentRequestId == 2);
}

static void test_aging_rules(void)
{
    state_reset();
    nowTick = 0;
    windows[0].status = WINDOW_IDLE;
    windows[0].currentRequestId = -1;
    windows[0].pausePending = 0;
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0);
    set_waiting_request(1, 2, REQ_TYPE_SOCIAL, 0, 2, 0);
    requestCount = 2;
    nextRequestId = 3;
    CHECK(req_precedes(2, 1) == 1);
    CHECK(req_precedes(1, 2) == 0);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 2);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->serviceStartTick == 0);
    CHECK(request_at(2)->finishTick == 72);
    CHECK(request_at(2)->urgency == 2);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(request_at(1)->windowId == 0);

    state_reset();
    nowTick = 120;
    windows[0].status = WINDOW_IDLE;
    windows[0].currentRequestId = -1;
    windows[0].pausePending = 0;
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0);
    set_waiting_request(1, 2, REQ_TYPE_SOCIAL, 120, 2, 0);
    requestCount = 2;
    nextRequestId = 3;
    CHECK(req_effective_urgency(1) == 2);
    CHECK(req_effective_urgency(2) == 2);
    CHECK(req_precedes(1, 2) == 1);
    CHECK(req_precedes(2, 1) == 0);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 1);
    CHECK(request_at(1)->state == REQ_STATE_SERVING);
    CHECK(request_at(1)->serviceStartTick == 120);
    CHECK(request_at(1)->finishTick == 192);
    CHECK(request_at(1)->urgency == 1);
    CHECK(request_at(2)->state == REQ_STATE_WAITING);
    CHECK(request_at(2)->windowId == 0);

    state_reset();
    nowTick = 119;
    windows[0].status = WINDOW_IDLE;
    windows[0].currentRequestId = -1;
    windows[0].pausePending = 0;
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0);
    set_waiting_request(1, 2, REQ_TYPE_SOCIAL, 108, 2, 0);
    requestCount = 2;
    nextRequestId = 3;
    CHECK(req_effective_urgency(1) == 1);
    CHECK(req_effective_urgency(2) == 2);
    CHECK(req_precedes(2, 1) == 1);
    CHECK(req_precedes(1, 2) == 0);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 2);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->serviceStartTick == 119);
    CHECK(request_at(2)->finishTick == 191);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
}

static void test_aging_cap(void)
{
    state_reset();
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, -1);
    requestCount = 1;
    nextRequestId = 2;
    nowTick = 119;
    CHECK(req_effective_urgency(1) == 1);
    nowTick = 120;
    CHECK(req_effective_urgency(1) == 2);
    nowTick = 239;
    CHECK(req_effective_urgency(1) == 2);
    nowTick = 240;
    CHECK(req_effective_urgency(1) == 3);
    nowTick = 10000;
    CHECK(req_effective_urgency(1) == 3);
    CHECK(request_at(1)->urgency == 1);
}

static void test_aging_does_not_bypass_timeout(void)
{
    state_reset();
    CHECK(window_pause(0) == 1);
    CHECK(window_pause(1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(request_at(1)->windowId == -1);
    CHECK(sim_advance_minutes(29) == 348);
    CHECK(nowTick == 348);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(req_effective_urgency(1) == 3);
    CHECK(request_at(1)->urgency == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 360);
    CHECK(request_at(1)->state == REQ_STATE_TIMEOUT);
    CHECK(request_at(1)->windowId == -1);
    CHECK(request_at(1)->serviceStartTick == -1);
    CHECK(request_at(1)->finishTick == -1);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(windows[0].pausedTicks == 360);
    CHECK(windows[1].pausedTicks == 360);
    CHECK(windows[2].status == WINDOW_IDLE);
    CHECK(window_resume(0) == 1);
    CHECK(window_resume(1) == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 372);
    CHECK(request_at(1)->state == REQ_STATE_TIMEOUT);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[1].status == WINDOW_IDLE);
}

static void test_dispatch_guard_when_closed(void)
{
    state_reset();
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    dayClosed = 1;
    schedule_dispatch();
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(request_at(1)->windowId == -1);
    CHECK(windows[0].status == WINDOW_IDLE);
    dayClosed = 0;
}

int main(void)
{
    test_window_transitions();
    test_pending_pause_cancel_and_effective();
    test_pending_pause_without_alternative();
    test_allocation_rules();
    test_aging_rules();
    test_aging_cap();
    test_aging_does_not_bypass_timeout();
    test_dispatch_guard_when_closed();
    return test_finish("Window and scheduling tests");
}
