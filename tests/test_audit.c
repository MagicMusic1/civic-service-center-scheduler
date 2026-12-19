/*
 * test_audit.c - audit metrics: waiting times, utilization, guide counts
 * and per-business-type statistics (rule section 6; T17 and T23).
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

static void set_request(int slot, int id, int type, int arrivalTick,
                        int state, int windowId, int startTick, int finishTick)
{
    Request *r = &requests[slot];

    memset(r, 0, sizeof(*r));
    r->id = id;
    r->type = type;
    r->arrivalTick = arrivalTick;
    r->urgency = 1;
    r->durationTick = req_service_ticks(type);
    r->state = state;
    r->windowId = windowId;
    r->serviceStartTick = startTick;
    r->finishTick = finishTick;
}

static void test_empty_summary(void)
{
    AuditSummary s;
    int i;

    state_reset();
    audit_build_summary(&s);
    CHECK(s.requestDoneCount == 0);
    CHECK(s.requestTimeoutCount == 0);
    CHECK(s.requestUnfinishedCount == 0);
    CHECK(s.requestWaitingCount == 0);
    CHECK(s.averageWaitMinutes < 0.0);
    CHECK(s.longestWaitMinutes < 0.0);
    CHECK(s.totalUtilization < 0.0);
    for (i = 0; i < WINDOW_COUNT; i++) {
        CHECK(s.windowAvailableTicks[i] == 0);
        CHECK(s.windowUtilization[i] < 0.0);
        CHECK(s.windowBusyTicks[i] == 0);
        CHECK(s.windowPausedTicks[i] == 0);
        CHECK(s.windowMaintTicks[i] == 0);
    }
    CHECK(s.guideWaitingCount == 0);
    CHECK(s.guideRunningCount == 0);
    CHECK(s.guideDoneCount == 0);
    CHECK(s.elevatorEmptyRunCount == 0);
    CHECK(s.elevatorOverloadCount == 0);
    for (i = 0; i < REQ_TYPE_COUNT; i++) {
        CHECK(s.typeDoneCount[i] == 0);
        CHECK(s.typeTimeoutCount[i] == 0);
        CHECK(s.typeAverageWaitMinutes[i] < 0.0);
    }
}

static void test_t17_hand_computed_timeline(void)
{
    AuditSummary s;

    state_reset();
    CHECK(window_pause(1) == 1);
    CHECK(window_start_maintenance(2) == 1);
    CHECK(req_add(REQ_TYPE_ENTERPRISE, 0, 1) == 1);
    schedule_dispatch();
    CHECK(windows[3].status == WINDOW_SERVING);
    CHECK(windows[3].currentRequestId == 1);
    CHECK(sim_advance_minutes(5) == 60);
    CHECK(nowTick == 60);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].busyTicks == 0);
    CHECK(windows[0].pausedTicks == 0);
    CHECK(windows[0].maintTicks == 0);
    CHECK(windows[1].pausedTicks == 60);
    CHECK(windows[2].maintTicks == 60);
    CHECK(windows[3].busyTicks == 60);
    CHECK(windows[3].status == WINDOW_SERVING);
    CHECK(window_resume(1) == 1);
    CHECK(window_end_maintenance(2) == 1);
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 84);
    CHECK(windows[1].status == WINDOW_IDLE);
    CHECK(windows[2].status == WINDOW_IDLE);
    CHECK(windows[3].busyTicks == 84);
    CHECK(window_pause(3) == 1);
    CHECK(windows[3].status == WINDOW_SERVING);
    CHECK(windows[3].pausePending == 1);
    CHECK(sim_advance_minutes(8) == 96);
    CHECK(nowTick == 180);
    CHECK(requests[0].state == REQ_STATE_DONE);
    CHECK(windows[3].status == WINDOW_PAUSED);
    CHECK(windows[3].pausePending == 0);
    CHECK(windows[3].busyTicks == 180);
    CHECK(windows[3].pausedTicks == 0);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 192);
    CHECK(windows[3].pausedTicks == 12);
    CHECK(windows[3].busyTicks == 180);
    audit_build_summary(&s);
    CHECK(s.requestDoneCount == 1);
    CHECK(s.requestTimeoutCount == 0);
    CHECK(s.requestUnfinishedCount == 0);
    CHECK(s.requestWaitingCount == 0);
    CHECK_NEAR(s.averageWaitMinutes, 0.0);
    CHECK_NEAR(s.longestWaitMinutes, 0.0);
    CHECK(s.windowBusyTicks[0] == 0);
    CHECK(s.windowBusyTicks[1] == 0);
    CHECK(s.windowBusyTicks[2] == 0);
    CHECK(s.windowBusyTicks[3] == 180);
    CHECK(s.windowPausedTicks[1] == 60);
    CHECK(s.windowMaintTicks[2] == 60);
    CHECK(s.windowPausedTicks[3] == 12);
    CHECK(s.windowAvailableTicks[0] == 192);
    CHECK(s.windowAvailableTicks[1] == 132);
    CHECK(s.windowAvailableTicks[2] == 132);
    CHECK(s.windowAvailableTicks[3] == 180);
    CHECK_NEAR(s.windowUtilization[0], 0.0);
    CHECK_NEAR(s.windowUtilization[1], 0.0);
    CHECK_NEAR(s.windowUtilization[2], 0.0);
    CHECK_NEAR(s.windowUtilization[3], 100.0);
    CHECK_NEAR(s.totalUtilization, 180.0 * 100.0 / 636.0);
    CHECK(s.typeDoneCount[REQ_TYPE_ENTERPRISE] == 1);
    CHECK(s.typeDoneCount[REQ_TYPE_SOCIAL] == 0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_ENTERPRISE], 0.0);
    CHECK(s.typeAverageWaitMinutes[REQ_TYPE_SOCIAL] < 0.0);
}

static void test_done_samples_timeouts_and_breakdown(void)
{
    AuditSummary s;

    state_reset();
    nowTick = 1200;
    requestCount = 8;
    nextRequestId = 9;
    set_request(0, 1, REQ_TYPE_SOCIAL, 0, REQ_STATE_DONE, 0, 120, 192);
    set_request(1, 2, REQ_TYPE_MEDICAL, 0, REQ_STATE_DONE, 2, 0, 96);
    set_request(2, 3, REQ_TYPE_HOUSEHOLD, 0, REQ_STATE_TIMEOUT, -1, -1, -1);
    set_request(3, 4, REQ_TYPE_SOCIAL, 1100, REQ_STATE_WAITING, -1, -1, -1);
    set_request(4, 5, REQ_TYPE_ENTERPRISE, 1190, REQ_STATE_SERVING, 3, 1200, 1380);
    set_request(5, 6, REQ_TYPE_SOCIAL, 1300, REQ_STATE_SCHEDULED, -1, -1, -1);
    set_request(6, 7, REQ_TYPE_ENTERPRISE, 100, REQ_STATE_DONE, 3, 160, 340);
    set_request(7, 8, REQ_TYPE_MEDICAL, 800, REQ_STATE_TIMEOUT, -1, -1, -1);
    windows[0].busyTicks = 200;
    windows[0].pausedTicks = 100;
    windows[0].maintTicks = 50;
    windows[1].busyTicks = 0;
    windows[2].busyTicks = 300;
    windows[3].busyTicks = 500;
    windows[3].pausedTicks = 200;
    guideTaskCount = 3;
    nextGuideTaskId = 4;
    guideTasks[0].id = 1;
    guideTasks[0].state = GUIDE_TASK_WAITING;
    guideTasks[1].id = 2;
    guideTasks[1].state = GUIDE_TASK_RUNNING;
    guideTasks[2].id = 3;
    guideTasks[2].state = GUIDE_TASK_DONE;
    elevator.emptyRunCount = 7;
    elevator.overloadCount = 2;
    audit_build_summary(&s);
    CHECK(s.requestDoneCount == 3);
    CHECK(s.requestTimeoutCount == 2);
    CHECK(s.requestUnfinishedCount == 3);
    CHECK(s.requestWaitingCount == 1);
    CHECK_NEAR(s.averageWaitMinutes, 5.0);
    CHECK_NEAR(s.longestWaitMinutes, 10.0);
    CHECK(s.windowAvailableTicks[0] == 1050);
    CHECK(s.windowAvailableTicks[1] == 1200);
    CHECK(s.windowAvailableTicks[2] == 1200);
    CHECK(s.windowAvailableTicks[3] == 1000);
    CHECK_NEAR(s.windowUtilization[0], 200.0 * 100.0 / 1050.0);
    CHECK_NEAR(s.windowUtilization[1], 0.0);
    CHECK_NEAR(s.windowUtilization[2], 25.0);
    CHECK_NEAR(s.windowUtilization[3], 50.0);
    CHECK_NEAR(s.totalUtilization, 1000.0 * 100.0 / 4450.0);
    CHECK(s.windowBusyTicks[0] == 200);
    CHECK(s.windowPausedTicks[0] == 100);
    CHECK(s.windowMaintTicks[0] == 50);
    CHECK(s.windowBusyTicks[3] == 500);
    CHECK(s.windowPausedTicks[3] == 200);
    CHECK(s.guideWaitingCount == 1);
    CHECK(s.guideRunningCount == 1);
    CHECK(s.guideDoneCount == 1);
    CHECK(s.elevatorEmptyRunCount == 7);
    CHECK(s.elevatorOverloadCount == 2);
    CHECK(s.typeDoneCount[REQ_TYPE_SOCIAL] == 1);
    CHECK(s.typeDoneCount[REQ_TYPE_MEDICAL] == 1);
    CHECK(s.typeDoneCount[REQ_TYPE_HOUSEHOLD] == 0);
    CHECK(s.typeDoneCount[REQ_TYPE_ENTERPRISE] == 1);
    CHECK(s.typeTimeoutCount[REQ_TYPE_SOCIAL] == 0);
    CHECK(s.typeTimeoutCount[REQ_TYPE_MEDICAL] == 1);
    CHECK(s.typeTimeoutCount[REQ_TYPE_HOUSEHOLD] == 1);
    CHECK(s.typeTimeoutCount[REQ_TYPE_ENTERPRISE] == 0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_SOCIAL], 10.0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_MEDICAL], 0.0);
    CHECK(s.typeAverageWaitMinutes[REQ_TYPE_HOUSEHOLD] < 0.0);
    CHECK_NEAR(s.typeAverageWaitMinutes[REQ_TYPE_ENTERPRISE], 5.0);
}

static void test_zero_denominator_window(void)
{
    AuditSummary s;

    state_reset();
    nowTick = 100;
    windows[0].pausedTicks = 100;
    windows[0].busyTicks = 0;
    audit_build_summary(&s);
    CHECK(s.windowAvailableTicks[0] == 0);
    CHECK(s.windowUtilization[0] < 0.0);
    CHECK(s.windowAvailableTicks[1] == 100);
    CHECK_NEAR(s.windowUtilization[1], 0.0);
    CHECK_NEAR(s.totalUtilization, 0.0);
    windows[0].busyTicks = 5;
    audit_build_summary(&s);
    CHECK(s.windowAvailableTicks[0] == 0);
    CHECK(s.windowUtilization[0] < 0.0);
    /* Total utilization = sum(busy) / sum(available); W1 adds no
     * available ticks but its five busy ticks still enter the numerator. */
    CHECK_NEAR(s.totalUtilization, 5.0 * 100.0 / 300.0);
}

int main(void)
{
    test_empty_summary();
    test_t17_hand_computed_timeline();
    test_done_samples_timeouts_and_breakdown();
    test_zero_denominator_window();
    return test_finish("Audit tests");
}
