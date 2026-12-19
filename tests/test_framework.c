#include "bank.h"
#include <stdio.h>
#include <string.h>

/*
 * Framework smoke tests for Member A's modules (state, UI helpers,
 * request management, tick driver). The B and C functions used by the
 * driver are replaced by the small test doubles below, so this file
 * keeps testing only Member A's behaviour. Dispatch, service completion,
 * elevator behaviour, persistence and full-system scenarios have their
 * own test executables.
 *
 * Build (from the repository root):
 *   gcc -std=c99 -Wall -Wextra -pedantic-errors -Iinclude ^
 *       tests\test_framework.c src\state.c src\ui.c src\request.c ^
 *       src\sim.c -o test_framework.exe
 */

static int gChecks = 0;
static int gFailures = 0;

static void check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("FAIL line %d: %s\n", line, expression);
    }
}

#define CHECK(expr) check((expr) != 0, #expr, __LINE__)

static int streq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static void test_defaults_and_lookups(void)
{
    int i;

    state_reset();
    CHECK(nowTick == 0);
    CHECK(dayClosed == 0);
    CHECK(nextRequestId == 1);
    CHECK(nextGuideTaskId == 1);
    CHECK(requestCount == 0);
    CHECK(guideTaskCount == 0);
    for (i = 0; i < WINDOW_COUNT; ++i) {
        CHECK(windows[i].status == WINDOW_IDLE);
        CHECK(windows[i].pausePending == 0);
        CHECK(windows[i].currentRequestId == -1);
        CHECK(windows[i].completedCount == 0);
        CHECK(windows[i].busyTicks == 0);
        CHECK(windows[i].pausedTicks == 0);
        CHECK(windows[i].maintTicks == 0);
    }
    CHECK(elevator.floor == 1);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.capacity == ELEVATOR_CAPACITY);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(elevator.overloadCount == 0);

    CHECK(req_type_valid(REQ_TYPE_SOCIAL) == 1);
    CHECK(req_type_valid(REQ_TYPE_ENTERPRISE) == 1);
    CHECK(req_type_valid(-1) == 0);
    CHECK(req_type_valid(REQ_TYPE_COUNT) == 0);
    CHECK(req_service_ticks(REQ_TYPE_SOCIAL) == 72);
    CHECK(req_service_ticks(REQ_TYPE_MEDICAL) == 96);
    CHECK(req_service_ticks(REQ_TYPE_HOUSEHOLD) == 144);
    CHECK(req_service_ticks(REQ_TYPE_ENTERPRISE) == 180);
    CHECK(req_service_ticks(REQ_TYPE_COUNT) == 0);
    CHECK(req_service_ticks(-1) == 0);

    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 0) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 1) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 2) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 3) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 0) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 1) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 2) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 3) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 0) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 1) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 2) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 3) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 0) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 1) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 2) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 3) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_COUNT, 0) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, -1) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, WINDOW_COUNT) == 0);

    CHECK(streq(req_type_name(REQ_TYPE_SOCIAL), "SOCIAL"));
    CHECK(streq(req_type_name(REQ_TYPE_MEDICAL), "MEDICAL"));
    CHECK(streq(req_type_name(REQ_TYPE_HOUSEHOLD), "HOUSEHOLD"));
    CHECK(streq(req_type_name(REQ_TYPE_ENTERPRISE), "ENTERPRISE"));
    CHECK(streq(req_type_name(REQ_TYPE_COUNT), "UNKNOWN"));
    CHECK(streq(req_state_name(REQ_STATE_SCHEDULED), "SCHEDULED"));
    CHECK(streq(req_state_name(REQ_STATE_WAITING), "WAITING"));
    CHECK(streq(req_state_name(REQ_STATE_SERVING), "SERVING"));
    CHECK(streq(req_state_name(REQ_STATE_DONE), "DONE"));
    CHECK(streq(req_state_name(REQ_STATE_TIMEOUT), "TIMEOUT"));
    CHECK(streq(req_state_name(99), "UNKNOWN"));
}

static void test_clock_formatting(void)
{
    char buffer[16];

    ui_format_clock(0, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "08:00:00"));
    ui_format_clock(1, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "08:00:05"));
    ui_format_clock(12, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "08:01:00"));
    ui_format_clock(720, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "09:00:00"));
    ui_format_clock(1440, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "10:00:00"));
    ui_format_clock(7200, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "18:00:00"));
    ui_format_clock(8639, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "19:59:55"));
    ui_format_clock(-1, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "--:--:--"));
    ui_format_clock(0, NULL, 16);
    ui_format_clock(0, buffer, 0);
}

static void test_request_add_validation(void)
{
    int i;
    int rejected;

    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 2) == 1);
    CHECK(requestCount == 1);
    CHECK(nextRequestId == 2);
    CHECK(requests[0].id == 1);
    CHECK(requests[0].type == REQ_TYPE_SOCIAL);
    CHECK(requests[0].arrivalTick == 0);
    CHECK(requests[0].urgency == 2);
    CHECK(requests[0].durationTick == 72);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(requests[0].windowId == -1);
    CHECK(requests[0].serviceStartTick == -1);
    CHECK(requests[0].finishTick == -1);

    CHECK(req_add(REQ_TYPE_MEDICAL, 12, 1) == 2);
    CHECK(requests[1].state == REQ_STATE_SCHEDULED);
    CHECK(requests[1].durationTick == 96);
    CHECK(nextRequestId == 3);

    CHECK(req_add(REQ_TYPE_COUNT, 0, 1) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 0) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 4) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, 1, 1) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, -1, 1) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, -12, 1) == REQ_ERR_TIME);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7212, 1) == REQ_ERR_TIME);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7199, 1) == REQ_ERR_INPUT);
    CHECK(requestCount == 2);
    CHECK(nextRequestId == 3);

    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 3) == 3);
    CHECK(requests[2].state == REQ_STATE_SCHEDULED);
    CHECK(requests[2].urgency == 3);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == 4);

    /* Closed check comes before field validation. */
    state_reset();
    dayClosed = 1;
    CHECK(req_add(REQ_TYPE_COUNT, -1, 99) == REQ_ERR_CLOSED);
    state_reset();
    nowTick = ENTRY_CLOSE_TICK;
    CHECK(req_add(REQ_TYPE_COUNT, -1, 99) == REQ_ERR_CLOSED);
    CHECK(requestCount == 0);
    CHECK(nextRequestId == 1);

    /* FAILED calls never change requestCount or nextRequestId. */
    state_reset();
    for (i = 0; i < 10; ++i) {
        rejected = req_add(REQ_TYPE_SOCIAL, 1, 1);
        CHECK(rejected == REQ_ERR_INPUT);
    }
    CHECK(requestCount == 0);
    CHECK(nextRequestId == 1);

    /* Capacity boundary and FULL error. */
    state_reset();
    requestCount = MAX_REQUESTS - 1;
    nextRequestId = MAX_REQUESTS;
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == MAX_REQUESTS);
    CHECK(requestCount == MAX_REQUESTS);
    CHECK(nextRequestId == MAX_REQUESTS + 1);
    CHECK(requests[MAX_REQUESTS - 1].id == MAX_REQUESTS);
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == REQ_ERR_FULL);
    CHECK(requestCount == MAX_REQUESTS);
    CHECK(nextRequestId == MAX_REQUESTS + 1);
}

static void test_release_and_timeout(void)
{
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(req_add(REQ_TYPE_MEDICAL, 12, 1) == 2);
    CHECK(req_add(REQ_TYPE_HOUSEHOLD, 24, 3) == 3);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(requests[1].state == REQ_STATE_SCHEDULED);
    CHECK(requests[2].state == REQ_STATE_SCHEDULED);

    req_release_due();
    CHECK(requests[1].state == REQ_STATE_SCHEDULED);
    nowTick = 12;
    req_release_due();
    CHECK(requests[1].state == REQ_STATE_WAITING);
    CHECK(requests[1].windowId == -1);
    CHECK(requests[2].state == REQ_STATE_SCHEDULED);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    nowTick = 24;
    req_release_due();
    CHECK(requests[2].state == REQ_STATE_WAITING);
    CHECK(requests[0].state == REQ_STATE_WAITING);

    nowTick = 360;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);
    CHECK(requests[0].windowId == -1);
    CHECK(requests[1].state == REQ_STATE_WAITING);
    CHECK(requests[2].state == REQ_STATE_WAITING);
    nowTick = 372;
    req_timeout_waiting();
    CHECK(requests[1].state == REQ_STATE_TIMEOUT);
    CHECK(requests[2].state == REQ_STATE_WAITING);
    nowTick = 384;
    req_timeout_waiting();
    CHECK(requests[2].state == REQ_STATE_TIMEOUT);

    /* One tick before the timeout boundary must not time out. */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    nowTick = 359;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_WAITING);
    nowTick = 360;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);

    /* Non-WAITING states are never timed out. */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    requests[0].state = REQ_STATE_DONE;
    nowTick = 7200;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_DONE);
    requests[0].state = REQ_STATE_SERVING;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_SERVING);

    /* Closed days must not release or time out anything. */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    requests[0].state = REQ_STATE_SCHEDULED;
    requests[0].arrivalTick = 12;
    nowTick = 12;
    dayClosed = 1;
    req_release_due();
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    requests[0].state = REQ_STATE_WAITING;
    nowTick = 7200;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_WAITING);
}

static void test_aging_and_precedes(void)
{
    int a;
    int b;
    int c;

    state_reset();
    a = req_add(REQ_TYPE_SOCIAL, 0, 1);
    b = req_add(REQ_TYPE_SOCIAL, 0, 2);
    c = req_add(REQ_TYPE_SOCIAL, 12, 1);
    CHECK(a == 1);
    CHECK(b == 2);
    CHECK(c == 3);
    nowTick = 12;
    req_release_due();
    CHECK(requests[2].state == REQ_STATE_WAITING);

    CHECK(req_effective_urgency(a) == 1);
    CHECK(req_effective_urgency(b) == 2);
    CHECK(req_effective_urgency(c) == 1);
    CHECK(req_precedes(b, a) == 1);
    CHECK(req_precedes(a, b) == 0);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, a) == 0);

    nowTick = 120;
    CHECK(req_effective_urgency(a) == 2);
    CHECK(req_effective_urgency(b) == 3);
    CHECK(req_effective_urgency(c) == 1);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, a) == 0);

    nowTick = 132;
    CHECK(req_effective_urgency(c) == 2);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, b) == 0);
    CHECK(req_precedes(b, a) == 1);
    CHECK(requests[0].urgency == 1);
    CHECK(requests[1].urgency == 2);
    CHECK(requests[2].urgency == 1);

    nowTick = 10000;
    CHECK(req_effective_urgency(a) == 3);
    CHECK(req_effective_urgency(b) == 3);
    CHECK(req_effective_urgency(c) == 3);
    CHECK(req_precedes(a, b) == 1);
    CHECK(req_precedes(b, a) == 0);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, b) == 0);

    CHECK(req_precedes(a, a) == 0);
    CHECK(req_precedes(a, 999) == 0);
    CHECK(req_precedes(999, a) == 0);
    CHECK(req_effective_urgency(999) == -1);

    requests[1].state = REQ_STATE_DONE;
    CHECK(req_precedes(a, b) == 0);
    CHECK(req_precedes(b, a) == 0);
    requests[1].state = REQ_STATE_WAITING;

    state_reset();
    nowTick = 0;
}

static void test_simulation_driver(void)
{
    state_reset();
    CHECK(sim_advance_minutes(0) == 0);
    CHECK(sim_advance_minutes(-3) == 0);
    CHECK(nowTick == 0);

    state_reset();
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 24);
    CHECK(dayClosed == 0);

    state_reset();
    nowTick = 5;
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(nowTick == 5);
    CHECK(dayClosed == 0);

    /* Release, wait boundary and timeout through the real tick driver. */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 12, 1) == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 12);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(sim_advance_minutes(29) == 348);
    CHECK(nowTick == 360);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 372);
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);

    /* Close early at 18:00 when there is no unfinished work. */
    state_reset();
    nowTick = 7188;
    CHECK(sim_advance_minutes(3) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);

    /* An unfinished request prevents closing. */
    state_reset();
    nowTick = 7188;
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == 1);
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 7212);
    CHECK(dayClosed == 0);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    requests[0].state = REQ_STATE_DONE;
    CHECK(sim_advance_minutes(1) == 1);
    CHECK(nowTick == 7213);
    CHECK(dayClosed == 1);

    /* An unfinished guidance task also prevents closing. */
    state_reset();
    nowTick = 7188;
    guideTaskCount = 1;
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 1;
    guideTasks[0].toFloor = 5;
    guideTasks[0].count = 2;
    guideTasks[0].state = GUIDE_TASK_WAITING;
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 7212);
    CHECK(dayClosed == 0);
    guideTasks[0].state = GUIDE_TASK_DONE;
    CHECK(sim_advance_minutes(1) == 1);
    CHECK(nowTick == 7213);
    CHECK(dayClosed == 1);

    /* Completed/timed-out records do not block closing. */
    state_reset();
    nowTick = 7188;
    requestCount = 2;
    requests[0].state = REQ_STATE_DONE;
    requests[1].state = REQ_STATE_TIMEOUT;
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
}

/* Test doubles: Member B/C symbols are intentionally inert here. */
void log_event(const char *fmt, ...)
{
    (void)fmt;
}

void window_account_tick(void)
{
}

void window_complete_services(void)
{
}

void window_menu(void)
{
}

int window_pause(int windowId)
{
    (void)windowId;
    return 0;
}

int window_resume(int windowId)
{
    (void)windowId;
    return 0;
}

int window_start_maintenance(int windowId)
{
    (void)windowId;
    return 0;
}

int window_end_maintenance(int windowId)
{
    (void)windowId;
    return 0;
}

void schedule_dispatch(void)
{
}

void audit_menu(void)
{
}

void audit_build_summary(AuditSummary *out)
{
    if (out != 0) {
        memset(out, 0, sizeof(*out));
    }
}

void elevator_tick(void)
{
}

void elevator_menu(void)
{
}

int elevator_add_task(int fromFloor, int toFloor, int count)
{
    (void)fromFloor;
    (void)toFloor;
    (void)count;
    return -1;
}

int elevator_start_maintenance(void)
{
    return 0;
}

int elevator_end_maintenance(void)
{
    return 0;
}

void storage_set_program_path(const char *programPath)
{
    (void)programPath;
}

int storage_load(void)
{
    return 0;
}

int storage_save(void)
{
    return 0;
}

void storage_menu(void)
{
}

int main(void)
{
    test_defaults_and_lookups();
    test_clock_formatting();
    test_request_add_validation();
    test_release_and_timeout();
    test_aging_and_precedes();
    test_simulation_driver();

    printf("Framework smoke tests: %d checks, %d failure(s).\n",
           gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
