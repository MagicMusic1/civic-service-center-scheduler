/*
 * test_system.c - 系统集成测试：端到端 tick 流水线、收厅边界（场景 T16）、
 * 超时检查与调度的先后顺序，以及业务请求与电梯引导任务混合运行的完整生命周期。
 * 对应《规则冻结_v1.1》第 2 节（时间推进、录入截止与收厅）、第 3 节（请求
 * 状态与超时）、第 5 节（每个 tick 的固定执行顺序）与第 6 节（审计统计）。
 *
 * 运行前提：当前工作目录为 CWD 沙箱，含标记文件与 data/ 目录（见 CMake）；
 * 测试中的英文字符串是 CHECK 调试输出或数据，不属于英文注释。
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

/* 按 id 在 requests[0..requestCount-1] 中线性查找，返回该请求的地址；
 * 找不到返回空指针 0。测试中用于对指定编号的请求做状态断言。 */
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

/* 测试场景（T16 的无工作分支，规则 2、5.1）：没有任何请求和引导任务时，
 * 收厅恰好发生在 18:00 对应的 tick 7200，并在收厅后冻结所有写操作。
 *
 * 构造与断言：
 * - state_reset() 后推进 599 分钟 = 7188 tick（17:59:00），dayClosed 仍为 0；
 * - 再推进 1 分钟 = 12 tick，nowTick 到达 ENTRY_CLOSE_TICK(7200)=18:00:00；
 *   该 tick 内既无存量请求也无引导任务，tick 末尾收厅判定成立，dayClosed=1；
 * - 收厅后再推进 1 分钟返回 0（一个 tick 也不走），nowTick 停在 7200；
 * - 录入请求 req_add(SOCIAL, 7200, 1) 返回 REQ_ERR_CLOSED；录入引导任务
 *   elevator_add_task(1, 2, 1) 返回 GUIDE_ERR_CLOSED；
 * - 此时 W1 为 IDLE：window_pause / window_resume / window_start_maintenance /
 *   window_end_maintenance(0) 全部返回 0 且状态保持 IDLE；电梯为 IDLE，
 *   电梯开始/结束检修返回 0，引导任务数保持 0。
 * 验证：收厅后只允许查看状态、审计、保存、退出；所有改变状态的命令一律拒绝。 */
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

/* 测试场景（T16 核心，规则 2、3.6、5.1）：18:00 前录入、恰在 18:00 到达的
 * 请求，到点释放后仍要办理完；18:00 后、收厅前存量继续，窗口与电梯检修
 * 仍可操作；只有工作全部完成且时钟达到 18:00 才收厅。
 *
 * 步骤与预期：
 * - state_reset() 后在 0 tick 录入 ENTERPRISE 请求：arrivalTick=7200（18:00，
 *   录入允许的上界）、紧急度 1。成功得到 id 1，状态为 SCHEDULED（尚未到点），
 *   windowId=-1；此时调用 schedule_dispatch() 也不会分配，W4（下标 3）保持 IDLE；
 * - sim_advance_minutes(600) 推进 7200 tick 到 18:00：在 tick 7200 内，到点
 *   释放步骤把请求置为 WAITING，随后调度把唯一可办理的 W4 启动，
 *   serviceStartTick=7200、finishTick=7380（ENTERPRISE 时长 180 tick=15 分钟）；
 *   dayClosed 仍为 0，因为还有未完成请求；
 * - 此刻 18:00 已过：新请求与新引导任务分别返回 REQ_ERR_CLOSED、
 *   GUIDE_ERR_CLOSED；但窗口 W1 可暂停（PAUSED）并恢复（IDLE），电梯可
 *   开始检修（MAINTENANCE）并结束（IDLE）——收厅前存量业务与资源操作仍允许；
 * - 再请求推进 20 分钟，实际只返回并推进 180 tick（到 nowTick=7380，即 18:15:00）：
 *   请求在 7380 完成，tick 末尾两类任务均清空且 nowTick>=7200，于是立即收厅
 *   （dayClosed=1），剩余 tick 不再执行；
 * - 收厅后请求结束状态为 DONE、finishTick=7380、W4 回到 IDLE、累计
 *   busyTicks=180；再次推进返回 0。 */
static void test_1800_release_keeps_day_open_until_done(void)
{
    int advanced;

    state_reset();
    /* 构造一笔 18:00 整到达的 ENTERPRISE 请求：录入成功但尚未到点，
     * 状态为 SCHEDULED，不参与当前 tick 的分配。 */
    CHECK(req_add(REQ_TYPE_ENTERPRISE, 7200, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    schedule_dispatch();
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    CHECK(requests[0].windowId == -1);
    CHECK(windows[3].status == WINDOW_IDLE);
    /* 推进 10 小时（600 分钟=7200 tick）到 18:00：请求恰在 tick 7200 由“到点
     * 释放”转为 WAITING，随后被调度给 W4 开始办理。 */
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
    /* 以下验证 18:00 后、收厅前：新录入已停止，但存量办理与窗口/电梯操作仍允许。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    /* 窗口资源操作仍可执行：W1 暂停后再恢复。 */
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    /* 电梯处于 IDLE 且没有引导任务，可以开始检修并结束检修。 */
    CHECK(elevator_start_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_MAINTENANCE);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    /* 再请求推进 20 分钟：请求在 tick 7380 完成后立即收厅，所以只推进 180 tick。 */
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

/* 测试场景（T16 的分钟中收厅分支，规则 2、5.1）：一次只请求推进 1 分钟，
 * 但收厅发生在分钟中间的 5 秒刻度上；推进命令必须立即停止，只返回
 * 实际走过的 tick 数。
 *
 * 构造：手工设置全局状态——nowTick=ENTRY_CLOSE_TICK(7200)（18:00:00）；
 * 电梯在 4 楼、目标 1 楼、方向 DOWN、已载客 2 人、状态 MOVING_LOADED、
 * 容量 8；引导任务表有 1 条 RUNNING 任务：id 1、(4→1,2)。该状态模拟
 * 18:00 后收厅前仍在执行的载客下行任务。
 * 执行 sim_advance_minutes(1)（请求推进 12 tick），实际只返回 3：
 * - tick 7201：从 4 楼下到 3 楼；tick 7202：到 2 楼；
 * - tick 7203：到 1 楼并到达目标层 → 任务 DONE、occupancy 清 0、电梯转
 *   IDLE、targetFloor 与方向复位到当前楼层/IDLE；载客下行不是空载调位，
 *   emptyRunCount 保持 0；
 * - 该 tick 末尾收厅条件成立（nowTick>=7200，且无未完成请求、无 WAITING/
 *   RUNNING 的引导任务），dayClosed=1，推进循环立即停止，剩余 9 个 tick
 *   不执行；所以 nowTick=7203（18:00:15），不落在整分钟边界上。
 * 再次推进 1 分钟返回 0。验证收厅不必落在整分钟，且推进中一旦收厅立刻停止。 */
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
    /* 填充一条正在运行的载客引导任务：id 1，(4→1,2)，与电梯状态保持一致。 */
    memset(&guideTasks[0], 0, sizeof(guideTasks[0]));
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 4;
    guideTasks[0].toFloor = 1;
    guideTasks[0].count = 2;
    guideTasks[0].state = GUIDE_TASK_RUNNING;
    /* 请求推进 1 分钟（12 tick），实际只走 3 tick 就收厅：三个 tick 各下一层。 */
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

/* 测试场景（T16 与规则 3.6 的超时口径）：超时检查只作用于 WAITING 请求；
 * 正在 SERVING 的请求即使从到达起已等待很久，也不会在中途被置为 TIMEOUT。
 *
 * 构造：nowTick=360（08:30:00），requestCount=2、nextRequestId=3，两条均为
 * 到达 0 tick、紧急度 1 的 SOCIAL 请求（业务时长 SERVICE_TICKS_SOCIAL=72）：
 * - id 1：SERVING、windowId=0（W1）、serviceStartTick=350、finishTick=422；
 *   从到达算已 360 tick，但它正在办理；
 * - id 2：WAITING、windowId=-1、serviceStartTick=finishTick=-1；从到达算恰好
 *   360 tick，达到 30 分钟等待上限。
 * 直接调用 req_timeout_waiting()（即每 tick 在“结束办理”之后、“调度”之前
 * 执行的超时步骤），随后断言：
 * - id 1 仍为 SERVING、窗口仍为 0、finishTick=422（办理中的服务不被打断）；
 * - id 2 变为 TIMEOUT、windowId 清为 -1、开始与结束 tick 仍为 -1；
 * - find_request(1)、find_request(2) 均返回非空，证明辅助查找有效。 */
static void test_serving_request_never_times_out(void)
{
    Request *serving;
    Request *waiting;

    state_reset();
    /* 时刻取 360 tick（08:30），使两条到达 0 tick 的请求都达到 360 tick 的等待时长。 */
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
    /* 直接执行一次超时检查：办理中的 id1 不受影响，等待恰满 360 tick 的 id2 超时。 */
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

/* 测试场景：业务请求与电梯引导任务在同一时间轴上混合运行的端到端生命周期，
 * 以及工作完成后的审计汇总（规则 3、4、5、6；这里综合核对计时常识与分业务
 * 统计，但不属于 T16 的收厅场景编号）。
 *
 * 一、构造（t=0，state_reset 后逐条录入并调度）：
 * - SOCIAL id1→W1 办理（0–72）；SOCIAL id2→W2 办理（0–72）；
 * - ENTERPRISE id3→W4 办理（0–180，唯一能办理该类型的窗口）；
 * - SOCIAL id4→W1：W1 正在办理 id1，所以 id4 进入 WAITING 且已分配 windowId=0；
 * - HOUSEHOLD id5→W3 办理（0–144）；
 * - 录入引导任务 (1→3,2) 占 id 1。
 * 调度后的状态：id1/W0、id2/W1、id3/W3、id5/W2 均为 SERVING；id4 为 WAITING/W0。
 *
 * 二、推进 6 分钟（72 tick）到 nowTick=72（08:06）：
 * - id1、id2 完成（DONE）；id3（180 tick）与 id5（144 tick）仍 SERVING；
 * - W1 在该 tick 结束时办完 id1，同一 tick 的后续调度从分配给 W1 的 WAITING
 *   中取 id4 开始办理：serviceStartTick=72、finishTick=144；
 * - 四个窗口各累计 busyTicks=72；电梯用 2 个 tick 完成 1→3（第 1 个 tick
 *   在 1 楼直接上客并上到 2 楼，第 2 个 tick 到 3 楼完成），之后空闲，
 *   停在 3 楼、IDLE，任务 DONE；没有空载调位，emptyRunCount=0。
 * 三、再推进 6 分钟（72 tick）到 144（08:12）：
 * - id4（72–144）与 id5（0–144）完成；id3 仍 SERVING；
 * - busyTicks=[144,72,144,144]；W1–W3 空闲，W4 仍 SERVING；dayClosed=0。
 * 四、再推进 3 分钟（36 tick）到 180（08:15）：
 * - id3 完成（0–180），W4 的 busyTicks=180 并回到 IDLE；所有工作完成，
 *   但 dayClosed 仍为 0（未到 18:00，不会提前收厅）。
 *
 * 五、审计断言（audit_build_summary）：
 * - 请求：DONE=5、TIMEOUT=0、未完成=0、待办理(WAITING)=0；
 * - 等待（只统计 DONE，tick 换成分钟）：id1、id2、id3、id5 均为 0，id4 等待
 *   72 tick=6 分钟；平均 (4*0+72)/5/12=1.2 分钟，最长 72/12=6.0 分钟；
 * - 窗口：busy=[144,72,144,180]；paused 与 maint 全为 0；可用 tick 均为
 *   nowTick=180；利用率=[80,40,80,100]%；总利用率=540*100/720=75.0%；
 * - 分业务：SOCIAL DONE=3（id1、id2 等待 0，id4 等待 6 分钟），平均 2.0 分钟；
 *   MEDICAL DONE=0，平均等待为负哨兵（无样本）；HOUSEHOLD DONE=1（id5，
 *   等待 0），平均 0.0 分钟；ENTERPRISE DONE=1（id3，等待 0），平均 0.0 分钟；
 *   四类 TIMEOUT 均为 0；
 * - 引导任务：WAITING=RUNNING=0、DONE=1；电梯空驶=0、超载=0。
 *
 * 六、收厅：所有工作在 08:15 完成，但营业日要等时钟到 18:00 才关闭。再推进
 * 585 分钟（9 小时 45 分=7020 tick）到 nowTick=7200（18:00），tick 末尾收厅
 * dayClosed=1；id3 仍为 DONE、W4 的 busyTicks 保持 180（收厅后不再累计）；
 * 新请求与新引导任务分别返回 REQ_ERR_CLOSED、GUIDE_ERR_CLOSED。 */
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
    /* 推进 6 分钟到 72 tick：id1、id2 完成，id4 在 W1 接续办理，id3 与 id5 仍在办理。 */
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
    /* 再推进 6 分钟到 144 tick：id4、id5 完成，只剩 ENTERPRISE 的 id3 在 W4 办理。 */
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
    /* 再推进 3 分钟到 180 tick（08:15）：id3 完成，全部工作清空，但未到 18:00，不收厅。 */
    CHECK(sim_advance_minutes(3) == 36);
    CHECK(nowTick == 180);
    CHECK(dayClosed == 0);
    CHECK(find_request(3)->state == REQ_STATE_DONE);
    CHECK(windows[3].busyTicks == 180);
    CHECK(windows[3].status == WINDOW_IDLE);
    /* 以下断言审计口径：只有 DONE 样本参与等待统计，空闲窗口也按 nowTick 计入可用 tick。 */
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
    /* 分业务统计：每类只用该类的 DONE 样本计算平均等待；MEDICAL 无样本，结果为负哨兵。 */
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
    /* 引导任务按 WAITING/RUNNING/DONE 分别计数，并原样带出电梯空驶与超载计数。 */
    CHECK(s.guideWaitingCount == 0);
    CHECK(s.guideRunningCount == 0);
    CHECK(s.guideDoneCount == 1);
    CHECK(s.elevatorEmptyRunCount == 0);
    CHECK(s.elevatorOverloadCount == 0);
    /* 所有工作都已完成，但此刻才 08:15；营业日不会提前结束，仍要等时钟到
     * 18:00 且两类任务为空时才自动收厅（dayClosed 在收厅 tick 末尾置 1）。 */
    /* 585 分钟=9 小时 45 分，从 08:15 走到 18:00（7020 tick）；到点后 tick 末尾自动收厅。 */
    CHECK(sim_advance_minutes(585) == 585 * 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(find_request(3)->state == REQ_STATE_DONE);
    CHECK(windows[3].busyTicks == 180);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
}

/* 测试入口：依次执行 18:00 无工作收厅、18:00 到点请求办理至收厅、分钟中
 * 收厅、办理中请求不超时、混合生命周期与审计汇总五个测试场景，
 * 最后输出检查总数与失败数。 */
int main(void)
{
    test_close_at_1800_without_work();
    test_1800_release_keeps_day_open_until_done();
    test_close_inside_a_minute_with_guide_task();
    test_serving_request_never_times_out();
    test_mixed_lifecycle_and_audit();
    return test_finish("System integration tests");
}
