/*
 * test_system.c - end-to-end tick pipeline, closing boundary (T16),
 * timeout ordering, and a mixed request/elevator lifecycle.
 * Must run in a CWD sandbox with marker files and data/ (see CMake).
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

static Request *find_request(int id)
{
    int i;

    for (i = 0; i < requestCount; i++) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return 0;
}

static void test_close_at_1800_without_work(void)
{
    state_reset();
    CHECK(sim_advance_minutes(599) == 599 * 12);
    CHECK(nowTick == 7188);
    CHECK(dayClosed == 0);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(nowTick == 7200);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    CHECK(window_pause(0) == 0);
    CHECK(window_resume(0) == 0);
    CHECK(window_start_maintenance(0) == 0);
    CHECK(window_end_maintenance(0) == 0);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_end_maintenance() == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(guideTaskCount == 0);
}

static void test_1800_release_keeps_day_open_until_done(void)
{
    int advanced;

    state_reset();
    CHECK(req_add(REQ_TYPE_ENTERPRISE, 7200, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    schedule_dispatch();
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    CHECK(requests[0].windowId == -1);
    CHECK(windows[3].status == WINDOW_IDLE);
    advanced = sim_advance_minutes(600);
    CHECK(advanced == 600 * 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 0);
    CHECK(requests[0].state == REQ_STATE_SERVING);
    CHECK(requests[0].windowId == 3);
    CHECK(requests[0].serviceStartTick == 7200);
    CHECK(requests[0].finishTick == 7380);
    CHECK(windows[3].status == WINDOW_SERVING);
    CHECK(windows[3].currentRequestId == 1);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(elevator_start_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_MAINTENANCE);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    advanced = sim_advance_minutes(20);
    CHECK(advanced == 180);
    CHECK(nowTick == 7380);
    CHECK(dayClosed == 1);
    CHECK(requests[0].state == REQ_STATE_DONE);
    CHECK(requests[0].finishTick == 7380);
    CHECK(windows[3].status == WINDOW_IDLE);
    CHECK(windows[3].busyTicks == 180);
    CHECK(sim_advance_minutes(1) == 0);
}

static void test_close_inside_a_minute_with_guide_task(void)
{
    state_reset();
    nowTick = ENTRY_CLOSE_TICK;
    elevator.floor = 4;
    elevator.targetFloor = 1;
    elevator.direction = ELEVATOR_DIR_DOWN;
    elevator.occupancy = 2;
    elevator.status = ELEVATOR_MOVING_LOADED;
    elevator.capacity = ELEVATOR_CAPACITY;
    guideTaskCount = 1;
    nextGuideTaskId = 2;
    memset(&guideTasks[0], 0, sizeof(guideTasks[0]));
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 4;
    guideTasks[0].toFloor = 1;
    guideTasks[0].count = 2;
    guideTasks[0].state = GUIDE_TASK_RUNNING;
    CHECK(sim_advance_minutes(1) == 3);
    CHECK(nowTick == 7203);
    CHECK(dayClosed == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.floor == 1);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(sim_advance_minutes(1) == 0);
}

static void test_serving_request_never_times_out(void)
{
    Request *serving;
    Request *waiting;

    state_reset();
    nowTick = 360;
    requestCount = 2;
    nextRequestId = 3;
    memset(&requests[0], 0, sizeof(requests[0]));
    requests[0].id = 1;
    requests[0].type = REQ_TYPE_SOCIAL;
    requests[0].arrivalTick = 0;
    requests[0].urgency = 1;
    requests[0].durationTick = SERVICE_TICKS_SOCIAL;
    requests[0].state = REQ_STATE_SERVING;
    requests[0].windowId = 0;
    requests[0].serviceStartTick = 350;
    requests[0].finishTick = 422;
    memset(&requests[1], 0, sizeof(requests[1]));
    requests[1].id = 2;
    requests[1].type = REQ_TYPE_SOCIAL;
    requests[1].arrivalTick = 0;
    requests[1].urgency = 1;
    requests[1].durationTick = SERVICE_TICKS_SOCIAL;
    requests[1].state = REQ_STATE_WAITING;
    requests[1].windowId = -1;
    requests[1].serviceStartTick = -1;
    requests[1].finishTick = -1;
    req_timeout_waiting();
    serving = find_request(1);
    waiting = find_request(2);
    CHECK(serving != 0);
    CHECK(waiting != 0);
    CHECK(serving->state == REQ_STATE_SERVING);
    CHECK(serving->windowId == 0);
    CHECK(serving->finishTick == 422);
    CHECK(waiting->state == REQ_STATE_TIMEOUT);
    CHECK(waiting->windowId == -1);
    CHECK(waiting->serviceStartTick == -1);
    CHECK(waiting->finishTick == -1);
}

static void test_mixed_lifecycle_and_audit(void)
{
    AuditSummary s;
    Request *r;

    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 2);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_ENTERPRISE, 0, 1) == 3);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 4);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_HOUSEHOLD, 0, 1) == 5);
    schedule_dispatch();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    r = find_request(1);
    CHECK(r != 0 && r->state == REQ_STATE_SERVING && r->windowId == 0);
    r = find_request(2);
    CHECK(r != 0 && r->state == REQ_STATE_SERVING && r->windowId == 1);
    r = find_request(3);
    CHECK(r != 0 && r->state == REQ_STATE_SERVING && r->windowId == 3);
    r = find_request(4);
    CHECK(r != 0 && r->state == REQ_STATE_WAITING && r->windowId == 0);
    r = find_request(5);
    CHECK(r != 0 && r->state == REQ_STATE_SERVING && r->windowId == 2);
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 72);
    CHECK(find_request(1)->state == REQ_STATE_DONE);
    CHECK(find_request(2)->state == REQ_STATE_DONE);
    CHECK(find_request(3)->state == REQ_STATE_SERVING);
    CHECK(find_request(4)->state == REQ_STATE_SERVING);
    CHECK(find_request(4)->windowId == 0);
    CHECK(find_request(4)->serviceStartTick == 72);
    CHECK(find_request(4)->finishTick == 144);
    CHECK(find_request(5)->state == REQ_STATE_SERVING);
    CHECK(windows[0].busyTicks == 72);
    CHECK(windows[1].busyTicks == 72);
    CHECK(windows[2].busyTicks == 72);
    CHECK(windows[3].busyTicks == 72);
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 144);
    CHECK(find_request(4)->state == REQ_STATE_DONE);
    CHECK(find_request(5)->state == REQ_STATE_DONE);
    CHECK(find_request(3)->state == REQ_STATE_SERVING);
    CHECK(windows[0].busyTicks == 144);
    CHECK(windows[1].busyTicks == 72);
    CHECK(windows[2].busyTicks == 144);
    CHECK(windows[3].busyTicks == 144);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[1].status == WINDOW_IDLE);
    CHECK(windows[2].status == WINDOW_IDLE);
    CHECK(windows[3].status == WINDOW_SERVING);
    CHECK(dayClosed == 0);
    CHECK(sim_advance_minutes(3) == 36);
    CHECK(nowTick == 180);
    CHECK(dayClosed == 0);
    CHECK(find_request(3)->state == REQ_STATE_DONE);
    CHECK(windows[3].busyTicks == 180);
    CHECK(windows[3].status == WINDOW_IDLE);
    audit_build_summary(&s);
    CHECK(s.requestDoneCount == 5);
    CHECK(s.requestTimeoutCount == 0);
    CHECK(s.requestUnfinishedCount == 0);
    CHECK(s.requestWaitingCount == 0);
    CHECK_NEAR(s.averageWaitMinutes, 1.2);
    CHECK_NEAR(s.longestWaitMinutes, 6.0);
    CHECK(s.windowBusyTicks[0] == 144);
    CHECK(s.windowBusyTicks[1] == 72);
    CHECK(s.windowBusyTicks[2] == 144);
    CHECK(s.windowBusyTicks[3] == 180);
    CHECK(s.windowPausedTicks[0] == 0);
    CHECK(s.windowPausedTicks[1] == 0);
    CHECK(s.windowPausedTicks[2] == 0);
    CHECK(s.windowPausedTicks[3] == 0);
    CHECK(s.windowMaintTicks[0] == 0);
    CHECK(s.windowMaintTicks[1] == 0);
    CHECK(s.windowMaintTicks[2] == 0);
    CHECK(s.windowMaintTicks[3] == 0);
    CHECK(s.windowAvailableTicks[0] == 180);
    CHECK(s.windowAvailableTicks[1] == 180);
    CHECK(s.windowAvailableTicks[2] == 180);
    CHECK(s.windowAvailableTicks[3] == 180);
    CHECK_NEAR(s.windowUtilization[0], 80.0);
    CHECK_NEAR(s.windowUtilization[1], 40.0);
    CHECK_NEAR(s.windowUtilization[2], 80.0);
    CHECK_NEAR(s.windowUtilization[3], 100.0);
    CHECK_NEAR(s.totalUtilization, 75.0);
    CHECK(s.typeDoneCount[REQ_TYPE_SOCIAL] == 3);
    CHECK(s.typeDoneCount[REQ_TYPE_MEDICAL] == 0);
    CHECK(s.typeDoneCount[REQ_TYPE_HOUSEHOLD] == 1);
    CHECK(s.typeDoneCount[REQ_TYPE_ENTERPRISE] == 1);
    CHECK(s.typeTimeoutCount[REQ_TYPE_SOCIAL] == 0);
    CHECK(s.typeTimeoutCount[REQ_TYPE_MEDICAL] == 0);
    CHECK(s.typeTimeoutCount[REQ_TYPE_HOUSEHOLD] == 0);
    CHECK(s.typeTimeoutCount[REQ_TYPE_ENTERPRISE] == 0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_SOCIAL], 2.0);
    CHECK(s.typeAverageWaitMinutes[REQ_TYPE_MEDICAL] < 0.0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_HOUSEHOLD], 0.0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_ENTERPRISE], 0.0);
    CHECK(s.guideWaitingCount == 0);
    CHECK(s.guideRunningCount == 0);
    CHECK(s.guideDoneCount == 1);
    CHECK(s.elevatorEmptyRunCount == 0);
    CHECK(s.elevatorOverloadCount == 0);
    /* All work is finished but it is only 08:15; the center still closes
     * automatically when the clock reaches 18:00. */
    CHECK(sim_advance_minutes(585) == 585 * 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(find_request(3)->state == REQ_STATE_DONE);
    CHECK(windows[3].busyTicks == 180);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
}

int main(void)
{
    test_close_at_1800_without_work();
    test_1800_release_keeps_day_open_until_done();
    test_close_inside_a_minute_with_guide_task();
    test_serving_request_never_times_out();
    test_mixed_lifecycle_and_audit();
    return test_finish("System integration tests");
}
