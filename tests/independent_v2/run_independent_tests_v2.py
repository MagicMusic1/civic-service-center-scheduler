#!/usr/bin/env python3
"""
Independent Adversarial Test Suite v2 (Complementary to v1)
for MagicMusic1/civic-service-center-scheduler (Rules v1.1).

Focuses on areas NOT covered by run_independent_tests.py:
- Regression checks for commit ffb4551 (strict HH:MM, clean N/A, deterministic rounding).
- Overlong CLI line recovery (> 200 chars), cancel/negative/garbage inputs, EOF exit.
- Window & elevator commands after 18:00 while day is still OPEN.
- Closing with a PAUSED window (pausePending flushed at 18:06) + snapshot reload.
- Log tail ring-buffer truncation (last 20 lines of >35 log lines).
- CRLF line endings & missing trailing newline in snapshots.
- Exhaustive rule 3.2 & rule 4.2 validation priority orders.
- Full 4x4 (+ pausePending + closed + out-of-range) window state transition matrix.
- No preemption, aging immutability, req_precedes strict weak ordering.
- Elevator multi-trip tick-by-tick accounting & empty-run precision.
- 13 new snapshot syntax/semantic tamper vectors.
- Deterministic seeded 5-day fuzz/property-based invariant checker + save/reload roundtrip.

Usage:
    python run_independent_tests_v2.py
    python run_independent_tests_v2.py --repo /path/to/civic-service-center-scheduler
    python run_independent_tests_v2.py --cc gcc --keep-temp
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import List, Optional


SOURCES = [
    "src/main.c",
    "src/state.c",
    "src/ui.c",
    "src/request.c",
    "src/sim.c",
    "src/window.c",
    "src/schedule.c",
    "src/audit.c",
    "src/elevator.c",
    "src/storage.c",
]

LIB_SOURCES = [s for s in SOURCES if s != "src/main.c"]


WHITEBOX_V2_C = r"""
#include "bank.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_fails = 0;

#define EXPECT(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); \
    } \
} while (0)

#define EXPECT_NEAR(a, b, eps, msg) EXPECT(fabs((double)(a) - (double)(b)) <= (eps), (msg))

static void write_text(const char *path, const char *content) {
    FILE *fp = fopen(path, "w");
    if (fp != 0) {
        fputs(content, fp);
        fclose(fp);
    }
}

static void clear_data(void) {
    remove("data/requests.txt");
    remove("data/resources.txt");
    remove("data/run.log");
}

static void write_clean_requests_base(void) {
    write_text("data/requests.txt",
        "CIVIC_REQUESTS 1\ncount 0\nEND_REQUESTS\n");
}

static void write_clean_resources_base(void) {
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 1\n"
        "windows 4\n"
        "window 0 0 0 -1 0 0 0 0\n"
        "window 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\n"
        "window 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
}

/* 1. Rule 3.2 strict request validation priority order */
static void test_request_validation_order(void) {
    int i;
    state_reset();

    /* Bad type / urgency / non-multiple-of-12 before time error */
    EXPECT(req_add(-1, -12, 1) == REQ_ERR_INPUT, "R1: bad type beats past arrival");
    EXPECT(req_add(4, 7212, 1) == REQ_ERR_INPUT, "R1: type==COUNT beats >18:00");
    EXPECT(req_add(0, -12, 0) == REQ_ERR_INPUT, "R1: urgency 0 beats past arrival");
    EXPECT(req_add(0, -12, 4) == REQ_ERR_INPUT, "R1: urgency 4 beats past arrival");
    EXPECT(req_add(0, 1, 1) == REQ_ERR_INPUT, "R1: non-minute tick 1 -> INPUT");
    EXPECT(req_add(0, 11, 1) == REQ_ERR_INPUT, "R1: non-minute tick 11 -> INPUT");
    EXPECT(req_add(0, 13, 1) == REQ_ERR_INPUT, "R1: non-minute tick 13 -> INPUT");
    EXPECT(requestCount == 0 && nextRequestId == 1, "R1: failed adds do not mutate count/id");

    /* At 17:59, arrival 18:00 is valid (SCHEDULED); arrival 17:58 & 18:01 fail TIME */
    sim_advance_minutes(599); /* 7188 */
    EXPECT(req_add(0, 7176, 1) == REQ_ERR_TIME, "R1: arrival < nowTick -> TIME");
    EXPECT(req_add(0, 7212, 1) == REQ_ERR_TIME, "R1: arrival > 7200 -> TIME");
    EXPECT(req_add(0, 7200, 1) == 1, "R1: arrival == 7200 at 17:59 accepted");
    EXPECT(requests[0].state == REQ_STATE_SCHEDULED, "R1: 18:00 req starts SCHEDULED");
    EXPECT(req_add(0, 7188, 1) == 2, "R1: arrival == nowTick at 17:59 accepted");
    EXPECT(requests[1].state == REQ_STATE_WAITING, "R1: 17:59 req starts WAITING");

    /* Fill to 500: TIME and INPUT errors MUST beat FULL */
    for (i = 2; i < MAX_REQUESTS; ++i) {
        EXPECT(req_add(0, 7188, 1) == i + 1, "R1: fill to 500");
    }
    EXPECT(req_add(99, 7176, 1) == REQ_ERR_INPUT, "R1: INPUT beats TIME and FULL");
    EXPECT(req_add(0, 7176, 1) == REQ_ERR_TIME, "R1: TIME beats FULL");
    EXPECT(req_add(0, 7200, 1) == REQ_ERR_FULL, "R1: valid req hits FULL at 500");

    /* At 18:00 (nowTick=7200, still OPEN): CLOSED beats INPUT, TIME, and FULL */
    nowTick = 7200;
    EXPECT(req_add(99, -12, 9) == REQ_ERR_CLOSED, "R1: nowTick==7200 CLOSED beats all");
    EXPECT(nextRequestId == 501, "R1: nextRequestId unchanged after rejections");
}

/* 2. Rule 4.2 strict elevator validation priority order + maintenance guards */
static void test_elevator_validation_order_and_guards(void) {
    int i;
    state_reset();

    /* Maintenance while IDLE at floor 4 succeeds and preserves floor */
    EXPECT(elevator_add_task(1, 4, 2) == 1, "E1: add 1->4");
    for (i = 0; i < 3; ++i) elevator_tick();
    EXPECT(elevator.floor == 4 && elevator.status == ELEVATOR_IDLE, "E1: at floor 4 IDLE");
    EXPECT(elevator_end_maintenance() == 0, "E1: end maint while IDLE rejected");
    EXPECT(elevator_start_maintenance() == 1, "E1: start maint at floor 4");
    EXPECT(elevator_start_maintenance() == 0, "E1: double start maint rejected");

    /* Under maintenance: INPUT beats OVERLOAD; OVERLOAD beats MAINTENANCE */
    EXPECT(elevator_add_task(0, 2, 10) == GUIDE_ERR_INPUT, "E1: bad floor beats overload & maint");
    EXPECT(elevator_add_task(2, 2, 10) == GUIDE_ERR_INPUT, "E1: from==to beats overload & maint");
    EXPECT(elevator_add_task(1, 6, 10) == GUIDE_ERR_INPUT, "E1: toFloor>5 beats overload & maint");
    EXPECT(elevator_add_task(1, 2, 0) == GUIDE_ERR_INPUT, "E1: count=0 -> INPUT");
    EXPECT(elevator_add_task(1, 2, -3) == GUIDE_ERR_INPUT, "E1: count<0 -> INPUT");
    EXPECT(elevator.overloadCount == 0, "E1: INPUT errors do not increment overloadCount");

    EXPECT(elevator_add_task(1, 2, 9) == GUIDE_ERR_OVERLOAD, "E1: count=9 beats MAINT");
    EXPECT(elevator.overloadCount == 1, "E1: overloadCount incremented once");
    EXPECT(elevator_add_task(1, 2, 1) == GUIDE_ERR_MAINTENANCE, "E1: valid task rejected MAINT");
    EXPECT(nextGuideTaskId == 2, "E1: failed adds do not consume task id");
    EXPECT(elevator_end_maintenance() == 1, "E1: end maint");
    EXPECT(elevator.floor == 4 && elevator.status == ELEVATOR_IDLE, "E1: floor 4 preserved");

    /* Start maint blocked while WAITING, MOVING_EMPTY, or MOVING_LOADED */
    EXPECT(elevator_add_task(2, 5, 3) == 2, "E1: add WAITING task #2");
    EXPECT(elevator_start_maintenance() == 0, "E1: maint rejected with WAITING task");
    elevator_tick();
    EXPECT(elevator.status == ELEVATOR_MOVING_EMPTY, "E1: MOVING_EMPTY");
    EXPECT(elevator_start_maintenance() == 0, "E1: maint rejected while MOVING_EMPTY");
    EXPECT(elevator_end_maintenance() == 0, "E1: end maint rejected while MOVING_EMPTY");
    elevator_tick(); /* arrive 3 */
    elevator_tick(); /* arrive 2, board */
    elevator_tick(); /* move 2->3 loaded */
    EXPECT(elevator.status == ELEVATOR_MOVING_LOADED, "E1: MOVING_LOADED");
    EXPECT(elevator_start_maintenance() == 0, "E1: maint rejected while MOVING_LOADED");
    EXPECT(elevator_end_maintenance() == 0, "E1: end maint rejected while MOVING_LOADED");

    /* Closed / 18:00 beats INPUT and OVERLOAD (must NOT increment overloadCount) */
    state_reset();
    nowTick = 7200;
    EXPECT(elevator_add_task(0, 0, 99) == GUIDE_ERR_CLOSED, "E1: 18:00 CLOSED beats INPUT & OVERLOAD");
    EXPECT(elevator.overloadCount == 0, "E1: CLOSED overload does not count");
    dayClosed = 1;
    nowTick = 0;
    EXPECT(elevator_start_maintenance() == 0, "E1: maint rejected when closed");
    EXPECT(elevator_end_maintenance() == 0, "E1: end maint rejected when closed");

    /* MAINTENANCE beats FULL when table has 500 guide tasks */
    state_reset();
    for (i = 0; i < MAX_GUIDE_TASKS; ++i) {
        EXPECT(elevator_add_task(1, 2, 1) == i + 1, "E1: fill guide 500");
    }
    EXPECT(elevator_add_task(1, 2, 9) == GUIDE_ERR_OVERLOAD, "E1: OVERLOAD beats FULL");
    EXPECT(elevator_add_task(1, 2, 1) == GUIDE_ERR_FULL, "E1: valid hits FULL");
    EXPECT(elevator_start_maintenance() == 0, "E1: maint blocked while WAITING tasks exist");
    for (i = 0; i < MAX_GUIDE_TASKS; ++i) guideTasks[i].state = GUIDE_TASK_DONE;
    elevator.status = ELEVATOR_IDLE;
    EXPECT(elevator_start_maintenance() == 1, "E1: maint allowed when all 500 DONE");
    EXPECT(elevator_add_task(1, 2, 1) == GUIDE_ERR_MAINTENANCE, "E1: MAINT beats FULL");
}

/* 3. Exhaustive window state transition matrix + out-of-range ids */
static void test_window_transition_matrix(void) {
    state_reset();
    /* Out-of-range window ids */
    EXPECT(window_pause(-1) == 0 && window_pause(4) == 0, "W: pause OOB");
    EXPECT(window_resume(-1) == 0 && window_resume(4) == 0, "W: resume OOB");
    EXPECT(window_start_maintenance(-1) == 0 && window_start_maintenance(4) == 0, "W: maint_start OOB");
    EXPECT(window_end_maintenance(-1) == 0 && window_end_maintenance(4) == 0, "W: maint_end OOB");

    /* From IDLE */
    EXPECT(window_resume(0) == 0, "W: IDLE resume illegal");
    EXPECT(window_end_maintenance(0) == 0, "W: IDLE maint_end illegal");
    EXPECT(window_pause(0) == 1 && windows[0].status == WINDOW_PAUSED, "W: IDLE -> PAUSED");

    /* From PAUSED */
    EXPECT(window_pause(0) == 0, "W: PAUSED pause illegal");
    EXPECT(window_end_maintenance(0) == 0, "W: PAUSED maint_end illegal");
    EXPECT(window_start_maintenance(0) == 1 && windows[0].status == WINDOW_MAINTENANCE,
           "W: PAUSED -> MAINT");

    /* From MAINTENANCE */
    EXPECT(window_pause(0) == 0, "W: MAINT pause illegal");
    EXPECT(window_resume(0) == 0, "W: MAINT resume illegal");
    EXPECT(window_start_maintenance(0) == 0, "W: MAINT maint_start illegal");
    EXPECT(window_end_maintenance(0) == 1 && windows[0].status == WINDOW_IDLE,
           "W: MAINT -> IDLE");

    /* From IDLE -> SERVING */
    EXPECT(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1, "W: add social #1");
    schedule_dispatch();
    EXPECT(windows[0].status == WINDOW_SERVING, "W: W1 SERVING");
    EXPECT(window_resume(0) == 0, "W: SERVING(pending=0) resume illegal");
    EXPECT(window_start_maintenance(0) == 0, "W: SERVING maint_start illegal");
    EXPECT(window_end_maintenance(0) == 0, "W: SERVING maint_end illegal");
    EXPECT(window_pause(0) == 1 && windows[0].status == WINDOW_SERVING &&
           windows[0].pausePending == 1, "W: SERVING -> pending");

    /* From SERVING(pending=1) */
    EXPECT(window_pause(0) == 0, "W: pending pause illegal");
    EXPECT(window_start_maintenance(0) == 0, "W: pending maint_start illegal");
    EXPECT(window_end_maintenance(0) == 0, "W: pending maint_end illegal");
    EXPECT(window_resume(0) == 1 && windows[0].status == WINDOW_SERVING &&
           windows[0].pausePending == 0, "W: pending cancel");

    /* Accounting boundary: pause at 08:06 gives exact 72 busy + 60 paused after 5m */
    EXPECT(window_pause(0) == 1, "W: re-arm pausePending");
    sim_advance_minutes(6); /* 72 ticks */
    EXPECT(windows[0].busyTicks == 72 && windows[0].pausedTicks == 0 &&
           windows[0].status == WINDOW_PAUSED, "W: exact busy=72 at completion");
    sim_advance_minutes(5); /* 132 ticks */
    EXPECT(windows[0].busyTicks == 72 && windows[0].pausedTicks == 60,
           "W: exact paused=60 after 5m");
    EXPECT(window_start_maintenance(0) == 1, "W: PAUSED -> MAINT");
    sim_advance_minutes(3);
    EXPECT(windows[0].maintTicks == 36 && windows[0].pausedTicks == 60,
           "W: exact maint=36 after 3m");
}

/* 4. No preemption, aging immutability, strict weak ordering of req_precedes */
static void test_aging_invariants_and_no_preemption(void) {
    int ids[6];
    int a, b, c;

    state_reset();
    EXPECT(req_add(REQ_TYPE_ENTERPRISE, 0, 1) == 1, "A: #1 normal starts serving");
    schedule_dispatch();
    sim_advance_minutes(1); /* tick 12 */
    EXPECT(req_add(REQ_TYPE_ENTERPRISE, 12, 3) == 2, "A: #2 green channel arrives later");
    schedule_dispatch();
    EXPECT(requests[0].state == REQ_STATE_SERVING && windows[3].currentRequestId == 1,
           "A: green channel does NOT preempt SERVING normal request");

    /* Wait 20m: original urgency of waiting request must stay 1 */
    state_reset();
    req_add(REQ_TYPE_ENTERPRISE, 0, 1); /* #1 serving 0..180 */
    schedule_dispatch();
    req_add(REQ_TYPE_ENTERPRISE, 0, 1); /* #2 waiting */
    nowTick = 240;
    EXPECT(req_effective_urgency(2) == 3, "A: aged eff=3");
    EXPECT(requests[1].urgency == 1, "A: stored urgency remains immutable 1");

    /* req_precedes edge cases & strict weak ordering */
    state_reset();
    nowTick = 0;
    ids[0] = req_add(REQ_TYPE_ENTERPRISE, 0, 1);   /* wait 240 -> eff 3, arr 0 */
    ids[1] = req_add(REQ_TYPE_ENTERPRISE, 0, 2);   /* wait 240 -> eff 3, arr 0 */
    ids[2] = req_add(REQ_TYPE_ENTERPRISE, 120, 2); /* wait 120 -> eff 3, arr 120 */
    ids[3] = req_add(REQ_TYPE_ENTERPRISE, 120, 1); /* wait 120 -> eff 2, arr 120 */
    ids[4] = req_add(REQ_TYPE_ENTERPRISE, 240, 3); /* wait 0 -> eff 3, arr 240 */
    ids[5] = req_add(REQ_TYPE_ENTERPRISE, 240, 1); /* wait 0 -> eff 1, arr 240 */
    nowTick = 120;
    req_release_due();
    nowTick = 240;
    req_release_due();

    EXPECT(req_precedes(ids[0], ids[0]) == 0, "A: irreflexive");
    EXPECT(req_precedes(0, ids[0]) == 0 && req_precedes(ids[0], 999) == 0, "A: invalid ids -> 0");
    /* Put one into SERVING and ensure req_precedes refuses it */
    requests[0].state = REQ_STATE_SERVING;
    EXPECT(req_precedes(ids[0], ids[1]) == 0 && req_precedes(ids[1], ids[0]) == 0,
           "A: non-WAITING excluded");
    requests[0].state = REQ_STATE_WAITING;

    for (a = 0; a < 6; ++a) {
        for (b = 0; b < 6; ++b) {
            if (req_precedes(ids[a], ids[b])) {
                EXPECT(!req_precedes(ids[b], ids[a]), "A: asymmetric");
                for (c = 0; c < 6; ++c) {
                    if (req_precedes(ids[b], ids[c])) {
                        EXPECT(req_precedes(ids[a], ids[c]), "A: transitive");
                    }
                }
            }
        }
    }
    /* Exact expected rank: #1 > #2 > #3 > #5 > #4 > #6 */
    EXPECT(req_precedes(ids[0], ids[1]), "A: #1 beats #2 (tie eff=3, arr=0, smaller id)");
    EXPECT(req_precedes(ids[1], ids[2]), "A: #2 beats #3 (eff=3, arr 0 < 120)");
    EXPECT(req_precedes(ids[2], ids[4]), "A: #3 beats #5 (eff=3, arr 120 < 240)");
    EXPECT(req_precedes(ids[4], ids[3]), "A: #5 beats #4 (eff 3 > 2)");
    EXPECT(req_precedes(ids[3], ids[5]), "A: #4 beats #6 (eff 2 > 1)");
}

/* 5. Elevator multi-trip tick-by-tick accounting */
static void test_elevator_multi_trip(void) {
    int expectedEmpty = 0;
    int t;
    state_reset();
    /* Task1: 1->5 (starts at 1, loaded 4t, empty=0)
       Task2: 5->2 (starts at 5, loaded 3t, empty=0)
       Task3: 4->1 (empty 2->4 2t [empty=1], loaded 4->1 3t)
       Task4: 1->3 (starts at 1, loaded 2t, empty=1)
       Task5: 2->4 (empty 3->2 1t [empty=2], loaded 2->4 2t)
       Task6: 4->2 (starts at 4, loaded 2t, empty=2) */
    EXPECT(elevator_add_task(1, 5, 1) == 1, "M: t1");
    EXPECT(elevator_add_task(5, 2, 8) == 2, "M: t2");
    EXPECT(elevator_add_task(4, 1, 5) == 3, "M: t3");
    EXPECT(elevator_add_task(1, 3, 2) == 4, "M: t4");
    EXPECT(elevator_add_task(2, 4, 3) == 5, "M: t5");
    EXPECT(elevator_add_task(4, 2, 4) == 6, "M: t6");

    for (t = 1; t <= 19; ++t) {
        elevator_tick();
        if (t == 4)  EXPECT(elevator.floor == 5 && guideTasks[0].state == GUIDE_TASK_DONE && elevator.emptyRunCount == 0, "M: t4 done");
        if (t == 7)  EXPECT(elevator.floor == 2 && guideTasks[1].state == GUIDE_TASK_DONE && elevator.emptyRunCount == 0, "M: t7 done");
        if (t == 9)  EXPECT(elevator.floor == 4 && elevator.status == ELEVATOR_MOVING_LOADED && elevator.emptyRunCount == 1 && elevator.occupancy == 5, "M: t9 board");
        if (t == 12) EXPECT(elevator.floor == 1 && guideTasks[2].state == GUIDE_TASK_DONE && elevator.emptyRunCount == 1, "M: t12 done");
        if (t == 14) EXPECT(elevator.floor == 3 && guideTasks[3].state == GUIDE_TASK_DONE && elevator.emptyRunCount == 1, "M: t14 done");
        if (t == 15) EXPECT(elevator.floor == 2 && elevator.status == ELEVATOR_MOVING_LOADED && elevator.emptyRunCount == 2 && elevator.occupancy == 3, "M: t15 board");
        if (t == 17) EXPECT(elevator.floor == 4 && guideTasks[4].state == GUIDE_TASK_DONE && elevator.emptyRunCount == 2, "M: t17 done");
        if (t == 19) EXPECT(elevator.floor == 2 && guideTasks[5].state == GUIDE_TASK_DONE && elevator.emptyRunCount == 2, "M: t19 done");
    }
    expectedEmpty = 2;
    EXPECT(elevator.emptyRunCount == expectedEmpty && elevator.occupancy == 0 && elevator.status == ELEVATOR_IDLE,
           "M: final elevator invariants");
}

/* 6. 13 additional snapshot syntax/semantic tamper vectors */
static void test_extra_storage_tampers(void) {
    clear_data();
    /* T1: trailing garbage after END_REQUESTS */
    write_text("data/requests.txt", "CIVIC_REQUESTS 1\ncount 0\nEND_REQUESTS\nextra\n");
    write_clean_resources_base();
    EXPECT(storage_load() == -1, "T1: trailing line after END_REQUESTS");

    /* T2: trailing garbage after END_RESOURCES */
    write_clean_requests_base();
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\nextra\n");
    EXPECT(storage_load() == -1, "T2: trailing line after END_RESOURCES");

    /* T3: truncated requests file */
    write_text("data/requests.txt", "CIVIC_REQUESTS 1\ncount 1\n");
    write_clean_resources_base();
    EXPECT(storage_load() == -1, "T3: truncated requests.txt");

    /* T4: bad format version */
    write_text("data/requests.txt", "CIVIC_REQUESTS 2\ncount 0\nEND_REQUESTS\n");
    write_clean_resources_base();
    EXPECT(storage_load() == -1, "T4: bad version");

    /* T5: request id gap (keep nextRequestId == count + 1 so id-order check triggers) */
    write_text("data/requests.txt",
        "CIVIC_REQUESTS 1\ncount 2\n"
        "request 1 0 0 1 72 1 -1 -1 -1\n"
        "request 3 0 0 1 72 1 -1 -1 -1\nEND_REQUESTS\n");
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 3\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T5: request id gap");

    /* T6: window skill violation (ENTERPRISE assigned to W1) */
    write_text("data/requests.txt",
        "CIVIC_REQUESTS 1\ncount 1\nrequest 1 3 0 1 180 1 0 -1 -1\nEND_REQUESTS\n");
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 2\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T6: skill violation rejected");

    /* T7: pausePending=1 on IDLE window */
    write_clean_requests_base();
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 1 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T7: pausePending on IDLE rejected");

    /* T8: elevator capacity != 8 */
    write_clean_requests_base();
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 10 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T8: elevator capacity != 8 rejected");

    /* T9: guide task count=9 */
    write_clean_requests_base();
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 2\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 1\nguide 1 1 3 9 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T9: guide count=9 rejected");

    /* T10: DONE request finishTick mismatch */
    write_text("data/requests.txt",
        "CIVIC_REQUESTS 1\ncount 1\nrequest 1 0 0 1 72 3 0 0 73\nEND_REQUESTS\n");
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 84\ndayClosed 0\nnextRequestId 2\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 1 72 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T10: DONE finishTick mismatch rejected");

    /* T11: arrivalTick not multiple of 12 */
    write_text("data/requests.txt",
        "CIVIC_REQUESTS 1\ncount 1\nrequest 1 0 5 1 72 1 -1 -1 -1\nEND_REQUESTS\n");
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 12\ndayClosed 0\nnextRequestId 2\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T11: arrivalTick%12!=0 rejected");

    /* T12: negative busyTicks */
    write_clean_requests_base();
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 -1 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T12: negative busyTicks rejected");

    /* T13: nextRequestId <= requestCount */
    write_text("data/requests.txt",
        "CIVIC_REQUESTS 1\ncount 1\nrequest 1 0 0 1 72 1 -1 -1 -1\nEND_REQUESTS\n");
    write_text("data/resources.txt",
        "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 1\nnextGuideTaskId 1\n"
        "windows 4\nwindow 0 0 0 -1 0 0 0 0\nwindow 1 0 0 -1 0 0 0 0\n"
        "window 2 0 0 -1 0 0 0 0\nwindow 3 0 0 -1 0 0 0 0\n"
        "elevator 1 1 0 0 0 8 0 0\nguideCount 0\nEND_RESOURCES\n");
    EXPECT(storage_load() == -1, "T13: nextRequestId <= requestCount rejected");
}

/* 7. Deterministic seeded 5-day property-based fuzz test */
static unsigned long g_rng = 0xC11C2026UL;
static unsigned int rng_next(void) {
    g_rng = g_rng * 1103515245UL + 12345UL;
    return (unsigned int)((g_rng >> 16) & 0x7FFFU);
}

static void check_global_invariants(const char *ctx) {
    int i, w;
    int winServing[WINDOW_COUNT] = {0, 0, 0, 0};
    int winDone[WINDOW_COUNT] = {0, 0, 0, 0};
    int guideRunning = 0, guideRunningCount = 0, guideWaiting = 0;

    for (i = 0; i < requestCount; ++i) {
        const Request *r = &requests[i];
        EXPECT(r->id == i + 1, ctx);
        if (r->state == REQ_STATE_SCHEDULED) {
            EXPECT(r->arrivalTick > nowTick && !dayClosed, ctx);
        } else if (r->state == REQ_STATE_WAITING) {
            EXPECT(!dayClosed && r->arrivalTick <= nowTick && nowTick - r->arrivalTick < 360, ctx);
            if (r->windowId >= 0) {
                const ServiceWindow *win = &windows[r->windowId];
                EXPECT(req_window_can_serve(r->type, r->windowId), ctx);
                EXPECT((win->status == WINDOW_IDLE || win->status == WINDOW_SERVING) && !win->pausePending, ctx);
            }
        } else if (r->state == REQ_STATE_SERVING) {
            EXPECT(!dayClosed && r->windowId >= 0 && r->windowId < WINDOW_COUNT, ctx);
            EXPECT(nowTick < r->finishTick && r->finishTick == r->serviceStartTick + r->durationTick, ctx);
            winServing[r->windowId]++;
            EXPECT(windows[r->windowId].currentRequestId == r->id, ctx);
        } else if (r->state == REQ_STATE_DONE) {
            EXPECT(r->windowId >= 0 && r->windowId < WINDOW_COUNT, ctx);
            EXPECT(r->finishTick <= nowTick && r->finishTick == r->serviceStartTick + r->durationTick, ctx);
            winDone[r->windowId]++;
        } else if (r->state == REQ_STATE_TIMEOUT) {
            EXPECT(nowTick - r->arrivalTick >= 360 && r->windowId == -1, ctx);
        } else {
            EXPECT(0, "invalid request state");
        }
    }

    for (w = 0; w < WINDOW_COUNT; ++w) {
        const ServiceWindow *win = &windows[w];
        EXPECT(win->completedCount == winDone[w], ctx);
        EXPECT(win->busyTicks + win->pausedTicks + win->maintTicks <= nowTick, ctx);
        if (win->status == WINDOW_SERVING) {
            EXPECT(winServing[w] == 1, ctx);
        } else {
            EXPECT(winServing[w] == 0 && win->currentRequestId == -1 && !win->pausePending, ctx);
        }
    }

    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_WAITING) guideWaiting++;
        if (guideTasks[i].state == GUIDE_TASK_RUNNING) {
            guideRunning++;
            guideRunningCount = guideTasks[i].count;
        }
    }
    if (elevator.status == ELEVATOR_IDLE) {
        EXPECT(elevator.occupancy == 0 && guideRunning == 0, ctx);
    } else if (elevator.status == ELEVATOR_MOVING_EMPTY) {
        EXPECT(elevator.occupancy == 0 && guideRunning == 1, ctx);
    } else if (elevator.status == ELEVATOR_MOVING_LOADED) {
        EXPECT(guideRunning == 1 && elevator.occupancy == guideRunningCount &&
               elevator.occupancy >= 1 && elevator.occupancy <= 8, ctx);
    } else if (elevator.status == ELEVATOR_MAINTENANCE) {
        EXPECT(elevator.occupancy == 0 && guideRunning == 0 && guideWaiting == 0, ctx);
    }
}

static void test_seeded_fuzz_5_days(void) {
    int day;
    int totalDone = 0, totalTimeout = 0, totalReloads = 0;
    for (day = 0; day < 5; ++day) {
        int step;
        clear_data();
        state_reset();
        for (step = 0; step < 700 && !dayClosed; ++step) {
            int ops = (int)(rng_next() % 4);
            while (ops-- > 0) {
                int kind = (int)(rng_next() % 10);
                if (kind < 3 && nowTick < ENTRY_CLOSE_TICK && requestCount < MAX_REQUESTS) {
                    int type = (int)(rng_next() % REQ_TYPE_COUNT);
                    int urg = (int)(rng_next() % 3) + 1;
                    int offsetMin = (int)(rng_next() % 30);
                    int arr = nowTick + offsetMin * TICKS_PER_MINUTE;
                    if (arr > ENTRY_CLOSE_TICK) arr = ENTRY_CLOSE_TICK;
                    if (req_add(type, arr, urg) > 0) schedule_dispatch();
                } else if (kind < 5) {
                    int w = (int)(rng_next() % WINDOW_COUNT);
                    int wop = (int)(rng_next() % 4);
                    if (wop == 0) window_pause(w);
                    else if (wop == 1) window_resume(w);
                    else if (wop == 2) window_start_maintenance(w);
                    else window_end_maintenance(w);
                } else if (kind < 7 && nowTick < ENTRY_CLOSE_TICK && guideTaskCount < MAX_GUIDE_TASKS) {
                    int f = (int)(rng_next() % 5) + 1;
                    int t = (int)(rng_next() % 5) + 1;
                    int c = (int)(rng_next() % 10) + 1;
                    elevator_add_task(f, t, c);
                } else if (kind == 7) {
                    elevator_start_maintenance();
                } else if (kind == 8) {
                    elevator_end_maintenance();
                }
            }
            sim_advance_minutes(1);
            check_global_invariants("FUZZ: invariant");

            /* Every 60 minutes, verify save -> reset -> reload reproduces state exactly */
            if (step % 60 == 59 || dayClosed) {
                int savedNow = nowTick;
                int savedClosed = dayClosed;
                int savedReqCount = requestCount;
                int savedGuideCount = guideTaskCount;
                int savedEmpty = elevator.emptyRunCount;
                int savedOver = elevator.overloadCount;
                EXPECT(storage_save() == 0, "FUZZ: save");
                state_reset();
                EXPECT(storage_load() == 0, "FUZZ: reload");
                EXPECT(nowTick == savedNow && dayClosed == savedClosed &&
                       requestCount == savedReqCount && guideTaskCount == savedGuideCount &&
                       elevator.emptyRunCount == savedEmpty && elevator.overloadCount == savedOver,
                       "FUZZ: reload fidelity");
                totalReloads++;
            }
        }
        EXPECT(dayClosed == 1, "FUZZ: day closes cleanly");
        {
            AuditSummary s;
            audit_build_summary(&s);
            EXPECT(s.requestUnfinishedCount == 0 && s.guideWaitingCount == 0 && s.guideRunningCount == 0,
                   "FUZZ: no unfinished work after close");
            totalDone += s.requestDoneCount;
            totalTimeout += s.requestTimeoutCount;
        }
    }
    printf("WHITEBOX_V2_FUZZ: days=5 totalDone=%d totalTimeout=%d reloads=%d\n",
           totalDone, totalTimeout, totalReloads);
}

int main(int argc, char **argv) {
    if (argc > 0 && argv != 0 && argv[0] != 0) {
        storage_set_program_path(argv[0]);
    }
    test_request_validation_order();
    test_elevator_validation_order_and_guards();
    test_window_transition_matrix();
    test_aging_invariants_and_no_preemption();
    test_elevator_multi_trip();
    test_extra_storage_tampers();
    test_seeded_fuzz_5_days();
    printf("WHITEBOX_V2_SUMMARY: checks=%d failures=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
"""


def detect_repo(explicit: Optional[str]) -> Path:
    candidates: List[Path] = []
    if explicit:
        candidates.append(Path(explicit).resolve())
    else:
        cwd = Path.cwd().resolve()
        script_dir = Path(__file__).resolve().parent
        candidates.extend([cwd, script_dir, cwd.parent, script_dir.parent])

    for cand in candidates:
        if (cand / "CMakeLists.txt").is_file() and (cand / "include" / "bank.h").is_file():
            return cand
    raise SystemExit(
        "ERROR: Could not locate civic-service-center-scheduler repo "
        "(expected CMakeLists.txt and include/bank.h). Use --repo <path>."
    )


def detect_compiler(explicit: Optional[str]) -> str:
    if explicit:
        return explicit
    for name in ("gcc", "cc"):
        found = shutil.which(name)
        if found:
            return found
    raise SystemExit("ERROR: Could not find a C compiler (gcc/cc). Use --cc <path>.")


def make_sandbox(repo: Path, parent: Path) -> Path:
    sandbox = parent / "sandbox"
    sandbox.mkdir(parents=True, exist_ok=True)
    shutil.copy2(repo / "CMakeLists.txt", sandbox / "CMakeLists.txt")
    shutil.copytree(repo / "include", sandbox / "include")
    shutil.copytree(repo / "src", sandbox / "src")
    (sandbox / "data").mkdir(parents=True, exist_ok=True)
    return sandbox


def clean_data(sandbox: Path) -> None:
    data = sandbox / "data"
    for name in ("requests.txt", "resources.txt", "run.log"):
        target = data / name
        if target.exists():
            target.unlink()


def run_cmd(
    args: List[str],
    cwd: Path,
    stdin_text: Optional[str] = None,
    timeout: int = 60,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        args,
        cwd=str(cwd),
        input=stdin_text,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


class Reporter:
    def __init__(self) -> None:
        self.passed = 0
        self.failed = 0

    def check(self, cond: bool, name: str, detail: str = "") -> None:
        if cond:
            self.passed += 1
            print(f"[PASS] {name}" + (f" — {detail}" if detail else ""))
        else:
            self.failed += 1
            print(f"[FAIL] {name}" + (f" — {detail}" if detail else ""))


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Complementary adversarial test suite v2 for civic-service-center-scheduler"
    )
    parser.add_argument("--repo", help="Path to the repository root")
    parser.add_argument("--cc", help="Path to gcc-compatible C99 compiler")
    parser.add_argument("--keep-temp", action="store_true", help="Keep sandbox directory")
    args = parser.parse_args()

    repo = detect_repo(args.repo)
    cc = detect_compiler(args.cc)
    rep = Reporter()

    exe_suffix = ".exe" if os.name == "nt" else ""
    temp_root = Path(tempfile.mkdtemp(prefix="civic_indep_v2_"))
    try:
        sandbox = make_sandbox(repo, temp_root)
        app_bin = sandbox / f"civic_scheduler{exe_suffix}"
        wb_src = sandbox / "test_whitebox_v2.c"
        wb_bin = sandbox / f"test_whitebox_v2{exe_suffix}"
        wb_src.write_text(WHITEBOX_V2_C, encoding="utf-8")

        # 1. Strict C99 build
        b1 = run_cmd(
            [cc, "-std=c99", "-Wall", "-Wextra", "-pedantic", "-Werror", "-Iinclude", *SOURCES, "-o", str(app_bin)],
            cwd=sandbox,
        )
        rep.check(b1.returncode == 0, "V2_BUILD_APP", (b1.stderr or "zero warnings").strip())
        if b1.returncode != 0:
            return 1

        b2 = run_cmd(
            [cc, "-std=c99", "-Wall", "-Wextra", "-pedantic", "-Werror", "-Iinclude", "test_whitebox_v2.c", *LIB_SOURCES, "-o", str(wb_bin)],
            cwd=sandbox,
        )
        rep.check(b2.returncode == 0, "V2_BUILD_WHITEBOX", (b2.stderr or "zero warnings").strip())
        if b2.returncode != 0:
            return 1

        # 2. Regression: strict HH:MM time parser (commit ffb4551)
        clean_data(sandbox)
        bad_times = [
            "+08:+00", "8:0", "08:0", "8:00", "-8:00",
            "08:00:00", "08:00abc", "24:00", "12:60", "ab:cd", "08-00",
        ]
        time_in = "\n".join(["1", "1", "1", *bad_times, " 08:00 ", "1", "0", "0"]) + "\n"
        rt = run_cmd([str(app_bin)], cwd=sandbox, stdin_text=time_in)
        invalid_count = rt.stdout.count("Invalid time.")
        rep.check(
            rt.returncode == 0
            and invalid_count == len(bad_times)
            and "Request #1 accepted." in rt.stdout,
            "V2_STRICT_TIME_PARSE",
            f"rejected all {len(bad_times)} malformed times (got {invalid_count}) and accepted trimmed ' 08:00 '",
        )

        # 3. Regression: clean bare N/A without unit suffixes (commit ffb4551)
        clean_data(sandbox)
        na_in = "3\n2\n1\n2\n2\n2\n3\n2\n4\n0\n2\n10\n4\n0\n"
        rn = run_cmd([str(app_bin)], cwd=sandbox, stdin_text=na_in)
        rep.check(
            rn.returncode == 0
            and "N/A min" not in rn.stdout
            and "N/A%" not in rn.stdout
            and "Average waiting time (DONE only): N/A\n" in rn.stdout
            and "Total utilization: N/A\n" in rn.stdout
            and re.search(r"\b(-?nan|-?inf)\b", rn.stdout.lower()) is None,
            "V2_CLEAN_NA_AUDIT",
            "N/A printed cleanly without 'min' or '%' suffixes",
        )

        # 4. Overlong CLI line (> 200 chars) recovery across menus
        clean_data(sandbox)
        long_line = "x" * 220
        ol_in = "\n".join([long_line, "1", "1", "1", long_line, "08:00", "1", "0", "0"]) + "\n"
        ro = run_cmd([str(app_bin)], cwd=sandbox, stdin_text=ol_in)
        rep.check(
            ro.returncode == 0 and "Request #1 accepted." in ro.stdout,
            "V2_OVERLONG_LINE_RECOVERY",
            "recovered cleanly after 220-char lines in main & request menus",
        )

        # 5. After 18:00 cutoff while still OPEN: window & elevator maint allowed; close with PAUSED window
        clean_data(sandbox)
        post_in = "\n".join([
            "2", "599",                     # 17:59
            "1", "1", "4", "18:00", "1", "0",  # #1 ENTERPRISE at 18:00
            "2", "1",                       # 18:00 -> #1 SERVING on W4 (18:00..18:15)
            "1", "1", "0",                  # try new req -> rejected
            "5", "1", "1", "3", "2", "3", "4", "0",  # new guide rejected after 18:00, maint start/end allowed while OPEN
            "3", "2", "4", "2", "1", "3", "1", "4", "1", "5", "1", "0",  # W4 pausePending, W1 pause/resume/maint/end
            "2", "20",                      # closes at 18:15 (W4 becomes PAUSED)
            "4", "0",
        ]) + "\n"
        rp = run_cmd([str(app_bin)], cwd=sandbox, stdin_text=post_in)
        rp_reload = run_cmd([str(app_bin)], cwd=sandbox, stdin_text="3\n1\n0\n0\n")
        rep.check(
            rp.returncode == 0
            and "New requests are closed" in rp.stdout
            and "Guide task rejected: center closed or 18:00 entry cutoff reached." in rp.stdout
            and "Elevator maintenance started." in rp.stdout
            and "Elevator maintenance ended" in rp.stdout
            and "Window W4 pause is pending; current service continues." in rp.stdout
            and "Current time: 18:15:00. The center is now closed." in rp.stdout
            and "Snapshots loaded." in rp_reload.stdout
            and "PAUSED" in rp_reload.stdout,
            "V2_POST_1800_OPEN_AND_PAUSED_CLOSE",
            "window/elevator ops work past 18:00 while OPEN; closes at 18:15 with W4 PAUSED & reloads cleanly",
        )

        # 6. Log tail ring buffer (shows exactly last 20 lines in chronological order)
        clean_data(sandbox)
        many_reqs = ["1"]
        for _ in range(15):
            many_reqs.extend(["1", "1", "08:00", "1"])
        many_reqs.extend(["0", "6", "3", "0", "0"])
        rl = run_cmd([str(app_bin)], cwd=sandbox, stdin_text="\n".join(many_reqs) + "\n")
        tail_lines: List[str] = []
        capture = False
        for line in rl.stdout.splitlines():
            if "--- Last 20 line(s) of data/run.log ---" in line:
                capture = True
                continue
            if capture:
                if line.startswith("--- Data management ---"):
                    break
                if line.strip():
                    tail_lines.append(line)
        full_log_lines = (sandbox / "data" / "run.log").read_text(encoding="utf-8", errors="replace").splitlines()
        rep.check(
            rl.returncode == 0
            and len(full_log_lines) > 25
            and len(tail_lines) == 20
            and tail_lines == full_log_lines[-20:],
            "V2_LOG_TAIL_RING_BUFFER",
            f"exact last 20 of {len(full_log_lines)} log lines match in order",
        )

        # 7. CRLF line endings & missing trailing newline in snapshots
        clean_data(sandbox)
        run_cmd([str(app_bin)], cwd=sandbox, stdin_text="1\n1\n1\n08:00\n1\n0\n2\n6\n0\n")
        for fn in ("requests.txt", "resources.txt"):
            p = sandbox / "data" / fn
            text = p.read_text(encoding="utf-8").replace("\r\n", "\n").rstrip("\n")
            p.write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
        rcrlf = run_cmd([str(app_bin)], cwd=sandbox, stdin_text="4\n0\n")
        rep.check(
            rcrlf.returncode == 0
            and "Snapshots loaded." in rcrlf.stdout
            and "Requests: DONE=1  TIMEOUT=0  unfinished=0  waiting=0" in rcrlf.stdout,
            "V2_CRLF_AND_NO_FINAL_NEWLINE",
            "CRLF snapshots without trailing newline load cleanly",
        )

        # 8. Time advance cancel, negative, garbage, EOF exit
        clean_data(sandbox)
        ta_in = "2\n0\n2\n-3\nabc\n1\n4\n"
        rta = run_cmd([str(app_bin)], cwd=sandbox, stdin_text=ta_in)
        rep.check(
            rta.returncode == 0
            and "Minutes must be positive." in rta.stdout
            and "Invalid integer." in rta.stdout
            and "Current time: 08:01:00." in rta.stdout
            and "Input closed." in rta.stdout,
            "V2_ADVANCE_CANCEL_AND_EOF",
            "cancel/negative/invalid advance handled & clean EOF exit",
        )

        # 9. Embedded white-box v2 C harness (validation orders, transition matrix, ordering, tampers, 5-day fuzz)
        clean_data(sandbox)
        rwb = run_cmd([str(wb_bin)], cwd=sandbox, timeout=90)
        summary = ""
        fuzz = ""
        for line in rwb.stdout.splitlines():
            if line.startswith("WHITEBOX_V2_SUMMARY:"):
                summary = line
            elif line.startswith("WHITEBOX_V2_FUZZ:"):
                fuzz = line
        rep.check(
            rwb.returncode == 0 and "failures=0" in summary,
            "V2_WHITEBOX_HARNESS",
            f"{summary} | {fuzz}" if summary else (rwb.stderr or rwb.stdout).strip(),
        )

        print()
        print(f"V2 RESULT: passed={rep.passed} failed={rep.failed}")
        return 0 if rep.failed == 0 else 1
    finally:
        if args.keep_temp:
            print(f"Sandbox kept at: {temp_root}")
        else:
            shutil.rmtree(temp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())