#include "bank.h"
#include <stdio.h>

/* Member C: simplified elevator E1 and guide tasks (rule v1.1 section 4).
 *
 * Only one task is RUNNING at a time. elevator_add_task() validates in
 * the frozen order and never saves by itself; elevator_menu() saves once
 * after a successful command. elevator_tick() moves at most one floor
 * per tick, performs arrival handling, and never saves.
 */

static const char *elevator_status_name(int status)
{
    switch (status) {
    case ELEVATOR_IDLE: return "IDLE";
    case ELEVATOR_MOVING_EMPTY: return "MOVING_EMPTY";
    case ELEVATOR_MOVING_LOADED: return "MOVING_LOADED";
    case ELEVATOR_MAINTENANCE: return "MAINTENANCE";
    default: return "UNKNOWN";
    }
}

static const char *elevator_direction_name(int direction)
{
    switch (direction) {
    case ELEVATOR_DIR_IDLE: return "IDLE";
    case ELEVATOR_DIR_UP: return "UP";
    case ELEVATOR_DIR_DOWN: return "DOWN";
    default: return "UNKNOWN";
    }
}

static const char *guide_state_name(int state)
{
    switch (state) {
    case GUIDE_TASK_WAITING: return "WAITING";
    case GUIDE_TASK_RUNNING: return "RUNNING";
    case GUIDE_TASK_DONE: return "DONE";
    default: return "UNKNOWN";
    }
}

static int direction_to(int fromFloor, int toFloor)
{
    if (toFloor > fromFloor) {
        return ELEVATOR_DIR_UP;
    }
    if (toFloor < fromFloor) {
        return ELEVATOR_DIR_DOWN;
    }
    return ELEVATOR_DIR_IDLE;
}

static GuideTask *find_running_task(void)
{
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_RUNNING) {
            return &guideTasks[i];
        }
    }
    return 0;
}

static int has_pending_task(void)
{
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_WAITING ||
            guideTasks[i].state == GUIDE_TASK_RUNNING) {
            return 1;
        }
    }
    return 0;
}

static const GuideTask *find_earliest_waiting_task(void)
{
    const GuideTask *best = 0;
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        const GuideTask *task = &guideTasks[i];

        if (task->state != GUIDE_TASK_WAITING) {
            continue;
        }
        if (best == 0 || task->id < best->id) {
            best = task;
        }
    }
    return best;
}

/* Start a task when the elevator is IDLE: board if already at the pickup
 * floor, otherwise begin an empty trip. The movement step (if any) is
 * performed by the caller in the same tick. */
static void start_waiting_task(GuideTask *task)
{
    task->state = GUIDE_TASK_RUNNING;
    elevator.occupancy = 0;
    if (elevator.floor == task->fromFloor) {
        elevator.status = ELEVATOR_MOVING_LOADED;
        elevator.occupancy = task->count;
        elevator.targetFloor = task->toFloor;
        elevator.direction = direction_to(elevator.floor, task->toFloor);
        log_event("GUIDE_START id=%d from=%d to=%d count=%d mode=LOADED",
                  task->id, task->fromFloor, task->toFloor, task->count);
        log_event("GUIDE_BOARD id=%d floor=%d count=%d",
                  task->id, elevator.floor, task->count);
    } else {
        elevator.status = ELEVATOR_MOVING_EMPTY;
        elevator.targetFloor = task->fromFloor;
        elevator.direction = direction_to(elevator.floor, task->fromFloor);
        log_event("GUIDE_START id=%d from=%d to=%d count=%d mode=EMPTY",
                  task->id, task->fromFloor, task->toFloor, task->count);
        log_event("GUIDE_EMPTY_START id=%d target=%d",
                  task->id, task->fromFloor);
    }
}

void elevator_tick(void)
{
    const GuideTask *waiting;
    GuideTask *running;

    if (dayClosed) {
        return;
    }
    if (elevator.status == ELEVATOR_MAINTENANCE) {
        return;
    }

    /* Step 2: IDLE with waiting work takes the earliest task. */
    if (elevator.status == ELEVATOR_IDLE) {
        GuideTask *task;

        waiting = find_earliest_waiting_task();
        if (waiting == 0) {
            return;
        }
        task = 0;
        {
            int i;
            for (i = 0; i < guideTaskCount; ++i) {
                if (guideTasks[i].id == waiting->id) {
                    task = &guideTasks[i];
                    break;
                }
            }
        }
        if (task == 0) {
            return;
        }
        start_waiting_task(task);
    }

    /* Step 3: move exactly one floor towards targetFloor. */
    if (elevator.status == ELEVATOR_MOVING_EMPTY ||
        elevator.status == ELEVATOR_MOVING_LOADED) {
        if (elevator.floor < elevator.targetFloor) {
            elevator.floor++;
            elevator.direction = ELEVATOR_DIR_UP;
        } else if (elevator.floor > elevator.targetFloor) {
            elevator.floor--;
            elevator.direction = ELEVATOR_DIR_DOWN;
        }
    }

    /* Step 4: arrival handling. Never move again in the same tick. */
    if (elevator.status == ELEVATOR_MOVING_EMPTY &&
        elevator.floor == elevator.targetFloor) {
        running = find_running_task();
        elevator.emptyRunCount++;
        if (running != 0) {
            log_event("GUIDE_EMPTY_ARRIVE id=%d floor=%d emptyRuns=%d",
                      running->id, elevator.floor, elevator.emptyRunCount);
            elevator.occupancy = running->count;
            elevator.status = ELEVATOR_MOVING_LOADED;
            elevator.targetFloor = running->toFloor;
            elevator.direction = direction_to(elevator.floor, running->toFloor);
            log_event("GUIDE_BOARD id=%d floor=%d count=%d",
                      running->id, elevator.floor, elevator.occupancy);
        } else {
            /* Defensive fallback for an inconsistent in-memory state. */
            elevator.occupancy = 0;
            elevator.status = ELEVATOR_IDLE;
            elevator.targetFloor = elevator.floor;
            elevator.direction = ELEVATOR_DIR_IDLE;
        }
    } else if (elevator.status == ELEVATOR_MOVING_LOADED &&
               elevator.floor == elevator.targetFloor) {
        running = find_running_task();
        elevator.occupancy = 0;
        elevator.status = ELEVATOR_IDLE;
        elevator.targetFloor = elevator.floor;
        elevator.direction = ELEVATOR_DIR_IDLE;
        if (running != 0) {
            running->state = GUIDE_TASK_DONE;
            log_event("GUIDE_DONE id=%d floor=%d",
                      running->id, elevator.floor);
        }
    }
}

int elevator_add_task(int fromFloor, int toFloor, int count)
{
    int i;

    /* 1. Closed or entry cutoff. */
    if (dayClosed || nowTick >= ENTRY_CLOSE_TICK) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=CLOSED",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_CLOSED;
    }
    /* 2. Basic input validity (no overload counter change). */
    if (fromFloor < 1 || fromFloor > FLOOR_COUNT ||
        toFloor < 1 || toFloor > FLOOR_COUNT ||
        fromFloor == toFloor || count < 1) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=INPUT",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_INPUT;
    }
    /* 3. Capacity violation is a recorded overload. */
    if (count > ELEVATOR_CAPACITY) {
        elevator.overloadCount++;
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=OVERLOAD overloads=%d",
                  fromFloor, toFloor, count, elevator.overloadCount);
        return GUIDE_ERR_OVERLOAD;
    }
    /* 4. Maintenance. */
    if (elevator.status == ELEVATOR_MAINTENANCE) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=MAINTENANCE",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_MAINTENANCE;
    }
    /* 5. Table capacity. */
    if (guideTaskCount >= MAX_GUIDE_TASKS) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=FULL",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_FULL;
    }
    /* 5/6. Success: allocate an id, append a WAITING task at the tail. */
    i = nextGuideTaskId;
    nextGuideTaskId++;
    guideTasks[guideTaskCount].id = i;
    guideTasks[guideTaskCount].fromFloor = fromFloor;
    guideTasks[guideTaskCount].toFloor = toFloor;
    guideTasks[guideTaskCount].count = count;
    guideTasks[guideTaskCount].state = GUIDE_TASK_WAITING;
    guideTaskCount++;
    log_event("GUIDE_CREATE id=%d from=%d to=%d count=%d",
              i, fromFloor, toFloor, count);
    return i;
}

int elevator_start_maintenance(void)
{
    if (dayClosed) {
        printf("Elevator maintenance rejected: the center is closed.\n");
        log_event("ELEV_MAINT_REJECT reason=CLOSED");
        return 0;
    }
    if (elevator.status == ELEVATOR_MAINTENANCE) {
        printf("Elevator maintenance rejected: already under maintenance.\n");
        log_event("ELEV_MAINT_REJECT reason=ALREADY_MAINTENANCE");
        return 0;
    }
    if (elevator.status != ELEVATOR_IDLE || elevator.occupancy != 0) {
        printf("Elevator maintenance rejected: elevator is not idle and empty.\n");
        log_event("ELEV_MAINT_REJECT reason=BUSY");
        return 0;
    }
    if (has_pending_task()) {
        printf("Elevator maintenance rejected: waiting or running guide tasks exist.\n");
        log_event("ELEV_MAINT_REJECT reason=TASKS_PENDING");
        return 0;
    }
    elevator.status = ELEVATOR_MAINTENANCE;
    elevator.occupancy = 0;
    elevator.targetFloor = elevator.floor;
    elevator.direction = ELEVATOR_DIR_IDLE;
    log_event("ELEV_MAINT_START floor=%d", elevator.floor);
    printf("Elevator maintenance started.\n");
    return 1;
}

int elevator_end_maintenance(void)
{
    if (dayClosed) {
        printf("Elevator maintenance end rejected: the center is closed.\n");
        log_event("ELEV_MAINT_REJECT reason=CLOSED");
        return 0;
    }
    if (elevator.status != ELEVATOR_MAINTENANCE) {
        printf("Elevator maintenance end rejected: not under maintenance.\n");
        log_event("ELEV_MAINT_REJECT reason=NOT_MAINTENANCE");
        return 0;
    }
    elevator.status = ELEVATOR_IDLE;
    elevator.occupancy = 0;
    elevator.targetFloor = elevator.floor;
    elevator.direction = ELEVATOR_DIR_IDLE;
    log_event("ELEV_MAINT_END floor=%d", elevator.floor);
    printf("Elevator maintenance ended; it will take new tasks on the next tick.\n");
    return 1;
}

static void elevator_show(void)
{
    char clockText[16];
    int i;

    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("\n--- Elevator E1 at %s (ticks %d, %s) ---\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("Floor: %d  Target: %d  Direction: %s  Occupancy: %d/%d  Status: %s\n",
           elevator.floor, elevator.targetFloor,
           elevator_direction_name(elevator.direction), elevator.occupancy,
           elevator.capacity, elevator_status_name(elevator.status));
    printf("Empty runs: %d  Overload rejections: %d\n",
           elevator.emptyRunCount, elevator.overloadCount);
    printf("\nGuide tasks: %d\n", guideTaskCount);
    if (guideTaskCount == 0) {
        printf("(none)\n");
        return;
    }
    printf("%-6s %-6s %-5s %-7s %-8s\n", "ID", "From", "To", "Count", "State");
    for (i = 0; i < guideTaskCount; ++i) {
        const GuideTask *task = &guideTasks[i];
        printf("%-6d %-6d %-5d %-7d %-8s\n",
               task->id, task->fromFloor, task->toFloor, task->count,
               guide_state_name(task->state));
    }
}

static void elevator_menu_add_task(void)
{
    int fromFloor;
    int toFloor;
    int count;
    int result;

    if (!ui_input_range("From floor (1-5): ", 1, FLOOR_COUNT, &fromFloor)) {
        return;
    }
    if (!ui_input_range("To floor (1-5): ", 1, FLOOR_COUNT, &toFloor)) {
        return;
    }
    if (!ui_input_range("Passengers (1-99; over 8 is recorded as overload): ",
                        1, 99, &count)) {
        return;
    }
    result = elevator_add_task(fromFloor, toFloor, count);
    if (result > 0) {
        printf("Guide task #%d accepted (WAITING).\n", result);
        if (storage_save() != 0) {
            printf("Warning: snapshot could not be saved; state remains in memory.\n");
        }
    } else if (result == GUIDE_ERR_CLOSED) {
        printf("Guide task rejected: center closed or 18:00 entry cutoff reached.\n");
    } else if (result == GUIDE_ERR_INPUT) {
        printf("Guide task rejected: floors must be 1-5 with from != to, and passengers must be at least 1.\n");
    } else if (result == GUIDE_ERR_OVERLOAD) {
        printf("Guide task rejected: more than 8 passengers; overload recorded.\n");
    } else if (result == GUIDE_ERR_MAINTENANCE) {
        printf("Guide task rejected: elevator is under maintenance.\n");
    } else if (result == GUIDE_ERR_FULL) {
        printf("Guide task rejected: guide task table is full.\n");
    } else {
        printf("Guide task rejected.\n");
    }
}

void elevator_menu(void)
{
    int choice;

    for (;;) {
        printf("\n--- Elevator guidance (E1) ---\n");
        printf("1. Submit a guide task\n");
        printf("2. View elevator and guide tasks\n");
        printf("3. Start elevator maintenance\n");
        printf("4. End elevator maintenance\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 4, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 1) {
            elevator_menu_add_task();
            continue;
        }
        if (choice == 2) {
            elevator_show();
            continue;
        }
        if (choice == 3) {
            if (elevator_start_maintenance()) {
                if (storage_save() != 0) {
                    printf("Warning: snapshot could not be saved; state remains in memory.\n");
                }
            }
            continue;
        }
        if (choice == 4) {
            if (elevator_end_maintenance()) {
                if (storage_save() != 0) {
                    printf("Warning: snapshot could not be saved; state remains in memory.\n");
                }
            }
            continue;
        }
    }
}
