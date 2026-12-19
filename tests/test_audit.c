/*
 * test_audit.c - 审计统计口径测试：等待时间、窗口利用率、引导任务计数
 * 与分业务类型统计（对应《规则冻结_v1.1》第 6 节；场景 T17、T23）。
 *
 * 测试通过手工构造请求表、窗口累计 tick 和引导任务，直接调用
 * audit_build_summary() 校验统计公式；AuditSummary 中负数 double 表示
 * “无样本/分母为 0”（报告中显示 N/A），并非真实数值。本文件不保存快照。
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

/* 白盒构造：把 requests[slot] 填成指定 id、类型、到达 tick、状态、窗口、
 * 服务起止 tick 的请求；其他字段清零，原始紧急度固定为 1，
 * durationTick 由业务类型经 req_service_ticks() 得出。
 * 用于直接拼出审计所需的 DONE/TIMEOUT/WAITING/SERVING/SCHEDULED 样本，
 * 不经过录入与调度流程。 */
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

/* 测试场景：空状态下的审计摘要（规则 6）。
 *
 * state_reset() 后（tick 0、无请求/引导任务/窗口计时）调用
 * audit_build_summary()：
 * - 请求与引导任务各状态计数全为 0，电梯空驶/超载计数为 0；
 * - 平均等待、最长等待、总利用率、各窗口利用率、各业务类型平均等待
 *   均应为负数（哨兵值，表示无 DONE 样本或分母为 0，而不是 0）；
 * - 各窗口的 available/busy/paused/maint 累计 tick 均为 0；
 * - 各业务类型的 DONE/TIMEOUT 计数为 0。
 * 该用例锁定了“空数据不误报 0.0”的显示口径。 */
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

/* 测试场景 T17：手工核算的逐 tick 计时与审计口径（规则 5.2、6）。
 *
 * 时间线（全部在整分钟边界操作，nowTick 从 0 开始）：
 * - 0 tick：暂停 W2（数组下标 1）→ PAUSED，W3（下标 2）开始检修 → MAINTENANCE；
 * - 0 tick：录入 ENTERPRISE 请求 id1（紧急度 1），只有 W4（下标 3）能办理；
 *   调度后 W4 于 0 tick 开始服务、180 tick 结束（15 分钟）。
 * - 推进 5 分钟（60 tick）：W1 空闲不累计；W2 paused=60；W3 maint=60；
 *   W4 busy=60，仍 SERVING（未到 180）。
 * - 60 tick：恢复 W2、结束 W3 检修，两者回到 IDLE。
 * - 推进 2 分钟（24 tick）到 84：W2、W3 空闲不计；W4 busy 增到 84。
 * - 84 tick：对办理中的 W4 暂停 → 仍 SERVING、pausePending=1。
 * - 推进 8 分钟（96 tick）到 180：第 180 个 tick 的计时先按 SERVING 计忙，
 *   W4 busy 累计到 180，随后 id1 办完、请求 DONE（到达 0、开始 0，等待 0 分钟），
 *   W4 的待生效暂停随即生效转为 PAUSED，pausePending 清 0。
 * - 推进 1 分钟（12 tick）到 192：W4 以 PAUSED 状态累计 paused=12，busy 保持 180。
 * 审计断言：
 * - DONE=1、TIMEOUT=0、未完成=0、待办理=0，平均与最长等待均为 0.0 分钟；
 * - busy=[0,0,0,180]；paused=[0,60,0,12]；maint=[0,0,60,0]；
 * - 各窗口可用 tick = nowTick - paused - maint = [192,132,132,180]；
 *   利用率 = [0,0,0,100]%；总利用率 = 180*100/636（四窗口可用之和 636）；
 * - 分业务：ENTERPRISE DONE=1、平均等待 0.0；SOCIAL 无 DONE 样本，平均等待为负。 */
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

/* 测试场景 T23（含规则 6 的各项辅助统计）：DONE 样本、TIMEOUT、
 * 未完成分类与分业务统计口径。
 *
 * 构造：nowTick=1200（距 08:00 已 100 分钟），requestCount=8，逐条手工设置：
 *   id1 SOCIAL     到达 0    DONE    W1  开始 120  结束 192 → 等待 120 tick = 10 分钟
 *   id2 MEDICAL    到达 0    DONE    W3  开始 0    结束 96  → 等待 0 分钟
 *   id3 HOUSEHOLD  到达 0    TIMEOUT
 *   id4 SOCIAL     到达 1100 WAITING（未分配）
 *   id5 ENTERPRISE 到达 1190 SERVING W4 开始 1200 结束 1380（进行中）
 *   id6 SOCIAL     到达 1300 SCHEDULED（未来到点）
 *   id7 ENTERPRISE 到达 100  DONE    W4  开始 160  结束 340 → 等待 60 tick = 5 分钟
 *   id8 MEDICAL    到达 800  TIMEOUT
 * 请求口径：DONE=3；TIMEOUT=2；未完成=SCHEDULED+WAITING+SERVING=3；
 * 待办理(WAITING)=1。等待统计只取 3 条 DONE 样本：(10+0+5)/3=5.0 分钟，
 * 最长 10.0 分钟；TIMEOUT 与未完成样本不计入等待统计。
 * 窗口计时手工设置：W1 busy=200/paused=100/maint=50；W2 busy=0；
 * W3 busy=300；W4 busy=500/paused=200。nowTick=1200：
 * 可用 tick = 1200 - paused - maint = [1050,1200,1200,1000]；
 * 单窗口利用率 = [200*100/1050, 0, 25.0, 50.0]%；
 * 总利用率 = (200+0+300+500)*100 / (1050+1200+1200+1000) = 1000*100/4450。
 * 引导任务手工设为 WAITING/RUNNING/DONE 各 1 条，电梯空驶 7、超载 2；
 * 审计摘要按引导任务状态分别计数并原样带出两个计数器。
 * 分业务类型（每类独立统计，只用该类的 DONE 样本）：
 * - SOCIAL：DONE 1（id1，等待 10 分钟），TIMEOUT 0；
 * - MEDICAL：DONE 1（id2，等待 0 分钟），TIMEOUT 1（id8）；
 * - HOUSEHOLD：DONE 0，TIMEOUT 1（id3）→ 平均等待为负（无样本）；
 * - ENTERPRISE：DONE 1（id7，等待 5 分钟），TIMEOUT 0；
 *   进行中的 id5 已开始办理但尚未 DONE，不进入任何等待统计。 */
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

/* 测试场景：单窗口可用 tick 为 0 时的哨兵口径，以及总利用率的分子分母
 * 处理（规则 6）。
 *
 * 构造：nowTick=100，W1（数组下标 0）pausedTicks=100、busyTicks=0：
 * - W1 可用 tick = 100 - 100 = 0，利用率必须为负数（分母为 0 显示 N/A），
 *   不能按 0% 处理；W2 可用 100、busy=0 → 利用率 0.0%；
 * - 总利用率 = Σbusy / Σavailable = 0/300 = 0.0%。
 * 随后白盒把 W1 的 busyTicks 改为 5（可用仍为 0，这在真实状态中不会出现，
 * 仅用于验证公式）：W1 自身利用率仍为负（分母为 0），但总利用率一律按
 * Σbusy/Σavailable 计算，W1 的 5 个忙碌 tick 仍进入分子，结果为
 * 5*100/300（分母是 W1 的 0 加上其余三窗口各 100）。 */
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
    /* 总利用率 = Σbusy / Σavailable：W1 的可用 tick 为 0，不增加分母，
     * 但它已有的 5 个 busy tick 仍计入分子。 */
    CHECK_NEAR(s.totalUtilization, 5.0 * 100.0 / 300.0);
}

/* 测试入口：依次执行空摘要、T17 手工时间线、T23 分类样本与零分母边界
 * 四个测试场景，最后输出检查总数与失败数。 */
int main(void)
{
    test_empty_summary();
    test_t17_hand_computed_timeline();
    test_done_samples_timeouts_and_breakdown();
    test_zero_denominator_window();
    return test_finish("Audit tests");
}
