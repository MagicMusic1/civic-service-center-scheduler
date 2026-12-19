/*
 * test_storage.c - snapshot validation, atomic loading, round trips and
 * run.log timestamps (rule section 7; scenario T18).
 * The test must run in a CWD sandbox containing CMakeLists.txt,
 * include/bank.h and data/ (CMake creates and selects it for ctest).
 */
#include "bank.h"
#include "test_support.h"
#include <stdio.h>
#include <string.h>

#define REQ_PATH "data/requests.txt"
#define RES_PATH "data/resources.txt"
#define LOG_PATH "data/run.log"
#define TEST_TEXT_MAX 16384

typedef struct {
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
} SavedState;

static SavedState gSaved;

static void save_state_copy(void)
{
    gSaved.nowTick = nowTick;
    gSaved.dayClosed = dayClosed;
    gSaved.nextRequestId = nextRequestId;
    gSaved.nextGuideTaskId = nextGuideTaskId;
    gSaved.requestCount = requestCount;
    memcpy(gSaved.requests, requests, sizeof(requests));
    memcpy(gSaved.windows, windows, sizeof(windows));
    gSaved.elevator = elevator;
    gSaved.guideTaskCount = guideTaskCount;
    memcpy(gSaved.guideTasks, guideTasks, sizeof(guideTasks));
}

static int state_matches_saved(void)
{
    int i;

    if (nowTick != gSaved.nowTick || dayClosed != gSaved.dayClosed ||
        nextRequestId != gSaved.nextRequestId ||
        nextGuideTaskId != gSaved.nextGuideTaskId ||
        requestCount != gSaved.requestCount ||
        guideTaskCount != gSaved.guideTaskCount) {
        return 0;
    }
    if (memcmp(windows, gSaved.windows, sizeof(windows)) != 0) {
        return 0;
    }
    if (memcmp(&elevator, &gSaved.elevator, sizeof(elevator)) != 0) {
        return 0;
    }
    for (i = 0; i < requestCount; i++) {
        if (memcmp(&requests[i], &gSaved.requests[i], sizeof(Request)) != 0) {
            return 0;
        }
    }
    for (i = 0; i < guideTaskCount; i++) {
        if (memcmp(&guideTasks[i], &gSaved.guideTasks[i],
                   sizeof(GuideTask)) != 0) {
            return 0;
        }
    }
    return 1;
}

static int load_must_fail(void)
{
    int rc = storage_load();

    return rc == -1 && state_matches_saved();
}

static void clear_data(void)
{
    remove(REQ_PATH);
    remove(RES_PATH);
    remove(LOG_PATH);
}

static int file_exists(const char *path)
{
    FILE *fp = fopen(path, "r");

    if (fp == 0) {
        return 0;
    }
    fclose(fp);
    return 1;
}

static int read_text_file(const char *path, char *buffer, int bufferSize)
{
    FILE *fp = fopen(path, "r");
    size_t got;

    if (fp == 0 || bufferSize <= 0) {
        return -1;
    }
    got = fread(buffer, 1, (size_t)(bufferSize - 1), fp);
    fclose(fp);
    buffer[got] = '\0';
    return (int)got;
}

static int write_text_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    int ok;

    if (fp == 0) {
        return 0;
    }
    ok = fputs(text, fp) >= 0;
    if (fclose(fp) != 0) {
        ok = 0;
    }
    return ok;
}

static int replace_text(const char *src, const char *find,
                        const char *replacement, char *dst, int dstSize)
{
    const char *p = strstr(src, find);
    int prefix;
    int replLen;
    int suffix;
    int total;

    if (p == 0) {
        return 0;
    }
    prefix = (int)(p - src);
    replLen = (int)strlen(replacement);
    suffix = (int)strlen(p + strlen(find));
    total = prefix + replLen + suffix;
    if (total >= dstSize) {
        return 0;
    }
    memcpy(dst, src, (size_t)prefix);
    memcpy(dst + prefix, replacement, (size_t)replLen);
    memcpy(dst + prefix + replLen, p + strlen(find), (size_t)suffix);
    dst[total] = '\0';
    return 1;
}

static void test_reject_and_new_day(void)
{
    char reqValid[TEST_TEXT_MAX];
    char resValid[TEST_TEXT_MAX];
    char buf[TEST_TEXT_MAX];

    clear_data();
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(storage_save() == 0);
    CHECK(read_text_file(REQ_PATH, reqValid, (int)sizeof(reqValid)) > 0);
    CHECK(read_text_file(RES_PATH, resValid, (int)sizeof(resValid)) > 0);
    CHECK(strstr(reqValid, "CIVIC_REQUESTS 1\ncount 1\nrequest 1 0 0 1 72 2 0 0 72\nEND_REQUESTS\n") != 0);
    CHECK(strstr(resValid, "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 2\nnextGuideTaskId 1\nwindows 4\n") != 0);
    CHECK(strstr(resValid, "window 0 1 0 1 0 0 0 0\n") != 0);
    CHECK(strstr(resValid, "elevator 1 1 0 0 0 8 0 0\n") != 0);
    CHECK(strstr(resValid, "guideCount 0\nEND_RESOURCES\n") != 0);

    state_reset();
    CHECK(req_add(REQ_TYPE_MEDICAL, 0, 2) == 1);
    save_state_copy();

    /* Exactly one snapshot file exists: loading must fail atomically. */
    CHECK(write_text_file(REQ_PATH, reqValid));
    remove(RES_PATH);
    CHECK(load_must_fail());
    remove(REQ_PATH);
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());

    /* Empty files. */
    CHECK(write_text_file(REQ_PATH, ""));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, ""));
    CHECK(load_must_fail());

    /* Truncated files. */
    CHECK(replace_text(reqValid, "END_REQUESTS\n", "", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "END_RESOURCES\n", "", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());

    /* Snapshot format version mismatch. */
    CHECK(replace_text(reqValid, "CIVIC_REQUESTS 1", "CIVIC_REQUESTS 2", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "CIVIC_RESOURCES 1", "CIVIC_RESOURCES 2", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());

    /* Extra content, wrong count and invalid cross references. */
    CHECK(replace_text(reqValid, "END_REQUESTS\n", "EXTRA\nEND_REQUESTS\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(reqValid, "count 1\n", "count 2\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(reqValid, "request 1 0 0 1 72 2 0 0 72", "request 1 0 0 1 73 2 0 0 72", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());

    /* Invalid resources fields and inconsistent links. */
    CHECK(replace_text(resValid, "dayClosed 0", "dayClosed 2", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "nowTick 0\n", "nowTick 1\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "nextRequestId 2\n", "nextRequestId 3\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "nextGuideTaskId 1\n", "nextGuideTaskId 2\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "window 0 1 0 1 0 0 0 0\n", "window 0 1 0 2 0 0 0 0\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());

    /* A failed parse must not have consumed or changed any in-memory data. */
    CHECK(state_matches_saved());
    CHECK(requestCount == 1);
    CHECK(requests[0].id == 1);
    CHECK(requests[0].type == REQ_TYPE_MEDICAL);
    CHECK(windows[0].status == WINDOW_IDLE);

    /* Both files missing: new business day, state reset. */
    remove(REQ_PATH);
    remove(RES_PATH);
    CHECK(storage_load() == 1);
    CHECK(nowTick == OPEN_TIME_TICK);
    CHECK(dayClosed == 0);
    CHECK(requestCount == 0);
    CHECK(guideTaskCount == 0);
    CHECK(nextRequestId == 1);
    CHECK(nextGuideTaskId == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].currentRequestId == -1);
    CHECK(windows[0].busyTicks == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.floor == 1);
    CHECK(elevator.occupancy == 0);
    CHECK(file_exists(LOG_PATH));
}

static void test_round_trip_complex_state(void)
{
    clear_data();
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 2);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_MEDICAL, 0, 1) == 4);
    schedule_dispatch();
    CHECK(window_pause(3) == 1);
    CHECK(req_add(REQ_TYPE_ENTERPRISE, 0, 1) == 5);
    schedule_dispatch();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(elevator_add_task(2, 5, 1) == 2);
    CHECK(nowTick == 12);
    CHECK(requestCount == 5);
    CHECK(requests[0].state == REQ_STATE_SERVING);
    CHECK(requests[0].windowId == 0);
    CHECK(requests[1].state == REQ_STATE_SERVING);
    CHECK(requests[1].windowId == 1);
    CHECK(requests[2].state == REQ_STATE_WAITING);
    CHECK(requests[2].windowId == 0);
    CHECK(requests[3].state == REQ_STATE_SERVING);
    CHECK(requests[3].windowId == 2);
    CHECK(requests[4].state == REQ_STATE_WAITING);
    CHECK(requests[4].windowId == -1);
    CHECK(windows[3].status == WINDOW_PAUSED);
    CHECK(windows[3].pausedTicks == 12);
    CHECK(windows[0].busyTicks == 12);
    CHECK(windows[1].busyTicks == 12);
    CHECK(windows[2].busyTicks == 12);
    CHECK(guideTaskCount == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(storage_save() == 0);
    save_state_copy();
    state_reset();
    CHECK(requestCount == 0);
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(nowTick == 12);
    CHECK(requestCount == 5);
    CHECK(nextRequestId == 6);
    CHECK(guideTaskCount == 2);
    CHECK(nextGuideTaskId == 3);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(windows[3].status == WINDOW_PAUSED);
    CHECK(windows[3].pausedTicks == 12);
    CHECK(requests[2].windowId == 0);
    CHECK(requests[4].windowId == -1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_IDLE);
}

static void test_moving_and_closed_snapshots(void)
{
    clear_data();
    state_reset();
    CHECK(elevator_add_task(3, 1, 2) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    save_state_copy();
    CHECK(storage_save() == 0);
    state_reset();
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);

    clear_data();
    state_reset();
    CHECK(elevator_add_task(1, 4, 3) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 2);
    CHECK(elevator.targetFloor == 4);
    CHECK(elevator.occupancy == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    save_state_copy();
    CHECK(storage_save() == 0);
    state_reset();
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 3);

    clear_data();
    state_reset();
    nowTick = ENTRY_CLOSE_TICK;
    dayClosed = 1;
    save_state_copy();
    CHECK(storage_save() == 0);
    state_reset();
    CHECK(dayClosed == 0);
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(dayClosed == 1);
    CHECK(nowTick == ENTRY_CLOSE_TICK);
    CHECK(requestCount == 0);
}

static void test_log_timestamps(void)
{
    char logText[TEST_TEXT_MAX];

    clear_data();
    state_reset();
    nowTick = 0;
    log_event("TEST log line one");
    nowTick = TICKS_PER_MINUTE;
    log_event("TEST log line two %d", 7);
    CHECK(read_text_file(LOG_PATH, logText, (int)sizeof(logText)) > 0);
    CHECK(strstr(logText, "[08:00:00] TEST log line one\n") != 0);
    CHECK(strstr(logText, "[08:01:00] TEST log line two 7\n") != 0);
    nowTick = 2 * TICKS_PER_HOUR;
    log_event("TEST log line three");
    CHECK(read_text_file(LOG_PATH, logText, (int)sizeof(logText)) > 0);
    CHECK(strstr(logText, "[10:00:00] TEST log line three\n") != 0);
}

int main(void)
{
    test_reject_and_new_day();
    test_round_trip_complex_state();
    test_moving_and_closed_snapshots();
    test_log_timestamps();
    return test_finish("Storage tests");
}
