#include "bank.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>

/* Member C: snapshot persistence, run.log and the data menu (rule 7).
 *
 * Project root lookup is done again for every operation (no caching):
 *   1. the current directory and its parents are searched for a
 *      directory containing both CMakeLists.txt and include/bank.h;
 *   2. if that fails, the directory of the executable path supplied by
 *      storage_set_program_path() (argv[0] from main) is searched.
 * This makes the program independent of the IDE working directory.
 *
 * Snapshot format v1 (fixed field order, one record per line):
 *   requests.txt
 *     CIVIC_REQUESTS 1
 *     count <N>
 *     request <id> <type> <arrivalTick> <urgency> <durationTick>
 *             <state> <windowId> <serviceStartTick> <finishTick>
 *     ...
 *     END_REQUESTS
 *   resources.txt
 *     CIVIC_RESOURCES 1
 *     nowTick <N>
 *     dayClosed <0|1>
 *     nextRequestId <N>
 *     nextGuideTaskId <N>
 *     windows 4
 *     window <index> <status> <pausePending> <currentRequestId>
 *            <completedCount> <busyTicks> <pausedTicks> <maintTicks>
 *     ...
 *     elevator <floor> <targetFloor> <direction> <occupancy> <status>
 *              <capacity> <emptyRunCount> <overloadCount>
 *     guideCount <N>
 *     guide <id> <fromFloor> <toFloor> <count> <state>
 *     ...
 *     END_RESOURCES
 *
 * Loading parses into a temporary snapshot, validates the complete pair,
 * and only then replaces the shared globals. A failed load therefore
 * never installs partial data and never disturbs the in-memory state.
 */

#define STORAGE_PATH_MAX 1024
#define STORAGE_LINE_MAX 512
#define STORAGE_ERROR_MAX 256
#define STORAGE_MAX_TICK (ENTRY_CLOSE_TICK + MAX_REQUESTS * SERVICE_TICKS_ENTERPRISE)

#define REQ_FILE "data/requests.txt"
#define RES_FILE "data/resources.txt"
#define LOG_FILE "data/run.log"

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
} StorageSnapshot;

/* One scratch snapshot reused by every load attempt. */
static StorageSnapshot storage_scratch;
static char storage_program_path[STORAGE_PATH_MAX];

static void storage_set_error(char *err, size_t errCap, const char *fmt, ...)
{
    va_list ap;

    if (err == 0 || errCap == 0) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(err, errCap, fmt, ap);
    va_end(ap);
}

#define STORAGE_REJECT(...) do { \
    storage_set_error(err, errCap, __VA_ARGS__); \
    return 0; \
} while (0)

void storage_set_program_path(const char *programPath)
{
    if (programPath == 0 || programPath[0] == '\0' ||
        strlen(programPath) >= sizeof(storage_program_path)) {
        storage_program_path[0] = '\0';
        return;
    }
    strcpy(storage_program_path, programPath);
}

static int storage_file_readable(const char *path)
{
    FILE *fp = fopen(path, "rb");

    if (fp == 0) {
        return 0;
    }
    fclose(fp);
    return 1;
}

/* Join an optional root ("", "." or a directory) with a relative path. */
static int storage_join_path(char *out, size_t outSize,
                             const char *root, const char *relative)
{
    int n;

    if (root == 0 || root[0] == '\0' || strcmp(root, ".") == 0) {
        n = snprintf(out, outSize, "%s", relative);
    } else {
        size_t len = strlen(root);
        if (root[len - 1] == '/' || root[len - 1] == '\\') {
            n = snprintf(out, outSize, "%s%s", root, relative);
        } else {
            /* Covers normal directories and a drive prefix such as "C:". */
            n = snprintf(out, outSize, "%s/%s", root, relative);
        }
    }
    return n > 0 && (size_t)n < outSize;
}

static int storage_has_root_markers(const char *root)
{
    char makefile[STORAGE_PATH_MAX];
    char header[STORAGE_PATH_MAX];

    if (!storage_join_path(makefile, sizeof(makefile), root, "CMakeLists.txt") ||
        !storage_join_path(header, sizeof(header), root, "include/bank.h")) {
        return 0;
    }
    return storage_file_readable(makefile) && storage_file_readable(header);
}

/* Search the current directory and its ancestors using relative paths.
 * This needs no non-standard getcwd()/chdir() calls. */
static int storage_find_root_from_cwd(char *root, size_t rootSize)
{
    char candidate[STORAGE_PATH_MAX];
    char next[STORAGE_PATH_MAX];
    int depth;

    strcpy(candidate, ".");
    for (depth = 0; depth < 64; ++depth) {
        int n;

        if (storage_has_root_markers(candidate)) {
            if (strcmp(candidate, ".") == 0) {
                root[0] = '\0';
            } else {
                snprintf(root, rootSize, "%s", candidate);
            }
            return 1;
        }
        if (strcmp(candidate, ".") == 0) {
            n = snprintf(next, sizeof(next), "..");
        } else {
            n = snprintf(next, sizeof(next), "%s/..", candidate);
        }
        if (n < 0 || (size_t)n >= sizeof(next)) {
            break;
        }
        strcpy(candidate, next);
    }
    return 0;
}

/* Search from the directory containing the executable path upwards. */
static int storage_find_root_from_program_dir(char *root, size_t rootSize)
{
    char copy[STORAGE_PATH_MAX];
    char dir[STORAGE_PATH_MAX];
    char *slash;
    size_t i;
    size_t length;

    if (storage_program_path[0] == '\0') {
        return 0;
    }
    length = strlen(storage_program_path);
    if (length >= sizeof(copy)) {
        return 0;
    }
    strcpy(copy, storage_program_path);
    for (i = 0; i < length; ++i) {
        if (copy[i] == '\\') {
            copy[i] = '/';
        }
    }
    slash = strrchr(copy, '/');
    if (slash == 0) {
        return 0; /* no directory hint in argv[0] */
    }
    if (slash == copy) {
        dir[0] = '/';
        dir[1] = '\0';
    } else {
        size_t dirLength = (size_t)(slash - copy);
        if (dirLength >= sizeof(dir)) {
            return 0;
        }
        memcpy(dir, copy, dirLength);
        dir[dirLength] = '\0';
        if (dirLength == 2 && dir[1] == ':') {
            dir[2] = '/';
            dir[3] = '\0';
        }
    }

    for (i = 0; i < 64; ++i) {
        if (storage_has_root_markers(dir)) {
            snprintf(root, rootSize, "%s", dir);
            return 1;
        }
        if (strcmp(dir, "/") == 0) {
            break;
        }
        if (strlen(dir) == 3 && dir[1] == ':' && dir[2] == '/') {
            break;
        }
        slash = strrchr(dir, '/');
        if (slash == 0) {
            break;
        }
        if (slash == dir) {
            dir[0] = '/';
            dir[1] = '\0';
        } else {
            *slash = '\0';
            if (strcmp(dir, ".") == 0) {
                break;
            }
            if (strlen(dir) == 2 && dir[1] == ':') {
                /* root-relative path "C:/CMakeLists.txt" is tested next */
            }
        }
    }
    return 0;
}

static int storage_resolve_root(char *root, size_t rootSize)
{
    if (storage_find_root_from_cwd(root, rootSize)) {
        return 1;
    }
    if (storage_find_root_from_program_dir(root, rootSize)) {
        return 1;
    }
    fprintf(stderr, "Storage error: cannot locate project root "
            "(need CMakeLists.txt and include/bank.h).\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Strict line reading and snapshot parsing                            */
/* ------------------------------------------------------------------ */

/* Return 1 = line read, 0 = clean EOF, -1 = read error, -2 = too long. */
static int storage_read_line_raw(FILE *fp, char *line, size_t cap)
{
    size_t length;

    if (fgets(line, (int)cap, fp) == 0) {
        return ferror(fp) ? -1 : 0;
    }
    length = strlen(line);
    if (length > 0 && line[length - 1] == '\n') {
        line[--length] = '\0';
        if (length > 0 && line[length - 1] == '\r') {
            line[--length] = '\0';
        }
    } else {
        if (!feof(fp)) {
            return -2;
        }
        if (length > 0 && line[length - 1] == '\r') {
            line[--length] = '\0';
        }
    }
    return 1;
}

static int storage_parse_read_line(FILE *fp, char *line, size_t cap,
                                   int *lineNo, char *err, size_t errCap)
{
    int r = storage_read_line_raw(fp, line, cap);

    if (r == 1) {
        (*lineNo)++;
        return 1;
    }
    if (r == 0) {
        storage_set_error(err, errCap, "unexpected end of file after line %d", *lineNo);
    } else if (r == -2) {
        storage_set_error(err, errCap, "line %d is too long", *lineNo + 1);
    } else {
        storage_set_error(err, errCap, "read error near line %d", *lineNo + 1);
    }
    return 0;
}

static int storage_check_eof(FILE *fp, char *err, size_t errCap)
{
    char line[STORAGE_LINE_MAX];
    int r = storage_read_line_raw(fp, line, sizeof(line));

    if (r == 0) {
        return 1;
    }
    if (r == 1) {
        storage_set_error(err, errCap, "extra content after the end marker");
    } else if (r == -2) {
        storage_set_error(err, errCap, "extra content after the end marker (line too long)");
    } else {
        storage_set_error(err, errCap, "read error after the end marker");
    }
    return 0;
}

static int storage_parse_requests(FILE *fp, StorageSnapshot *s,
                                  char *err, size_t errCap)
{
    char line[STORAGE_LINE_MAX];
    int lineNo = 0;
    int used = 0;
    int count = 0;
    int i;

    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "CIVIC_REQUESTS 1") != 0) {
        STORAGE_REJECT("requests.txt line 1: expected 'CIVIC_REQUESTS 1'");
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "count %d%n", &count, &used) != 1 ||
        line[used] != '\0' || count < 0 || count > MAX_REQUESTS) {
        STORAGE_REJECT("requests.txt line 2: invalid count");
    }
    s->requestCount = count;

    for (i = 0; i < count; ++i) {
        int id, type, arrivalTick, urgency, durationTick;
        int state, windowId, serviceStartTick, finishTick;

        if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
            return 0;
        }
        used = 0;
        if (sscanf(line,
                   "request %d %d %d %d %d %d %d %d %d%n",
                   &id, &type, &arrivalTick, &urgency, &durationTick,
                   &state, &windowId, &serviceStartTick, &finishTick,
                   &used) != 9 || line[used] != '\0') {
            STORAGE_REJECT("requests.txt line %d: invalid request record", lineNo);
        }
        s->requests[i].id = id;
        s->requests[i].type = type;
        s->requests[i].arrivalTick = arrivalTick;
        s->requests[i].urgency = urgency;
        s->requests[i].durationTick = durationTick;
        s->requests[i].state = state;
        s->requests[i].windowId = windowId;
        s->requests[i].serviceStartTick = serviceStartTick;
        s->requests[i].finishTick = finishTick;
    }

    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "END_REQUESTS") != 0) {
        STORAGE_REJECT("requests.txt line %d: expected END_REQUESTS", lineNo);
    }
    if (!storage_check_eof(fp, err, errCap)) {
        return 0;
    }
    return 1;
}

static int storage_parse_resources(FILE *fp, StorageSnapshot *s,
                                   char *err, size_t errCap)
{
    char line[STORAGE_LINE_MAX];
    int lineNo = 0;
    int used = 0;
    int i;

    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "CIVIC_RESOURCES 1") != 0) {
        STORAGE_REJECT("resources.txt line 1: expected 'CIVIC_RESOURCES 1'");
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "nowTick %d%n", &s->nowTick, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid nowTick", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "dayClosed %d%n", &s->dayClosed, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid dayClosed", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "nextRequestId %d%n", &s->nextRequestId, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid nextRequestId", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "nextGuideTaskId %d%n", &s->nextGuideTaskId, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid nextGuideTaskId", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "windows 4") != 0) {
        STORAGE_REJECT("resources.txt line %d: expected 'windows 4'", lineNo);
    }

    for (i = 0; i < WINDOW_COUNT; ++i) {
        int index, status, pending, currentId, completed;
        int busy, paused, maint;

        if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
            return 0;
        }
        used = 0;
        if (sscanf(line,
                   "window %d %d %d %d %d %d %d %d%n",
                   &index, &status, &pending, &currentId, &completed,
                   &busy, &paused, &maint, &used) != 8 ||
            line[used] != '\0' || index != i) {
            STORAGE_REJECT("resources.txt line %d: invalid window record", lineNo);
        }
        s->windows[i].status = status;
        s->windows[i].pausePending = pending;
        s->windows[i].currentRequestId = currentId;
        s->windows[i].completedCount = completed;
        s->windows[i].busyTicks = busy;
        s->windows[i].pausedTicks = paused;
        s->windows[i].maintTicks = maint;
    }

    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line,
               "elevator %d %d %d %d %d %d %d %d%n",
               &s->elevator.floor, &s->elevator.targetFloor,
               &s->elevator.direction, &s->elevator.occupancy,
               &s->elevator.status, &s->elevator.capacity,
               &s->elevator.emptyRunCount, &s->elevator.overloadCount,
               &used) != 8 || line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid elevator record", lineNo);
    }

    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "guideCount %d%n", &s->guideTaskCount, &used) != 1 ||
        line[used] != '\0' || s->guideTaskCount < 0 ||
        s->guideTaskCount > MAX_GUIDE_TASKS) {
        STORAGE_REJECT("resources.txt line %d: invalid guideCount", lineNo);
    }
    for (i = 0; i < s->guideTaskCount; ++i) {
        int id, fromFloor, toFloor, count, state;

        if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
            return 0;
        }
        used = 0;
        if (sscanf(line, "guide %d %d %d %d %d%n",
                   &id, &fromFloor, &toFloor, &count, &state, &used) != 5 ||
            line[used] != '\0') {
            STORAGE_REJECT("resources.txt line %d: invalid guide task record", lineNo);
        }
        s->guideTasks[i].id = id;
        s->guideTasks[i].fromFloor = fromFloor;
        s->guideTasks[i].toFloor = toFloor;
        s->guideTasks[i].count = count;
        s->guideTasks[i].state = state;
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "END_RESOURCES") != 0) {
        STORAGE_REJECT("resources.txt line %d: expected END_RESOURCES", lineNo);
    }
    if (!storage_check_eof(fp, err, errCap)) {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Full semantic validation of a parsed snapshot                       */
/* ------------------------------------------------------------------ */

static int storage_direction_to(int fromFloor, int toFloor)
{
    if (toFloor > fromFloor) {
        return ELEVATOR_DIR_UP;
    }
    if (toFloor < fromFloor) {
        return ELEVATOR_DIR_DOWN;
    }
    return ELEVATOR_DIR_IDLE;
}

static int storage_validate_snapshot(const StorageSnapshot *s,
                                     char *err, size_t errCap)
{
    int w;
    int i;
    int doneCount[WINDOW_COUNT];
    int servingCount[WINDOW_COUNT];
    int runningCount = 0;
    int waitingCount = 0;
    const GuideTask *runningTask = 0;
    const Elevator *e = &s->elevator;

    for (w = 0; w < WINDOW_COUNT; ++w) {
        doneCount[w] = 0;
        servingCount[w] = 0;
    }

    if (s->nowTick < 0 || s->nowTick > STORAGE_MAX_TICK) {
        STORAGE_REJECT("validation: nowTick out of range");
    }
    if (s->dayClosed != 0 && s->dayClosed != 1) {
        STORAGE_REJECT("validation: dayClosed must be 0 or 1");
    }
    if (s->dayClosed == 0 && s->nowTick % TICKS_PER_MINUTE != 0) {
        STORAGE_REJECT("validation: an open day must be on a whole minute");
    }
    if (s->dayClosed == 1 && s->nowTick < ENTRY_CLOSE_TICK) {
        STORAGE_REJECT("validation: closed before 18:00");
    }
    if (s->requestCount < 0 || s->requestCount > MAX_REQUESTS) {
        STORAGE_REJECT("validation: requestCount out of range");
    }
    if (s->nextRequestId != s->requestCount + 1) {
        STORAGE_REJECT("validation: nextRequestId does not match stored requests");
    }
    if (s->guideTaskCount < 0 || s->guideTaskCount > MAX_GUIDE_TASKS) {
        STORAGE_REJECT("validation: guideTaskCount out of range");
    }
    if (s->nextGuideTaskId != s->guideTaskCount + 1) {
        STORAGE_REJECT("validation: nextGuideTaskId does not match stored guide tasks");
    }

    /* Window fields before checking request/window references. */
    for (w = 0; w < WINDOW_COUNT; ++w) {
        const ServiceWindow *win = &s->windows[w];
        long long counted;

        if (win->status < WINDOW_IDLE || win->status > WINDOW_MAINTENANCE) {
            STORAGE_REJECT("validation: window W%d has an invalid status", w + 1);
        }
        if (win->pausePending != 0 && win->pausePending != 1) {
            STORAGE_REJECT("validation: window W%d has an invalid pausePending", w + 1);
        }
        if (win->status != WINDOW_SERVING && win->pausePending != 0) {
            STORAGE_REJECT("validation: window W%d has a pending pause while not serving", w + 1);
        }
        if (win->status == WINDOW_SERVING) {
            if (win->currentRequestId < 1 || win->currentRequestId > s->requestCount) {
                STORAGE_REJECT("validation: window W%d is SERVING without a valid current request", w + 1);
            }
        } else if (win->currentRequestId != -1) {
            STORAGE_REJECT("validation: window W%d is not SERVING but has a current request", w + 1);
        }
        if (win->completedCount < 0 || win->busyTicks < 0 ||
            win->pausedTicks < 0 || win->maintTicks < 0) {
            STORAGE_REJECT("validation: window W%d has a negative counter", w + 1);
        }
        if ((long long)win->busyTicks > s->nowTick ||
            (long long)win->pausedTicks > s->nowTick ||
            (long long)win->maintTicks > s->nowTick) {
            STORAGE_REJECT("validation: window W%d accounting exceeds nowTick", w + 1);
        }
        counted = (long long)win->busyTicks + win->pausedTicks + win->maintTicks;
        if (counted > s->nowTick) {
            STORAGE_REJECT("validation: window W%d accounted more ticks than elapsed", w + 1);
        }
    }

    /* Request records and their state-specific invariants. */
    for (i = 0; i < s->requestCount; ++i) {
        const Request *r = &s->requests[i];

        if (r->id != i + 1) {
            STORAGE_REJECT("validation: request ids must be 1..%d in order", s->requestCount);
        }
        if (r->type < 0 || r->type >= REQ_TYPE_COUNT) {
            STORAGE_REJECT("validation: request #%d has an invalid type", r->id);
        }
        if (r->urgency < 1 || r->urgency > MAX_URGENCY) {
            STORAGE_REJECT("validation: request #%d has an invalid urgency", r->id);
        }
        if (r->durationTick != req_service_ticks(r->type)) {
            STORAGE_REJECT("validation: request #%d has a duration that does not match its type", r->id);
        }
        if (r->arrivalTick < 0 || r->arrivalTick > ENTRY_CLOSE_TICK ||
            r->arrivalTick % TICKS_PER_MINUTE != 0) {
            STORAGE_REJECT("validation: request #%d has an invalid arrivalTick", r->id);
        }
        if (r->windowId < -1 || r->windowId >= WINDOW_COUNT) {
            STORAGE_REJECT("validation: request #%d has an invalid windowId", r->id);
        }

        if (r->state == REQ_STATE_SCHEDULED) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a SCHEDULED request");
            }
            if (r->arrivalTick <= s->nowTick) {
                STORAGE_REJECT("validation: request #%d is SCHEDULED but not in the future", r->id);
            }
            if (r->windowId != -1 || r->serviceStartTick != -1 || r->finishTick != -1) {
                STORAGE_REJECT("validation: request #%d has fields inconsistent with SCHEDULED", r->id);
            }
        } else if (r->state == REQ_STATE_WAITING) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a WAITING request");
            }
            if (r->arrivalTick > s->nowTick) {
                STORAGE_REJECT("validation: request #%d is WAITING before its arrival", r->id);
            }
            if (s->nowTick - r->arrivalTick >= WAIT_TIMEOUT_TICKS) {
                STORAGE_REJECT("validation: request #%d is WAITING past the timeout", r->id);
            }
            if (r->serviceStartTick != -1 || r->finishTick != -1) {
                STORAGE_REJECT("validation: request #%d has start/finish fields while WAITING", r->id);
            }
            if (r->windowId >= 0) {
                const ServiceWindow *win = &s->windows[r->windowId];
                if (!req_window_can_serve(r->type, r->windowId)) {
                    STORAGE_REJECT("validation: request #%d is assigned to a window without the skill", r->id);
                }
                if ((win->status != WINDOW_IDLE && win->status != WINDOW_SERVING) ||
                    win->pausePending != 0) {
                    STORAGE_REJECT("validation: request #%d is assigned to an unavailable window", r->id);
                }
            }
        } else if (r->state == REQ_STATE_SERVING) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a SERVING request");
            }
            if (r->windowId < 0 || !req_window_can_serve(r->type, r->windowId)) {
                STORAGE_REJECT("validation: request #%d is SERVING on an invalid window", r->id);
            }
            if (r->serviceStartTick < r->arrivalTick || r->serviceStartTick > s->nowTick) {
                STORAGE_REJECT("validation: request #%d has an invalid serviceStartTick", r->id);
            }
            if (r->finishTick != r->serviceStartTick + r->durationTick) {
                STORAGE_REJECT("validation: request #%d has an invalid finishTick", r->id);
            }
            if (s->nowTick >= r->finishTick) {
                STORAGE_REJECT("validation: request #%d is SERVING after its finishTick", r->id);
            }
            if (s->windows[r->windowId].status != WINDOW_SERVING ||
                s->windows[r->windowId].currentRequestId != r->id) {
                STORAGE_REJECT("validation: request #%d does not match its window's current request", r->id);
            }
            servingCount[r->windowId]++;
        } else if (r->state == REQ_STATE_DONE) {
            if (r->windowId < 0 || !req_window_can_serve(r->type, r->windowId)) {
                STORAGE_REJECT("validation: DONE request #%d has an invalid window", r->id);
            }
            if (r->serviceStartTick < r->arrivalTick) {
                STORAGE_REJECT("validation: DONE request #%d started before its arrival", r->id);
            }
            if (r->finishTick != r->serviceStartTick + r->durationTick) {
                STORAGE_REJECT("validation: DONE request #%d has an invalid finishTick", r->id);
            }
            if (r->finishTick > s->nowTick) {
                STORAGE_REJECT("validation: DONE request #%d finishes in the future", r->id);
            }
            doneCount[r->windowId]++;
        } else if (r->state == REQ_STATE_TIMEOUT) {
            if (r->arrivalTick > s->nowTick ||
                s->nowTick - r->arrivalTick < WAIT_TIMEOUT_TICKS) {
                STORAGE_REJECT("validation: TIMEOUT request #%d has not waited long enough", r->id);
            }
            if (r->windowId != -1 || r->serviceStartTick != -1 || r->finishTick != -1) {
                STORAGE_REJECT("validation: request #%d has fields inconsistent with TIMEOUT", r->id);
            }
        } else {
            STORAGE_REJECT("validation: request #%d has an invalid state", r->id);
        }
    }

    for (w = 0; w < WINDOW_COUNT; ++w) {
        const ServiceWindow *win = &s->windows[w];

        if (win->status == WINDOW_SERVING) {
            if (servingCount[w] != 1) {
                STORAGE_REJECT("validation: window W%d must have exactly one SERVING request", w + 1);
            }
        } else if (servingCount[w] != 0) {
            STORAGE_REJECT("validation: window W%d is not SERVING but has a SERVING request", w + 1);
        }
        if (win->completedCount != doneCount[w]) {
            STORAGE_REJECT("validation: window W%d completedCount does not match DONE requests", w + 1);
        }
    }

    /* Guide tasks. */
    for (i = 0; i < s->guideTaskCount; ++i) {
        const GuideTask *task = &s->guideTasks[i];

        if (task->id != i + 1) {
            STORAGE_REJECT("validation: guide task ids must be 1..%d in order", s->guideTaskCount);
        }
        if (task->fromFloor < 1 || task->fromFloor > FLOOR_COUNT ||
            task->toFloor < 1 || task->toFloor > FLOOR_COUNT ||
            task->fromFloor == task->toFloor) {
            STORAGE_REJECT("validation: guide task #%d has invalid floors", task->id);
        }
        if (task->count < 1 || task->count > ELEVATOR_CAPACITY) {
            STORAGE_REJECT("validation: guide task #%d has an invalid count", task->id);
        }
        if (task->state < GUIDE_TASK_WAITING || task->state > GUIDE_TASK_DONE) {
            STORAGE_REJECT("validation: guide task #%d has an invalid state", task->id);
        }
        if (task->state == GUIDE_TASK_WAITING) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a WAITING guide task");
            }
            waitingCount++;
        } else if (task->state == GUIDE_TASK_RUNNING) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a RUNNING guide task");
            }
            runningCount++;
            runningTask = task;
        }
    }
    if (runningCount > 1) {
        STORAGE_REJECT("validation: more than one guide task is RUNNING");
    }

    /* Elevator fields and their relationship with guide tasks. */
    if (e->capacity != ELEVATOR_CAPACITY) {
        STORAGE_REJECT("validation: elevator capacity must be %d", ELEVATOR_CAPACITY);
    }
    if (e->floor < 1 || e->floor > FLOOR_COUNT ||
        e->targetFloor < 1 || e->targetFloor > FLOOR_COUNT) {
        STORAGE_REJECT("validation: elevator floor out of range");
    }
    if (e->direction < ELEVATOR_DIR_IDLE || e->direction > ELEVATOR_DIR_DOWN) {
        STORAGE_REJECT("validation: invalid elevator direction");
    }
    if (e->status < ELEVATOR_IDLE || e->status > ELEVATOR_MAINTENANCE) {
        STORAGE_REJECT("validation: invalid elevator status");
    }
    if (e->occupancy < 0 || e->occupancy > e->capacity) {
        STORAGE_REJECT("validation: elevator occupancy out of range");
    }
    if (e->emptyRunCount < 0 || e->overloadCount < 0) {
        STORAGE_REJECT("validation: negative elevator counter");
    }

    if (e->status == ELEVATOR_IDLE) {
        if (runningCount != 0 || e->occupancy != 0 ||
            e->targetFloor != e->floor || e->direction != ELEVATOR_DIR_IDLE) {
            STORAGE_REJECT("validation: IDLE elevator is inconsistent with its tasks or fields");
        }
    } else if (e->status == ELEVATOR_MAINTENANCE) {
        if (runningCount != 0 || waitingCount != 0 || e->occupancy != 0 ||
            e->targetFloor != e->floor || e->direction != ELEVATOR_DIR_IDLE) {
            STORAGE_REJECT("validation: MAINTENANCE elevator has tasks or invalid fields");
        }
    } else if (e->status == ELEVATOR_MOVING_EMPTY) {
        if (runningCount != 1 || runningTask == 0 || e->occupancy != 0 ||
            e->targetFloor == e->floor ||
            e->direction != storage_direction_to(e->floor, e->targetFloor) ||
            runningTask->fromFloor != e->targetFloor) {
            STORAGE_REJECT("validation: MOVING_EMPTY elevator is inconsistent with its RUNNING task");
        }
    } else if (e->status == ELEVATOR_MOVING_LOADED) {
        if (runningCount != 1 || runningTask == 0 ||
            e->occupancy != runningTask->count ||
            e->targetFloor != runningTask->toFloor ||
            e->targetFloor == e->floor ||
            e->direction != storage_direction_to(e->floor, e->targetFloor)) {
            STORAGE_REJECT("validation: MOVING_LOADED elevator is inconsistent with its RUNNING task");
        }
    }

    /* The day closes automatically at the end of any tick at/after 18:00
     * once both kinds of work are empty. A snapshot is only saved after a
     * command (or an interrupted time advance), so an open day at/after
     * 18:00 with nothing left to do cannot be a valid program state. */
    if (s->dayClosed == 0 && s->nowTick >= ENTRY_CLOSE_TICK) {
        int unfinished = 0;

        for (i = 0; i < s->requestCount; ++i) {
            int state = s->requests[i].state;
            if (state == REQ_STATE_SCHEDULED || state == REQ_STATE_WAITING ||
                state == REQ_STATE_SERVING) {
                unfinished = 1;
                break;
            }
        }
        if (!unfinished) {
            for (i = 0; i < s->guideTaskCount; ++i) {
                int state = s->guideTasks[i].state;
                if (state == GUIDE_TASK_WAITING || state == GUIDE_TASK_RUNNING) {
                    unfinished = 1;
                    break;
                }
            }
        }
        if (!unfinished) {
            STORAGE_REJECT("validation: an open day at/after 18:00 has no unfinished work");
        }
    }

    return 1;
}

/* ------------------------------------------------------------------ */
/* Load / commit                                                       */
/* ------------------------------------------------------------------ */

static void storage_commit(const StorageSnapshot *s)
{
    int i;

    nowTick = s->nowTick;
    dayClosed = s->dayClosed;
    nextRequestId = s->nextRequestId;
    nextGuideTaskId = s->nextGuideTaskId;
    requestCount = s->requestCount;
    guideTaskCount = s->guideTaskCount;
    memset(requests, 0, sizeof(requests));
    for (i = 0; i < s->requestCount; ++i) {
        requests[i] = s->requests[i];
    }
    memcpy(windows, s->windows, sizeof(windows));
    elevator = s->elevator;
    memset(guideTasks, 0, sizeof(guideTasks));
    for (i = 0; i < s->guideTaskCount; ++i) {
        guideTasks[i] = s->guideTasks[i];
    }
}

static int storage_load_internal(int allowNewDay)
{
    char root[STORAGE_PATH_MAX];
    char requestsPath[STORAGE_PATH_MAX];
    char resourcesPath[STORAGE_PATH_MAX];
    char error[STORAGE_ERROR_MAX];
    FILE *requestsFile = 0;
    FILE *resourcesFile = 0;
    int missingRequests = 0;
    int missingResources = 0;
    int savedErrno;
    int result = -1;

    error[0] = '\0';
    if (!storage_resolve_root(root, sizeof(root))) {
        return -1;
    }
    if (!storage_join_path(requestsPath, sizeof(requestsPath), root, REQ_FILE) ||
        !storage_join_path(resourcesPath, sizeof(resourcesPath), root, RES_FILE)) {
        fprintf(stderr, "Load failed: data file path is too long.\n");
        return -1;
    }

    errno = 0;
    requestsFile = fopen(requestsPath, "r");
    if (requestsFile == 0) {
        savedErrno = errno;
        if (savedErrno == ENOENT) {
            missingRequests = 1;
        } else {
            fprintf(stderr, "Load failed: cannot open %s: %s\n",
                    requestsPath, strerror(savedErrno));
            return -1;
        }
    }
    errno = 0;
    resourcesFile = fopen(resourcesPath, "r");
    if (resourcesFile == 0) {
        savedErrno = errno;
        if (savedErrno == ENOENT) {
            missingResources = 1;
        } else {
            fprintf(stderr, "Load failed: cannot open %s: %s\n",
                    resourcesPath, strerror(savedErrno));
            result = -1;
            goto cleanup;
        }
    }

    if (missingRequests && missingResources) {
        if (requestsFile != 0) { fclose(requestsFile); requestsFile = 0; }
        if (resourcesFile != 0) { fclose(resourcesFile); resourcesFile = 0; }
        if (allowNewDay) {
            state_reset();
            log_event("NEW_DAY nowTick=%d", nowTick);
            return 1;
        }
        fprintf(stderr, "Load failed: both snapshot files are missing.\n");
        return -1;
    }
    if (missingRequests || missingResources) {
        fprintf(stderr, "Load failed: snapshot pair is incomplete (%s is missing).\n",
                missingRequests ? requestsPath : resourcesPath);
        result = -1;
        goto cleanup;
    }

    memset(&storage_scratch, 0, sizeof(storage_scratch));
    if (!storage_parse_requests(requestsFile, &storage_scratch, error, sizeof(error))) {
        fprintf(stderr, "Load failed: %s\n", error);
        result = -1;
        goto cleanup;
    }
    if (!storage_parse_resources(resourcesFile, &storage_scratch, error, sizeof(error))) {
        fprintf(stderr, "Load failed: %s\n", error);
        result = -1;
        goto cleanup;
    }
    if (!storage_validate_snapshot(&storage_scratch, error, sizeof(error))) {
        fprintf(stderr, "Load failed: %s\n", error);
        result = -1;
        goto cleanup;
    }

    storage_commit(&storage_scratch);
    log_event("LOAD_OK nowTick=%d dayClosed=%d requests=%d guideTasks=%d",
              nowTick, dayClosed, requestCount, guideTaskCount);
    result = 0;

cleanup:
    if (requestsFile != 0) {
        fclose(requestsFile);
    }
    if (resourcesFile != 0) {
        fclose(resourcesFile);
    }
    return result;
}

int storage_load(void)
{
    return storage_load_internal(1);
}

/* ------------------------------------------------------------------ */
/* Save                                                                */
/* ------------------------------------------------------------------ */

static int storage_write_requests(const char *path)
{
    FILE *fp = fopen(path, "w");
    int ok = 1;
    int i;

    if (fp == 0) {
        fprintf(stderr, "Storage error: cannot open %s for writing: %s\n",
                path, strerror(errno));
        return -1;
    }
    if (fprintf(fp, "CIVIC_REQUESTS 1\ncount %d\n", requestCount) < 0) {
        ok = 0;
    }
    for (i = 0; i < requestCount; ++i) {
        const Request *r = &requests[i];
        if (fprintf(fp, "request %d %d %d %d %d %d %d %d %d\n",
                    r->id, r->type, r->arrivalTick, r->urgency,
                    r->durationTick, r->state, r->windowId,
                    r->serviceStartTick, r->finishTick) < 0) {
            ok = 0;
        }
    }
    if (fprintf(fp, "END_REQUESTS\n") < 0) {
        ok = 0;
    }
    if (fflush(fp) != 0) {
        ok = 0;
    }
    if (fclose(fp) != 0) {
        ok = 0;
    }
    if (!ok) {
        fprintf(stderr, "Storage error: failed to write %s.\n", path);
        return -1;
    }
    return 0;
}

static int storage_write_resources(const char *path)
{
    FILE *fp = fopen(path, "w");
    int ok = 1;
    int i;

    if (fp == 0) {
        fprintf(stderr, "Storage error: cannot open %s for writing: %s\n",
                path, strerror(errno));
        return -1;
    }
    if (fprintf(fp, "CIVIC_RESOURCES 1\n") < 0 ||
        fprintf(fp, "nowTick %d\n", nowTick) < 0 ||
        fprintf(fp, "dayClosed %d\n", dayClosed) < 0 ||
        fprintf(fp, "nextRequestId %d\n", nextRequestId) < 0 ||
        fprintf(fp, "nextGuideTaskId %d\n", nextGuideTaskId) < 0 ||
        fprintf(fp, "windows %d\n", WINDOW_COUNT) < 0) {
        ok = 0;
    }
    for (i = 0; i < WINDOW_COUNT; ++i) {
        const ServiceWindow *win = &windows[i];
        if (fprintf(fp, "window %d %d %d %d %d %d %d %d\n",
                    i, win->status, win->pausePending, win->currentRequestId,
                    win->completedCount, win->busyTicks, win->pausedTicks,
                    win->maintTicks) < 0) {
            ok = 0;
        }
    }
    if (fprintf(fp, "elevator %d %d %d %d %d %d %d %d\n",
                elevator.floor, elevator.targetFloor, elevator.direction,
                elevator.occupancy, elevator.status, elevator.capacity,
                elevator.emptyRunCount, elevator.overloadCount) < 0) {
        ok = 0;
    }
    if (fprintf(fp, "guideCount %d\n", guideTaskCount) < 0) {
        ok = 0;
    }
    for (i = 0; i < guideTaskCount; ++i) {
        const GuideTask *task = &guideTasks[i];
        if (fprintf(fp, "guide %d %d %d %d %d\n",
                    task->id, task->fromFloor, task->toFloor,
                    task->count, task->state) < 0) {
            ok = 0;
        }
    }
    if (fprintf(fp, "END_RESOURCES\n") < 0) {
        ok = 0;
    }
    if (fflush(fp) != 0) {
        ok = 0;
    }
    if (fclose(fp) != 0) {
        ok = 0;
    }
    if (!ok) {
        fprintf(stderr, "Storage error: failed to write %s.\n", path);
        return -1;
    }
    return 0;
}

int storage_save(void)
{
    char root[STORAGE_PATH_MAX];
    char requestsPath[STORAGE_PATH_MAX];
    char resourcesPath[STORAGE_PATH_MAX];

    if (!storage_resolve_root(root, sizeof(root))) {
        return -1;
    }
    if (!storage_join_path(requestsPath, sizeof(requestsPath), root, REQ_FILE) ||
        !storage_join_path(resourcesPath, sizeof(resourcesPath), root, RES_FILE)) {
        fprintf(stderr, "Storage error: data file path is too long.\n");
        return -1;
    }
    if (storage_write_requests(requestsPath) != 0) {
        return -1;
    }
    if (storage_write_resources(resourcesPath) != 0) {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Append-only run log                                                 */
/* ------------------------------------------------------------------ */

void log_event(const char *fmt, ...)
{
    char message[STORAGE_LINE_MAX];
    char logPath[STORAGE_PATH_MAX];
    char clockText[16];
    char root[STORAGE_PATH_MAX];
    va_list ap;
    FILE *fp;

    if (fmt == 0) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    if (!storage_resolve_root(root, sizeof(root))) {
        return;
    }
    if (!storage_join_path(logPath, sizeof(logPath), root, LOG_FILE)) {
        fprintf(stderr, "Log error: run.log path is too long.\n");
        return;
    }
    fp = fopen(logPath, "a");
    if (fp == 0) {
        fprintf(stderr, "Log error: cannot open %s: %s\n",
                logPath, strerror(errno));
        return;
    }
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    if (fprintf(fp, "[%s] %s\n", clockText, message) < 0 || fflush(fp) != 0) {
        fprintf(stderr, "Log error: failed to write %s.\n", logPath);
    }
    if (fclose(fp) != 0) {
        fprintf(stderr, "Log error: failed to close %s.\n", logPath);
    }
}

static void storage_show_log_tail(int maxLines)
{
    char root[STORAGE_PATH_MAX];
    char logPath[STORAGE_PATH_MAX];
    char line[STORAGE_LINE_MAX];
    char kept[20][STORAGE_LINE_MAX];
    int next = 0;
    int total = 0;
    int show;
    int start;
    int i;
    FILE *fp;

    if (maxLines <= 0) {
        printf("No log lines requested.\n");
        return;
    }
    if (maxLines > 20) {
        maxLines = 20;
    }
    if (!storage_resolve_root(root, sizeof(root)) ||
        !storage_join_path(logPath, sizeof(logPath), root, LOG_FILE)) {
        printf("Cannot locate data/run.log.\n");
        return;
    }
    fp = fopen(logPath, "r");
    if (fp == 0) {
        if (errno == ENOENT) {
            printf("data/run.log does not exist yet.\n");
        } else {
            printf("Cannot open data/run.log: %s\n", strerror(errno));
        }
        return;
    }
    while (fgets(line, sizeof(line), fp) != 0) {
        size_t length = strlen(line);

        while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) {
            line[--length] = '\0';
        }
        snprintf(kept[next], sizeof(kept[next]), "%s", line);
        next = (next + 1) % 20;
        total++;
    }
    if (ferror(fp)) {
        printf("Error while reading data/run.log.\n");
    }
    fclose(fp);
    if (total == 0) {
        printf("data/run.log is empty.\n");
        return;
    }
    show = total < maxLines ? total : maxLines;
    /* "next" points at the oldest slot after wrapping, so the last
     * "show" entries always start "show" slots before it (mod 20).
     * This also works before the ring has filled (total < 20). */
    start = (next - show + 20) % 20;
    printf("--- Last %d line(s) of data/run.log ---\n", show);
    for (i = 0; i < show; ++i) {
        printf("%s\n", kept[(start + i) % 20]);
    }
}

void storage_menu(void)
{
    for (;;) {
        int choice;

        printf("\n--- Data management ---\n");
        printf("1. Save snapshots (requests.txt and resources.txt)\n");
        printf("2. Reload snapshots from data/\n");
        printf("3. View the last 20 lines of data/run.log\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 3, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 1) {
            if (storage_save() == 0) {
                printf("Snapshots saved to data/.\n");
            } else {
                printf("Error: snapshot save failed; the in-memory state is unchanged.\n");
            }
        } else if (choice == 2) {
            if (dayClosed) {
                printf("Reload is not allowed after the day is closed.\n");
                continue;
            }
            if (storage_load_internal(0) == 0) {
                printf("Snapshots reloaded; the in-memory state was replaced.\n");
            } else {
                printf("Reload failed; the in-memory state is unchanged.\n");
            }
        } else if (choice == 3) {
            storage_show_log_tail(20);
        }
    }
}
