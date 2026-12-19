#ifndef BANK_H
#define BANK_H

/*
 * Civic Service Center - multi-resource scheduling and audit simulator.
 * Shared interface header (owner: Member A).
 *
 * Coding rules:
 *   - Keep the public interface in this file; do not define variables here.
 *   - All times are ticks (1 tick = 5 seconds, 08:00 = tick 0).
 *   - Members: A = state/request/ui/sim/main, B = window/schedule/audit,
 *              C = elevator/storage.
 *   - All modules are implemented; command-level helpers allow menus and
 *     tests to reuse the same transition rules.
 */

/* ------------------------------------------------------------------ */
/* Time base, limits and immutable rule constants                      */
/* ------------------------------------------------------------------ */
#define SECONDS_PER_TICK        5
#define TICKS_PER_MINUTE        12
#define TICKS_PER_HOUR          720
#define OPEN_TIME_TICK          0
#define OPEN_TIME_SECONDS       (8 * 60 * 60)
#define ENTRY_CLOSE_TICK        7200   /* 18:00, no new entries from here */
#define WAIT_TIMEOUT_TICKS      360    /* 30 minutes */
#define AGING_INTERVAL_TICKS    120    /* 10 minutes per effective level */
#define MAX_URGENCY             3

#define MAX_REQUESTS            500
#define MAX_GUIDE_TASKS         500
#define WINDOW_COUNT            4
#define FLOOR_COUNT             5
#define ELEVATOR_CAPACITY       8

#define SERVICE_TICKS_SOCIAL    72     /* 6 minutes  */
#define SERVICE_TICKS_MEDICAL   96     /* 8 minutes  */
#define SERVICE_TICKS_HOUSEHOLD 144    /* 12 minutes */
#define SERVICE_TICKS_ENTERPRISE 180   /* 15 minutes */

/* Return codes of request-related functions.                            */
#define REQ_ERR_INPUT           (-1)   /* bad type/urgency/arrival tick */
#define REQ_ERR_CLOSED          (-2)   /* day closed or nowTick >= 18:00 */
#define REQ_ERR_TIME            (-3)   /* arrivalTick < nowTick or > 18:00 */
#define REQ_ERR_FULL            (-4)   /* request table is full */

/* Guide-task entry results: a new task id (> 0) on success, or one of
 * the negative codes below. Checked in this order: closed/18:00, input,
 * overload, maintenance, table full. */
#define GUIDE_ERR_CLOSED        (-1)
#define GUIDE_ERR_INPUT         (-2)
#define GUIDE_ERR_OVERLOAD      (-3)
#define GUIDE_ERR_MAINTENANCE   (-4)
#define GUIDE_ERR_FULL          (-5)

/* ------------------------------------------------------------------ */
/* Enumerations                                                        */
/* ------------------------------------------------------------------ */
typedef enum {
    REQ_TYPE_SOCIAL = 0,
    REQ_TYPE_MEDICAL = 1,
    REQ_TYPE_HOUSEHOLD = 2,
    REQ_TYPE_ENTERPRISE = 3,
    REQ_TYPE_COUNT = 4
} RequestType;

typedef enum {
    REQ_STATE_SCHEDULED = 0,
    REQ_STATE_WAITING = 1,
    REQ_STATE_SERVING = 2,
    REQ_STATE_DONE = 3,
    REQ_STATE_TIMEOUT = 4
} RequestState;

typedef enum {
    WINDOW_IDLE = 0,
    WINDOW_SERVING = 1,
    WINDOW_PAUSED = 2,
    WINDOW_MAINTENANCE = 3
} WindowStatus;

typedef enum {
    GUIDE_TASK_WAITING = 0,
    GUIDE_TASK_RUNNING = 1,
    GUIDE_TASK_DONE = 2
} GuideTaskState;

typedef enum {
    ELEVATOR_DIR_IDLE = 0,
    ELEVATOR_DIR_UP = 1,
    ELEVATOR_DIR_DOWN = 2
} ElevatorDirection;

typedef enum {
    ELEVATOR_IDLE = 0,
    ELEVATOR_MOVING_EMPTY = 1,
    ELEVATOR_MOVING_LOADED = 2,
    ELEVATOR_MAINTENANCE = 3
} ElevatorStatus;

/* ------------------------------------------------------------------ */
/* Shared data structures (fields follow frozen rule v1.1)             */
/* ------------------------------------------------------------------ */
typedef struct {
    int id;
    int type;             /* RequestType */
    int arrivalTick;
    int urgency;          /* 1..3, original value; aging never changes it */
    int durationTick;
    int state;            /* RequestState */
    int windowId;         /* 0..3 = W1..W4, -1 = not assigned */
    int serviceStartTick; /* -1 until service starts */
    int finishTick;       /* -1 until service finishes */
} Request;

typedef struct {
    int status;           /* WindowStatus */
    int pausePending;     /* 0/1, only meaningful while SERVING */
    int currentRequestId; /* -1 when no request is being served */
    int completedCount;
    int busyTicks;
    int pausedTicks;
    int maintTicks;
} ServiceWindow;

typedef struct {
    int id;
    int fromFloor;        /* 1..5 */
    int toFloor;          /* 1..5, different from fromFloor */
    int count;            /* 1..ELEVATOR_CAPACITY */
    int state;            /* GuideTaskState */
} GuideTask;

typedef struct {
    int floor;            /* 1..5 */
    int targetFloor;      /* 1..5 */
    int direction;        /* ElevatorDirection */
    int occupancy;        /* 0..ELEVATOR_CAPACITY */
    int status;           /* ElevatorStatus */
    int capacity;         /* ELEVATOR_CAPACITY */
    int emptyRunCount;
    int overloadCount;
} Elevator;

/* ------------------------------------------------------------------ */
/* Shared global state (defined once in src/state.c)                   */
/* ------------------------------------------------------------------ */
extern int nowTick;
extern int dayClosed;
extern int nextRequestId;
extern int nextGuideTaskId;
extern int requestCount;
extern Request requests[MAX_REQUESTS];
extern ServiceWindow windows[WINDOW_COUNT];
extern Elevator elevator;
extern int guideTaskCount;
extern GuideTask guideTasks[MAX_GUIDE_TASKS];

/* ------------------------------------------------------------------ */
/* A: state management (src/state.c)                                   */
/* ------------------------------------------------------------------ */
/* Restore all shared state to the defaults of a new business day.
 * Does not touch data/run.log. */
void state_reset(void);

/* ------------------------------------------------------------------ */
/* A: request management (src/request.c)                               */
/* ------------------------------------------------------------------ */
/* Read-only lookups used by menus and by the other modules.           */
int req_type_valid(int type);
int req_service_ticks(int type);
int req_window_can_serve(int type, int windowId);
const char *req_type_name(int type);
const char *req_state_name(int state);

/* Return the effective urgency of a request (original urgency plus
 * +1 per full AGING_INTERVAL_TICKS waited, capped at MAX_URGENCY), or
 * -1 if the request does not exist. Never modifies the stored value. */
int req_effective_urgency(int id);

/* Compare two request ids for taking the next job from one window's
 * WAITING queue. Returns 1 if a precedes b, 0 otherwise (including
 * invalid ids). Order: effective urgency desc, arrivalTick asc, id asc. */
int req_precedes(int aId, int bId);

/* Validate and add a request. Returns the new id (> 0) on success or a
 * negative REQ_ERR_* code. Failed calls do not change any state, do not
 * consume an id and are logged. A successful call logs the event; the
 * caller must then call schedule_dispatch() and storage_save(). */
int req_add(int type, int arrivalTick, int urgency);

/* Tick steps owned by A. Each is called by sim.c once per tick.         */
void req_release_due(void);
void req_timeout_waiting(void);

/* Console helpers: print the request table / run the request menu.     */
void req_list(void);
void req_menu(void);

/* ------------------------------------------------------------------ */
/* A: simulation time and main menu support (src/sim.c)                */
/* ------------------------------------------------------------------ */
/* Advance whole minutes through the fixed tick order. Returns the
 * number of ticks actually advanced. Stops immediately when the day
 * closes; returns 0 if minutes <= 0, the day is closed, or nowTick is
 * not on a whole-minute boundary. Logs TIME_ADVANCE (and DAY_CLOSED).
 * Does not save snapshots; sim_menu() saves once after the command. */
int sim_advance_minutes(int minutes);
void sim_menu(void);

/* ------------------------------------------------------------------ */
/* A: console input/output helpers (src/ui.c)                          */
/* ------------------------------------------------------------------ */
/* Read one trimmed line. Return 1 on success, 0 on EOF/read error or
 * when the line is too long (an error is printed in the latter case). */
int ui_input_line(const char *prompt, char *buffer, int size);
/* Read one integer. Return 1 on success, 0 on bad input or EOF.        */
int ui_input_int(const char *prompt, int *value);
/* Repeat until an integer in [low, high] is entered. Return 1 on
 * success, 0 on EOF.                                                   */
int ui_input_range(const char *prompt, int low, int high, int *value);
/* Repeat until a legal HH:MM (00:00..23:59) is entered; convert it to
 * its tick (08:00 = 0). Return 1 on success, 0 on EOF.                 */
int ui_input_time(const char *prompt, int *tickOut);
/* Format a tick as HH:MM:SS (08:00 + tick*5s). buffer != NULL.        */
void ui_format_clock(int tick, char *buffer, int size);

/* ------------------------------------------------------------------ */
/* B: window management (window.c), scheduling (schedule.c), audit     */
/* (audit.c). Owner: Member B.                                         */
/* ------------------------------------------------------------------ */
/* Called by sim.c at the start of each tick: account the last 5 seconds
 * against the current window state. No dispatch, no save. */
void window_account_tick(void);
/* Called by sim.c after time advances: complete SERVING requests whose
 * finishTick == nowTick and update windows. No dispatch, no save. */
void window_complete_services(void);
/* Interactive window management menu: queries, pause/resume (including
 * cancelling a pending pause) and maintenance start/end. Legal commands
 * log, update state, dispatch through schedule_dispatch() where needed,
 * and are saved once by the menu after a successful command. */
void window_menu(void);
/* Assign waiting requests and start service on IDLE windows. Called by
 * sim.c each tick, after session changes, and after successful request
 * entry. Does not save a snapshot. */
void schedule_dispatch(void);

/* Command-level window actions used by window_menu and tests. Each
 * returns 1 when the transition is legal and 0 when rejected. A
 * successful action logs the change, releases waiting assignments where
 * needed and calls schedule_dispatch(); it does NOT save snapshots. The
 * menu calls storage_save() once after a successful action. */
int window_pause(int windowId);
int window_resume(int windowId);
int window_start_maintenance(int windowId);
int window_end_maintenance(int windowId);
/* Read-only audit report: required metrics, auxiliary statistics and
 * per-business-type DONE/TIMEOUT/average waiting. No snapshot save. */
void audit_menu(void);

/* Audit summary computed only in audit.c. Negative double values mean
 * that no DONE sample exists (waiting metrics) or that the denominator
 * is zero (utilization); print them as N/A. Utilization values are
 * percentages (0..100). The report and tests both use this function. */
typedef struct {
    int requestDoneCount;
    int requestTimeoutCount;
    int requestUnfinishedCount;
    int requestWaitingCount;
    double averageWaitMinutes;
    double longestWaitMinutes;
    int windowAvailableTicks[WINDOW_COUNT];
    double windowUtilization[WINDOW_COUNT];
    double totalUtilization;
    int windowBusyTicks[WINDOW_COUNT];
    int windowPausedTicks[WINDOW_COUNT];
    int windowMaintTicks[WINDOW_COUNT];
    int guideWaitingCount;
    int guideRunningCount;
    int guideDoneCount;
    int elevatorEmptyRunCount;
    int elevatorOverloadCount;
    int typeDoneCount[REQ_TYPE_COUNT];
    int typeTimeoutCount[REQ_TYPE_COUNT];
    double typeAverageWaitMinutes[REQ_TYPE_COUNT];
} AuditSummary;
void audit_build_summary(AuditSummary *out);

/* ------------------------------------------------------------------ */
/* C: elevator guidance (elevator.c) and persistence (storage.c).      */
/* Owner: Member C.                                                    */
/* ------------------------------------------------------------------ */
/* Advance the elevator by one tick (at most one floor), no save.       */
void elevator_tick(void);
/* Interactive elevator guidance menu: task entry, maintenance and state
 * display. Successful commands are saved once by the menu. */
void elevator_menu(void);

/* Command-level elevator actions used by elevator_menu and tests.
 * elevator_add_task returns the new task id (> 0) or GUIDE_ERR_*. The
 * two maintenance helpers return 1 on success and 0 when rejected.
 * Every attempt is logged; snapshots are saved by elevator_menu, not
 * here. These functions do not dispatch window requests. */
int elevator_add_task(int fromFloor, int toFloor, int count);
int elevator_start_maintenance(void);
int elevator_end_maintenance(void);

/* Optional hint for locating the project root when the current working
 * directory is outside the project tree. main() passes argv[0]. */
void storage_set_program_path(const char *programPath);
/* Load both snapshots. Return 0 = loaded successfully (state replaced
 * atomically), 1 = both snapshots absent and state_reset() applied for
 * a new day, -1 = one snapshot missing/corrupt or validation failed
 * (the previous in-memory state is left unchanged; start-up aborts). */
int storage_load(void);
/* Save both snapshots. Return 0 = success, -1 = failure. Must not rely
 * on guessing the working directory. */
int storage_save(void);
/* Data management menu: manual save, reload, log view, etc. Failed
 * reloads keep the current in-memory state. */
void storage_menu(void);
/* Append "[HH:MM:SS] <message>" to data/run.log using the current virtual
 * time. A write failure must be reported but must not crash. Other modules
 * call this for every required business event. */
void log_event(const char *fmt, ...);

#endif /* BANK_H */
