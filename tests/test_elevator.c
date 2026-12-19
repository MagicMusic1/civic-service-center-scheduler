/*
 * test_elevator.c - simplified elevator state machine and guide tasks.
 * Covers rule section 4 and scenarios T19 and T20.
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

static void check_idle_at(int floor)
{
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.floor == floor);
    CHECK(elevator.targetFloor == floor);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
}

static void test_initial_state_and_entry_validation(void)
{
    state_reset();
    CHECK(elevator.floor == 1);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.capacity == ELEVATOR_CAPACITY);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(elevator.overloadCount == 0);
    CHECK(guideTaskCount == 0);
    CHECK(nextGuideTaskId == 1);
    CHECK(elevator_add_task(0, 2, 1) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(6, 2, 1) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(3, 3, 2) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(1, 3, 0) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(1, 3, -1) == GUIDE_ERR_INPUT);
    CHECK(elevator.overloadCount == 0);
    CHECK(guideTaskCount == 0);
    CHECK(nextGuideTaskId == 1);
    CHECK(elevator_add_task(1, 3, 2) == 1);
    CHECK(guideTaskCount == 1);
    CHECK(guideTasks[0].id == 1);
    CHECK(guideTasks[0].fromFloor == 1);
    CHECK(guideTasks[0].toFloor == 3);
    CHECK(guideTasks[0].count == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_WAITING);
    CHECK(nextGuideTaskId == 2);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator_add_task(1, 3, 9) == GUIDE_ERR_OVERLOAD);
    CHECK(elevator.overloadCount == 1);
    CHECK(guideTaskCount == 1);
    CHECK(nextGuideTaskId == 2);
    CHECK(elevator_add_task(1, 1, 9) == GUIDE_ERR_INPUT);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_add_task(1, 3, 8) == 2);
    CHECK(elevator.overloadCount == 1);
    CHECK(guideTasks[1].id == 2);
    CHECK(guideTasks[1].count == 8);
    CHECK(nextGuideTaskId == 3);
}

static void test_same_floor_boarding_and_up_trip(void)
{
    state_reset();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(elevator.floor == 2);
    CHECK(elevator.emptyRunCount == 0);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    check_idle_at(3);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(elevator.overloadCount == 0);

    state_reset();
    elevator.floor = 5;
    elevator.targetFloor = 5;
    CHECK(elevator_add_task(5, 2, 3) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 4);
    CHECK(elevator.targetFloor == 2);
    CHECK(elevator.direction == ELEVATOR_DIR_DOWN);
    CHECK(elevator.occupancy == 3);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    elevator_tick();
    CHECK(elevator.floor == 2);
    check_idle_at(2);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(elevator.emptyRunCount == 0);
}

static void test_empty_run_then_loaded_trip(void)
{
    state_reset();
    CHECK(elevator_add_task(3, 1, 2) == 1);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.emptyRunCount == 0);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 2);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_DOWN);
    CHECK(elevator.emptyRunCount == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    elevator_tick();
    CHECK(elevator.floor == 2);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.emptyRunCount == 1);
    elevator_tick();
    CHECK(elevator.floor == 1);
    check_idle_at(1);
    CHECK(elevator.emptyRunCount == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    check_idle_at(1);
    CHECK(elevator.emptyRunCount == 1);
}

static void test_fifo_full_capacity_and_single_task(void)
{
    state_reset();
    CHECK(elevator_add_task(1, 5, 8) == 1);
    CHECK(elevator_add_task(1, 3, 2) == 2);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 8);
    CHECK(elevator.floor == 2);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    elevator_tick();
    CHECK(elevator.floor == 4);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    elevator_tick();
    CHECK(elevator.floor == 5);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.occupancy == 0);
    elevator_tick();
    CHECK(guideTasks[1].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 4);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_DOWN);
    CHECK(elevator.emptyRunCount == 0);
    elevator_tick();
    CHECK(elevator.floor == 3);
    elevator_tick();
    CHECK(elevator.floor == 2);
    elevator_tick();
    CHECK(elevator.floor == 1);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(elevator.emptyRunCount == 1);
    elevator_tick();
    CHECK(elevator.floor == 2);
    CHECK(guideTasks[1].state == GUIDE_TASK_RUNNING);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(guideTasks[1].state == GUIDE_TASK_DONE);
    check_idle_at(3);
    CHECK(elevator.emptyRunCount == 1);
}

static void test_maintenance_rules(void)
{
    int floorBefore;

    state_reset();
    CHECK(elevator_start_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_MAINTENANCE);
    CHECK(elevator.floor == 1);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator_end_maintenance() == 0);

    state_reset();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    elevator_tick();
    check_idle_at(3);
    CHECK(elevator_start_maintenance() == 1);
    floorBefore = elevator.floor;
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_MAINTENANCE);
    CHECK(guideTaskCount == 1);
    elevator_tick();
    CHECK(elevator.floor == floorBefore);
    CHECK(elevator.status == ELEVATOR_MAINTENANCE);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_add_task(1, 2, 9) == GUIDE_ERR_OVERLOAD);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_add_task(1, 2, 0) == GUIDE_ERR_INPUT);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator_add_task(1, 2, 1) == 2);

    /* Ending maintenance does not silently start a queued task. */
    state_reset();
    elevator.status = ELEVATOR_MAINTENANCE;
    guideTaskCount = 1;
    nextGuideTaskId = 2;
    memset(&guideTasks[0], 0, sizeof(guideTasks[0]));
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 1;
    guideTasks[0].toFloor = 4;
    guideTasks[0].count = 1;
    guideTasks[0].state = GUIDE_TASK_WAITING;
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(guideTasks[0].state == GUIDE_TASK_WAITING);
    CHECK(elevator.floor == 1);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 2);
}

static void test_entry_cutoff_and_closed_guard(void)
{
    state_reset();
    nowTick = ENTRY_CLOSE_TICK - 1;
    CHECK(elevator_add_task(1, 2, 1) == 1);
    nowTick = ENTRY_CLOSE_TICK;
    CHECK(elevator_add_task(1, 2, 9) == GUIDE_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    CHECK(guideTaskCount == 1);
    CHECK(nextGuideTaskId == 2);
    CHECK(elevator.overloadCount == 0);

    state_reset();
    dayClosed = 1;
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 9) == GUIDE_ERR_CLOSED);
    CHECK(elevator.overloadCount == 0);
    CHECK(guideTaskCount == 0);
    state_reset();
    CHECK(elevator_add_task(1, 4, 2) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 2);
    dayClosed = 1;
    elevator_tick();
    CHECK(elevator.floor == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    dayClosed = 0;
}

static void test_task_limits(void)
{
    state_reset();
    guideTaskCount = MAX_GUIDE_TASKS - 1;
    nextGuideTaskId = MAX_GUIDE_TASKS;
    CHECK(elevator_add_task(1, 5, 8) == MAX_GUIDE_TASKS);
    CHECK(guideTaskCount == MAX_GUIDE_TASKS);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].id == MAX_GUIDE_TASKS);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].fromFloor == 1);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].toFloor == 5);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].count == 8);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].state == GUIDE_TASK_WAITING);
    CHECK(nextGuideTaskId == MAX_GUIDE_TASKS + 1);
    CHECK(elevator_add_task(1, 5, 1) == GUIDE_ERR_FULL);
    CHECK(guideTaskCount == MAX_GUIDE_TASKS);
    CHECK(nextGuideTaskId == MAX_GUIDE_TASKS + 1);
    CHECK(elevator.overloadCount == 0);

    state_reset();
    CHECK(elevator_start_maintenance() == 1);
    guideTaskCount = MAX_GUIDE_TASKS;
    nextGuideTaskId = MAX_GUIDE_TASKS + 1;
    CHECK(elevator_add_task(1, 5, 9) == GUIDE_ERR_OVERLOAD);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_add_task(1, 5, 1) == GUIDE_ERR_MAINTENANCE);
    CHECK(guideTaskCount == MAX_GUIDE_TASKS);
}

int main(void)
{
    test_initial_state_and_entry_validation();
    test_same_floor_boarding_and_up_trip();
    test_empty_run_then_loaded_trip();
    test_fifo_full_capacity_and_single_task();
    test_maintenance_rules();
    test_entry_cutoff_and_closed_guard();
    test_task_limits();
    return test_finish("Elevator tests");
}
