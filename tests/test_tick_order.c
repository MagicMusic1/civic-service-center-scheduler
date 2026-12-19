#include "bank.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

/*
 * Tick-driver tests for Member A's sim.c.
 *
 * B's functions (window_account_tick, window_complete_services,
 * schedule_dispatch) and C's functions (elevator_tick, storage_*) are
 * replaced by small test doubles in this file. They only provide the
 * minimum observable behaviour needed to check A's tick order, call
 * counts, closure boundary and logging. They do NOT verify the official
 * B/C business rules and must not be copied into the real modules.
 *
 * Build (from the repository root):
 *   gcc -std=c99 -Wall -Wextra -pedantic-errors -Iinclude ^
 *       tests\test_tick_order.c src\state.c src\ui.c src\request.c ^
 *       src\sim.c -o test_tick_order.exe
 */

#define MOCK_LOG_CAPACITY 128
#define MOCK_LOG_WIDTH 220
#define MOCK_CALL_CAPACITY 1024
#define MOCK_TICK_CAPACITY 256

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

static char gLogs[MOCK_LOG_CAPACITY][MOCK_LOG_WIDTH];
static int gLogCount = 0;
static char gCallSequence[MOCK_CALL_CAPACITY];
static int gCallLength = 0;
static int gAccountCalls = 0;
static int gCompleteCalls = 0;
static int gDispatchCalls = 0;
static int gElevatorCalls = 0;
static int gAccountTicks[MOCK_TICK_CAPACITY];
static int gOrderViolations = 0;
static int gMockAutoServe = 0;
static int gMockGuideFinishTick = 0;

static void mock_reset(void)
{
    gLogCount = 0;
    gCallLength = 0;
    gCallSequence[0] = '\0';
    gAccountCalls = 0;
    gCompleteCalls = 0;
    gDispatchCalls = 0;
    gElevatorCalls = 0;
    memset(gAccountTicks, 0, sizeof(gAccountTicks));
    gOrderViolations = 0;
    gMockAutoServe = 0;
    gMockGuideFinishTick = 0;
}

static void append_call(char code)
{
    if (gCallLength + 1 < MOCK_CALL_CAPACITY) {
        gCallSequence[gCallLength++] = code;
        gCallSequence[gCallLength] = '\0';
    }
}

static int mock_log_contains(const char *text)
{
    int i;

    for (i = 0; i < gLogCount; ++i) {
        if (strstr(gLogs[i], text) != NULL) {
            return 1;
        }
    }
    return 0;
}

static int call_sequence_is_pattern(const char *pattern, int repeats)
{
    size_t patternLength = strlen(pattern);
    int i;

    if (gCallLength != (int)(patternLength * (size_t)repeats)) {
        return 0;
    }
    for (i = 0; i < repeats; ++i) {
        if (strncmp(gCallSequence + (size_t)i * patternLength,
                    pattern, patternLength) != 0) {
            return 0;
        }
    }
    return 1;
}

/* ---- Test doubles for Member B / Member C symbols ---- */

void log_event(const char *fmt, ...)
{
    va_list args;
    int index;

    if (fmt == NULL || gLogCount >= MOCK_LOG_CAPACITY) {
        return;
    }
    index = gLogCount++;
    va_start(args, fmt);
    vsnprintf(gLogs[index], sizeof(gLogs[index]), fmt, args);
    va_end(args);
}

/* Step 0: runs before nowTick is incremented. */
void window_account_tick(void)
{
    append_call('0');
    if (gAccountCalls < MOCK_TICK_CAPACITY) {
        gAccountTicks[gAccountCalls] = nowTick;
    }
    gAccountCalls++;
}

/* Step 2: release must already have happened before this mock runs. */
void window_complete_services(void)
{
    int i;

    append_call('2');
    gCompleteCalls++;
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_SCHEDULED &&
            requests[i].arrivalTick <= nowTick) {
            gOrderViolations++;
        }
    }
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_SERVING &&
            requests[i].finishTick == nowTick) {
            int windowId = requests[i].windowId;

            requests[i].state = REQ_STATE_DONE;
            if (windowId >= 0 && windowId < WINDOW_COUNT) {
                windows[windowId].status = WINDOW_IDLE;
                windows[windowId].pausePending = 0;
                windows[windowId].currentRequestId = -1;
                windows[windowId].completedCount++;
            }
        }
    }
}

/* Step 4: timeout must already have happened before this mock runs. */
void schedule_dispatch(void)
{
    int i;

    append_call('4');
    gDispatchCalls++;
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            nowTick - requests[i].arrivalTick >= WAIT_TIMEOUT_TICKS) {
            gOrderViolations++;
        }
    }
    if (!gMockAutoServe) {
        return;
    }
    if (windows[0].status != WINDOW_IDLE || windows[0].pausePending != 0) {
        return;
    }
    /* Minimal test-only start of one W1-compatible request. */
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            (requests[i].windowId == -1 || requests[i].windowId == 0) &&
            req_window_can_serve(requests[i].type, 0)) {
            requests[i].windowId = 0;
            requests[i].state = REQ_STATE_SERVING;
            requests[i].serviceStartTick = nowTick;
            requests[i].finishTick = nowTick + requests[i].durationTick;
            windows[0].status = WINDOW_SERVING;
            windows[0].pausePending = 0;
            windows[0].currentRequestId = requests[i].id;
            return;
        }
    }
}

/* Step 5: optionally finish all guide tasks at a chosen tick. */
void elevator_tick(void)
{
    int i;

    append_call('5');
    gElevatorCalls++;
    if (gMockGuideFinishTick > 0 && nowTick >= gMockGuideFinishTick) {
        for (i = 0; i < guideTaskCount; ++i) {
            if (guideTasks[i].state == GUIDE_TASK_WAITING ||
                guideTasks[i].state == GUIDE_TASK_RUNNING) {
                guideTasks[i].state = GUIDE_TASK_DONE;
            }
        }
    }
}

void window_menu(void) {}
void audit_menu(void) {}
void elevator_menu(void) {}
void storage_menu(void) {}
int storage_load(void) { return 1; }
int storage_save(void) { return 0; }

/* ---- Test cases ---- */

static void test_driver_order_and_counts(void)
{
    int i;

    state_reset();
    mock_reset();
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 24);
    CHECK(dayClosed == 0);
    CHECK(gAccountCalls == 24);
    CHECK(gCompleteCalls == 24);
    CHECK(gDispatchCalls == 24);
    CHECK(gElevatorCalls == 24);
    CHECK(call_sequence_is_pattern("0245", 24));
    for (i = 0; i < 24; ++i) {
        CHECK(gAccountTicks[i] == i);
    }
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("TIME_ADVANCE ticks=24 nowTick=24 dayClosed=0"));
}

static void test_release_and_timeout_order(void)
{
    state_reset();
    mock_reset();
    CHECK(req_add(REQ_TYPE_COUNT, 0, 1) == REQ_ERR_INPUT);
    CHECK(requestCount == 0);
    CHECK(mock_log_contains("REQ_REJECT reason=INPUT"));

    /* Request due at tick 12 must be released before completion runs. */
    state_reset();
    mock_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 12, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    CHECK(mock_log_contains("REQ_ACCEPT id=1 type=SOCIAL arrivalTick=12 urgency=1 durationTick=72 state=SCHEDULED"));
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 12);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("REQ_RELEASE id=1 state=WAITING"));

    /* At exactly 360 ticks the request must already be TIMEOUT
     * before schedule_dispatch is invoked. */
    state_reset();
    mock_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(sim_advance_minutes(30) == 360);
    CHECK(nowTick == 360);
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);
    CHECK(requests[0].windowId == -1);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("REQ_TIMEOUT id=1 arrivalTick=0 nowTick=360"));
}

static void test_completion_boundary_with_mock_service(void)
{
    state_reset();
    mock_reset();
    gMockAutoServe = 1;
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(requests[0].state == REQ_STATE_SERVING);
    CHECK(requests[0].windowId == 0);
    CHECK(requests[0].serviceStartTick == 0);
    CHECK(requests[0].finishTick == 72);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 72);
    CHECK(requests[0].state == REQ_STATE_DONE);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].completedCount == 1);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("TIME_ADVANCE ticks=72 nowTick=72 dayClosed=0"));
}

static void test_close_at_1800_without_work(void)
{
    state_reset();
    mock_reset();
    nowTick = 7188;
    CHECK(sim_advance_minutes(5) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(gAccountCalls == 12);
    CHECK(gCompleteCalls == 12);
    CHECK(gDispatchCalls == 12);
    CHECK(gElevatorCalls == 12);
    CHECK(call_sequence_is_pattern("0245", 12));
    CHECK(mock_log_contains("DAY_CLOSED nowTick=7200"));
    CHECK(mock_log_contains("TIME_ADVANCE ticks=12 nowTick=7200 dayClosed=1"));
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(gAccountCalls == 12);
    CHECK(nowTick == 7200);
}

static void test_close_mid_minute_when_guide_finishes(void)
{
    state_reset();
    mock_reset();
    nowTick = 7200;
    guideTaskCount = 1;
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 1;
    guideTasks[0].toFloor = 5;
    guideTasks[0].count = 2;
    guideTasks[0].state = GUIDE_TASK_RUNNING;
    gMockGuideFinishTick = 7205;
    CHECK(sim_advance_minutes(2) == 5);
    CHECK(nowTick == 7205);
    CHECK(dayClosed == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(gAccountCalls == 5);
    CHECK(call_sequence_is_pattern("0245", 5));
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("DAY_CLOSED nowTick=7205"));
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(gElevatorCalls == 5);
}

static void test_1800_request_times_out_then_closes(void)
{
    state_reset();
    mock_reset();
    nowTick = 7188;
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 7212);
    CHECK(dayClosed == 0);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(mock_log_contains("REQ_RELEASE id=1 state=WAITING"));
    CHECK(gOrderViolations == 0);
    CHECK(sim_advance_minutes(29) == 348);
    CHECK(nowTick == 7560);
    CHECK(dayClosed == 1);
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);
    CHECK(requests[0].windowId == -1);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("REQ_TIMEOUT id=1 arrivalTick=7200 nowTick=7560"));
    CHECK(mock_log_contains("DAY_CLOSED nowTick=7560"));
    CHECK(sim_advance_minutes(1) == 0);
}

int main(void)
{
    test_driver_order_and_counts();
    test_release_and_timeout_order();
    test_completion_boundary_with_mock_service();
    test_close_at_1800_without_work();
    test_close_mid_minute_when_guide_finishes();
    test_1800_request_times_out_then_closes();

    printf("Tick order tests: %d checks, %d failure(s).\n",
           gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
