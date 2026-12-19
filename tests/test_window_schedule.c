/*
 * test_window_schedule.c - 窗口状态机、窗口分配、取请求与等待老化的单元测试。
 *
 * 对应《规则冻结_v1.1》第 3 节（3.2 请求状态、3.3 窗口状态、3.4 窗口分配、
 * 3.5 取请求与 S1 等待老化、3.6 请求超时）以及第 8 节接口修订，
 * 覆盖验收场景 T4（老化后的同窗口排序）、T15（待生效暂停可取消）、
 * T21（老化升级与同窗口排序）、T22（老化不绕过 30 分钟超时）。
 * 测试直接读写全局状态，属于白盒测试：既能通过命令函数构造场景，
 * 也会手工填充 requests[]/windows[] 以精确控制时间与状态。
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

/* 在请求表中按 id 线性查找请求，返回其地址；找不到时返回 0。
 * 只读辅助函数，测试用它断言某条请求的字段，不改变任何状态。 */
static Request *request_at(int id)
{
    int i;

    for (i = 0; i < requestCount; i++) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return 0;
}

/* 测试用薄封装：直接调用 req_add() 录入请求，返回新请求 id（> 0）
 * 或负的 REQ_ERR_* 错误码。与正式命令流程不同，这里不会自动调度或保存快照。 */
static int add_request(int type, int arrivalTick, int urgency)
{
    return req_add(type, arrivalTick, urgency);
}

/* 测试场景构造：录入一条请求并立即断言录入成功，随后调用
 * schedule_dispatch() 模拟“录入后立即调度”的命令流程（规则 3.2、5.2）。
 * 用于让请求在构造阶段就进入 WAITING/SERVING，便于后续断言。
 * 注意：这里不校验 id 的具体数值，也不负责保存快照。 */
static void add_request_and_dispatch(int type, int arrivalTick, int urgency)
{
    int id = req_add(type, arrivalTick, urgency);

    CHECK(id > 0);
    schedule_dispatch();
}

/* 白盒构造：直接把 requests[slot] 填成一条“已分配窗口的 WAITING 请求”。
 * 先整体清零，再设置 id、业务类型、到达 tick、原始紧急程度（不老化）、
 * 由业务类型推出的 durationTick、状态 WAITING、预分配窗口 windowId，
 * 服务开始/结束 tick 置 -1。绕过录入校验，便于精确控制时间与窗口。
 * slot 必须在 [0, MAX_REQUESTS) 内，windowId 为 -1 表示未分配。 */
static void set_waiting_request(int slot, int id, int type, int arrivalTick,
                                int urgency, int windowId)
{
    Request *r = &requests[slot];

    memset(r, 0, sizeof(*r));
    r->id = id;
    r->type = type;
    r->arrivalTick = arrivalTick;
    r->urgency = urgency;
    r->durationTick = req_service_ticks(type);
    r->state = REQ_STATE_WAITING;
    r->windowId = windowId;
    r->serviceStartTick = -1;
    r->finishTick = -1;
}

/* 白盒构造：直接把 requests[slot] 填成一条 SERVING 请求，字段含义同上，
 * 但状态为 SERVING，并写入给定的 serviceStartTick 与 finishTick。
 * 用于手工搭建“某窗口正在办理、还剩若干 tick”的调度/老化场景；
 * 调用方需自行保证窗口当前请求等关联字段一致。 */
static void set_serving_request(int slot, int id, int type, int arrivalTick,
                                int urgency, int windowId, int startTick,
                                int finishTick)
{
    Request *r = &requests[slot];

    memset(r, 0, sizeof(*r));
    r->id = id;
    r->type = type;
    r->arrivalTick = arrivalTick;
    r->urgency = urgency;
    r->durationTick = req_service_ticks(type);
    r->state = REQ_STATE_SERVING;
    r->windowId = windowId;
    r->serviceStartTick = startTick;
    r->finishTick = finishTick;
}

/* 测试场景：窗口状态机合法/非法转移（规则 3.3）。
 *
 * 第一段（W1 与 W2 的空闲/暂停/检修）：
 * - windowId 只有 0..3 合法，-1 与 4 均被拒绝，且不改变任何窗口状态；
 * - IDLE 上恢复、结束检修均非法；IDLE 可暂停、可开始检修；
 * - PAUSED 可开始检修、不可暂停/恢复/重复结束检修之外的操作；
 * - MAINTENANCE 只接受“结束检修”，暂停、恢复、重复开始检修全部拒绝；
 * - 从 PAUSED 开始检修后，结束检修回到 IDLE，而非回到 PAUSED。
 * 第二段（SERVING 中的暂停语义）：
 * - W1 办理请求 1 时暂停 W1：状态仍为 SERVING（当前业务不中断），
 *   只置 pausePending=1；再次暂停被拒绝；
 * - 此时执行恢复（取消待生效暂停）会清掉 pausePending，窗口继续 SERVING；
 * - 没有待生效暂停时恢复被拒绝；办理中开始检修被拒绝；
 * - 最后确认当前请求仍是 1，窗口与请求都未被打断。
 * 所有被拒绝的命令都返回 0，且不得产生任何状态变化。 */
static void test_window_transitions(void)
{
    state_reset();
    CHECK(window_pause(-1) == 0);
    CHECK(window_pause(4) == 0);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(window_resume(0) == 0);
    CHECK(window_end_maintenance(0) == 0);
    CHECK(window_start_maintenance(0) == 1);
    CHECK(windows[0].status == WINDOW_MAINTENANCE);
    CHECK(window_pause(0) == 0);
    CHECK(window_resume(0) == 0);
    CHECK(window_start_maintenance(0) == 0);
    CHECK(window_end_maintenance(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(window_pause(0) == 0);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].pausePending == 0);
    /* 分支：PAUSED 的 W2 可以进入检修；检修期间暂停/恢复均非法，结束检修回到 IDLE。 */
    CHECK(window_pause(1) == 1);
    CHECK(window_start_maintenance(1) == 1);
    CHECK(windows[1].status == WINDOW_MAINTENANCE);
    CHECK(window_pause(1) == 0);
    CHECK(window_resume(1) == 0);
    CHECK(window_end_maintenance(1) == 1);
    CHECK(windows[1].status == WINDOW_IDLE);

    /* 第二段：SERVING 状态下的暂停只挂起待生效，不打断当前办理。 */
    state_reset();
    add_request_and_dispatch(REQ_TYPE_SOCIAL, 0, 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].pausePending == 1);
    /* 恢复一个“SERVING 且 pausePending=1”的窗口 = 取消待生效暂停，窗口回到普通 SERVING。 */
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].pausePending == 0);
    CHECK(window_resume(0) == 0);
    /* 办理中的窗口不能开始检修；以上操作都没有改变当前请求 1 和窗口的 SERVING 状态。 */
    CHECK(window_start_maintenance(0) == 0);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].currentRequestId == 1);
}

/* 测试场景 T15：待生效暂停的撤销，以及挂起期间等待请求的改派与生效（规则 3.3–3.5）。
 *
 * 构造：t=0 连续录入 3 条 SOCIAL（时长 72 tick）并调度。W1、W2 各取一条
 * 开始办理（id1→W1，id2→W2），第三条 id3 预分配给 W1 排队（窗口号小者优先）。
 *
 * 步骤与预期：
 * 1. 对正在办理的 W1 执行暂停：W1 仍 SERVING 且 pausePending=1，当前请求仍是 1；
 *    按规则该窗口所有已分配 WAITING 请求立即解除分配并重新调度，
 *    于是 id3 被改派给仍可接单的 W2（windowId=1），但 W2 正在办理，故仍 WAITING。
 * 2. 重复暂停 W1 被拒绝（pausePending 已为 1）；恢复 W1 取消待生效暂停，
 *    pausePending 归零，但 W1 仍 SERVING；再次恢复（无待生效暂停）被拒绝。
 *    id3 不会因为这次取消而回到 W1，而是继续留在 W2 队列。
 * 3. 再次暂停 W1 挂起待生效，推进 6 分钟（72 tick）：
 *    id1、id2 在 tick 72 同时办完；W1 因 pausePending=1 转入 PAUSED；
 *    W2 变空闲并按取请求规则从自己的队列取走 id3，id3 于 tick 72 开始、
 *    tick 144 结束，windowId 一直为 1。此时 W1 busyTicks=72、pausedTicks=0
 *    （结束服务的那个 tick 仍按办理中计忙碌，暂停从下一 tick 才开始计）。
 * 4. 再推进 6 分钟到 tick 144：id3 完成，W2 回到 IDLE，completedCount=2、
 *    busyTicks=144；W1 保持 PAUSED，pausedTicks=72（tick 73–144 共 72 个）。
 * 5. 恢复 W1 后状态回到 IDLE，且两窗口均空闲（此时已无等待请求）。
 * 说明：本场景不涉及保存快照，只验证内存状态与计时累计。 */
static void test_pending_pause_cancel_and_effective(void)
{
    state_reset();
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 2);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(request_at(1)->state == REQ_STATE_SERVING);
    CHECK(request_at(1)->windowId == 0);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->windowId == 1);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
    CHECK(request_at(3)->windowId == 0);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].pausePending == 1);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(request_at(3)->windowId == 1);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
    CHECK(window_pause(0) == 0);
    CHECK(windows[0].pausePending == 1);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].pausePending == 0);
    CHECK(window_resume(0) == 0);
    CHECK(request_at(3)->windowId == 1);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].pausePending == 1);
    /* 推进 6 分钟：两条 72 tick 的业务同时于 tick 72 完成，W1 的待生效暂停随即生效，W2 接手排队的 id3。 */
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 72);
    CHECK(request_at(1)->state == REQ_STATE_DONE);
    CHECK(request_at(2)->state == REQ_STATE_DONE);
    CHECK(request_at(3)->state == REQ_STATE_SERVING);
    CHECK(request_at(3)->windowId == 1);
    CHECK(request_at(3)->serviceStartTick == 72);
    CHECK(request_at(3)->finishTick == 144);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(windows[0].pausePending == 0);
    CHECK(windows[0].currentRequestId == -1);
    CHECK(windows[0].completedCount == 1);
    CHECK(windows[0].busyTicks == 72);
    CHECK(windows[0].pausedTicks == 0);
    CHECK(windows[1].status == WINDOW_SERVING);
    CHECK(windows[1].currentRequestId == 3);
    CHECK(windows[1].completedCount == 1);
    CHECK(windows[1].busyTicks == 72);
    /* 再推进 6 分钟：id3 于 tick 144 完成；W1 整段保持 PAUSED，暂停计时增加 72。 */
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 144);
    CHECK(request_at(3)->state == REQ_STATE_DONE);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(windows[0].busyTicks == 72);
    CHECK(windows[0].pausedTicks == 72);
    CHECK(windows[1].status == WINDOW_IDLE);
    CHECK(windows[1].completedCount == 2);
    CHECK(windows[1].busyTicks == 144);
    /* 恢复暂停的 W1：PAUSED→IDLE，但此时已无等待请求，两窗口都空闲。 */
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[1].status == WINDOW_IDLE);
}

/* 测试场景 T15 的边界：窗口正在办理且没有别的可用窗口时，待生效暂停
 * 对等待请求的改派结果（规则 3.3、3.4）。
 *
 * 构造：先把 W2 暂停（无窗口可接单），t=0 录入 3 条 SOCIAL 并调度：
 * W1 开始办理 id1，id2、id3 因 W2 不可用而排到 W1 队列（windowId=0）。
 * 对 W1 执行暂停 → W1 pausePending=1；W1 自己不再接收新分配，W2 又是 PAUSED，
 * 所以 id2、id3 没有候选窗口，windowId 被清为 -1（退回未分配池），状态仍 WAITING。
 * 取消待生效暂停（恢复 W1）后再次调度，W1 重新成为候选且是唯一候选，
 * id2、id3 又都被分配回 W1（windowId=0），因 W1 仍在办理 id1 而继续 WAITING。
 * 验证：没有备选窗口时“解除分配”是真正的 -1，而不是留在原窗口；
 * 取消暂停后调度可以恢复原来的分配，且不会启动新业务。 */
static void test_pending_pause_without_alternative(void)
{
    state_reset();
    CHECK(window_pause(1) == 1);
    CHECK(windows[1].status == WINDOW_PAUSED);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 2);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 1);
    CHECK(request_at(2)->windowId == 0);
    CHECK(request_at(3)->windowId == 0);
    CHECK(window_pause(0) == 1);
    CHECK(windows[0].pausePending == 1);
    CHECK(request_at(2)->windowId == -1);
    CHECK(request_at(3)->windowId == -1);
    CHECK(window_resume(0) == 1);
    CHECK(windows[0].pausePending == 0);
    CHECK(request_at(2)->windowId == 0);
    CHECK(request_at(3)->windowId == 0);
    CHECK(request_at(2)->state == REQ_STATE_WAITING);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
}

/* 测试场景：窗口分配规则中的“工作量最小、队列长度最小、窗口编号最小”
 * 以及窗口技能限制（规则 3.1、3.4）。
 *
 * 第一段（技能与负载）：
 * - t=0 录入 3 条 SOCIAL 后调度：id1→W1、id2→W2（负载相同时窗口号小者优先），
 *   id3 预分配 W1 排队；
 * - 新请求 id4 通过 req_add 录入后、调度前 windowId 必须仍为 -1（只有调度才分配）；
 *   调度后 W2 只有 72 tick 剩余业务，小于 W1 的 72+72，故 id4 分给 W2；
 * - id5 为 MEDICAL：W4 无该技能，W3 空闲且负载为 0，故分给 W3 并立即开始办理，
 *   0 tick 开始、96 tick 结束（MEDICAL 8 分钟）；
 * - id6 为 SOCIAL：W1 与 W2 工作量同为 144、队列长度同为 1，按窗口号选 W1 排队。
 * 第二段（工作量相同看队列长度）：
 * - 手工构造 W1 办理 SOCIAL(id1，剩 72)、W2 办理 HOUSEHOLD(id2，剩 144)，
 *   W1 已排着 id3(SOCIAL)；W1 工作量 72+72=144、队列 1 条，
 *   W2 工作量 144、队列 0 条；新请求 id4(SOCIAL) 应分给队列更短的 W2，
 *   即使 W2 编号更大；两个窗口的当前请求不得被改变。 */
static void test_allocation_rules(void)
{
    int id;

    state_reset();
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 2);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(request_at(1)->state == REQ_STATE_SERVING);
    CHECK(request_at(1)->windowId == 0);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->windowId == 1);
    CHECK(request_at(3)->state == REQ_STATE_WAITING);
    CHECK(request_at(3)->windowId == 0);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(windows[1].currentRequestId == 2);
    id = add_request(REQ_TYPE_SOCIAL, 0, 1);
    CHECK(id == 4);
    CHECK(request_at(4)->windowId == -1);
    CHECK(request_at(4)->state == REQ_STATE_WAITING);
    schedule_dispatch();
    CHECK(request_at(4)->windowId == 1);
    /* id5 是 MEDICAL：只有 W1、W2、W3 有技能，其中 W3 下标 2 空闲且负载为 0，故应分给 W3。 */
    id = add_request(REQ_TYPE_MEDICAL, 0, 1);
    CHECK(id == 5);
    schedule_dispatch();
    CHECK(request_at(5)->state == REQ_STATE_SERVING);
    CHECK(request_at(5)->windowId == 2);
    CHECK(request_at(5)->serviceStartTick == 0);
    CHECK(request_at(5)->finishTick == 96);
    CHECK(windows[2].status == WINDOW_SERVING);
    CHECK(windows[2].currentRequestId == 5);
    /* id6 为 SOCIAL：W1 与 W2 当前工作量均为 144、队列长度相同，按窗口编号取 W1。 */
    id = add_request(REQ_TYPE_SOCIAL, 0, 1);
    CHECK(id == 6);
    schedule_dispatch();
    CHECK(request_at(6)->windowId == 0);
    CHECK(request_at(6)->state == REQ_STATE_WAITING);

    /* 工作量相同看队列长度：W1 工作量 = 72（当前请求剩余）+ 72（排队 id3）= 144、
     * 队列 1 条；W2 工作量 = 144（剩余 HOUSEHOLD）、队列 0 条。
     * 因此即使 W2（数组下标 1）编号更大，id4 仍应分给队列更短的 W2。 */
    state_reset();
    nowTick = 0;
    windows[0].status = WINDOW_SERVING;
    windows[0].currentRequestId = 1;
    windows[1].status = WINDOW_SERVING;
    windows[1].currentRequestId = 2;
    set_serving_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0, 0, 72);
    set_serving_request(1, 2, REQ_TYPE_HOUSEHOLD, 0, 1, 1, 0, 144);
    set_waiting_request(2, 3, REQ_TYPE_SOCIAL, 0, 1, 0);
    requestCount = 3;
    nextRequestId = 4;
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 4);
    schedule_dispatch();
    CHECK(request_at(4)->state == REQ_STATE_WAITING);
    CHECK(request_at(4)->windowId == 1);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(windows[1].currentRequestId == 2);
}

/* 测试场景 T4 / T21：S1 等待老化只影响同一窗口 WAITING 请求的取用顺序
 * （规则 3.5 最后一段与第 8 节）。
 *
 * 构造与预期均只涉及一个空闲窗口 W1（下标 0）和两条同类型 SOCIAL 请求：
 * 1. t=0，id1(原始紧急度 1) 与 id2(原始紧急度 2) 同时到达：尚无老化，
 *    req_precedes(2,1)=1、req_precedes(1,2)=0；调度取走紧急度更高的 id2，
 *    id2 在 0 tick 开始、72 tick 结束，id1 继续 WAITING 且仍预分配 W1。
 * 2. t=120（刚好 10 分钟）：id1 到达 0、已等 120 tick，有效紧急度升为 2；
 *    id2 到达 120、未等待，有效紧急度仍为 2。二者有效等级相同，按到达时间
 *    早者优先，id1 排在 id2 前；调度取走 id1（120 开始、192 结束）。
 *    断言 id1 的原始 urgency 仍是 1，说明老化不回写原值。
 * 3. t=119（未满 10 分钟）：id1 只等了 119 tick，有效等级仍为 1；id2 到达 108、
 *    原始等级 2，故 id2 优先（要求整数除法只对“满 120 tick”进位）；
 *    调度取走 id2（119 开始、191 结束），id1 继续等待。
 * 通过 req_effective_urgency() 与 req_precedes() 双重验证取请求排序。 */
static void test_aging_rules(void)
{
    state_reset();
    nowTick = 0;
    windows[0].status = WINDOW_IDLE;
    windows[0].currentRequestId = -1;
    windows[0].pausePending = 0;
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0);
    set_waiting_request(1, 2, REQ_TYPE_SOCIAL, 0, 2, 0);
    requestCount = 2;
    nextRequestId = 3;
    CHECK(req_precedes(2, 1) == 1);
    CHECK(req_precedes(1, 2) == 0);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 2);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->serviceStartTick == 0);
    CHECK(request_at(2)->finishTick == 72);
    CHECK(request_at(2)->urgency == 2);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(request_at(1)->windowId == 0);

    /* 场景 2：tick 120，id1 等满 10 分钟，与刚到、原始加急的 id2 有效等级相同，按到达时间早者优先。 */
    state_reset();
    nowTick = 120;
    windows[0].status = WINDOW_IDLE;
    windows[0].currentRequestId = -1;
    windows[0].pausePending = 0;
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0);
    set_waiting_request(1, 2, REQ_TYPE_SOCIAL, 120, 2, 0);
    requestCount = 2;
    nextRequestId = 3;
    CHECK(req_effective_urgency(1) == 2);
    CHECK(req_effective_urgency(2) == 2);
    CHECK(req_precedes(1, 2) == 1);
    CHECK(req_precedes(2, 1) == 0);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 1);
    CHECK(request_at(1)->state == REQ_STATE_SERVING);
    CHECK(request_at(1)->serviceStartTick == 120);
    CHECK(request_at(1)->finishTick == 192);
    CHECK(request_at(1)->urgency == 1);
    CHECK(request_at(2)->state == REQ_STATE_WAITING);
    CHECK(request_at(2)->windowId == 0);

    /* 场景 3：tick 119，id1 还差 1 tick 才满 10 分钟，不升级，id2 仍凭原始等级 2 优先。 */
    state_reset();
    nowTick = 119;
    windows[0].status = WINDOW_IDLE;
    windows[0].currentRequestId = -1;
    windows[0].pausePending = 0;
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, 0);
    set_waiting_request(1, 2, REQ_TYPE_SOCIAL, 108, 2, 0);
    requestCount = 2;
    nextRequestId = 3;
    CHECK(req_effective_urgency(1) == 1);
    CHECK(req_effective_urgency(2) == 2);
    CHECK(req_precedes(2, 1) == 1);
    CHECK(req_precedes(1, 2) == 0);
    schedule_dispatch();
    CHECK(windows[0].currentRequestId == 2);
    CHECK(request_at(2)->state == REQ_STATE_SERVING);
    CHECK(request_at(2)->serviceStartTick == 119);
    CHECK(request_at(2)->finishTick == 191);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
}

/* 测试场景 T21 的封顶边界：有效紧急程度的升级节奏与上限（规则 3.5）。
 *
 * 白盒构造一条到达 tick 0、原始紧急度 1、未分配窗口的 WAITING 请求，
 * 只改变 nowTick 调用 req_effective_urgency()：
 * - nowTick=119：等了 119 tick（9 分 55 秒），不足一个完整的 10 分钟，等级 1；
 * - nowTick=120：满 10 分钟，等级 2；
 * - nowTick=239：仍只有一个完整的 120 tick 区间，等级保持 2；
 * - nowTick=240：满 20 分钟，等级升到 3（MAX_URGENCY）；
 * - nowTick=10000：有效等级封顶仍为 3，不会超过上限；
 * - 全程原始 urgency 保持 1，老化只读不写。
 * 注意：这里直接调用老化函数而不经过超时流程，仅验证升级公式本身。 */
static void test_aging_cap(void)
{
    state_reset();
    set_waiting_request(0, 1, REQ_TYPE_SOCIAL, 0, 1, -1);
    requestCount = 1;
    nextRequestId = 2;
    nowTick = 119;
    CHECK(req_effective_urgency(1) == 1);
    nowTick = 120;
    CHECK(req_effective_urgency(1) == 2);
    nowTick = 239;
    CHECK(req_effective_urgency(1) == 2);
    nowTick = 240;
    CHECK(req_effective_urgency(1) == 3);
    nowTick = 10000;
    CHECK(req_effective_urgency(1) == 3);
    CHECK(request_at(1)->urgency == 1);
}

/* 测试场景 T22（与 T16 的超时顺序相关）：等待老化只改排序，
 * 不会让请求绕过 30 分钟超时（规则 3.5、3.6；tick 顺序第 3 步先于第 4 步）。
 *
 * 构造：t=0 先暂停 W1、W2（此时没有可用窗口接单），录入一条到达 0、
 * 原始紧急度 1 的 SOCIAL 请求。由于无候选窗口，请求保持 WAITING、
 * windowId=-1，记录原始 urgency 仍为 1。
 * 1. 推进 29 分钟到 tick 348：请求仍未满 30 分钟，继续 WAITING；
 *    此时有效紧急度 = min(3, 1 + 348/120) = 3，说明老化可以升到上限，
 *    但原始 urgency 仍为 1。两暂停窗口的 pausedTicks 各累计到 348。
 * 2. 再推进 1 分钟到 tick 360：到达 30 分钟阈值，超时检查先于调度把请求
 *    置为 TIMEOUT，windowId/服务起止 tick 保持 -1；窗口 0、1 pausedTicks=360，
 *    窗口 2 一直空闲。即使有效紧急度已达 3 也不会被调度去办理。
 * 3. 恢复 W1、W2 后再推进 1 分钟到 tick 372：请求仍为 TIMEOUT，
 *    不会被重新分配或“复活”；两窗口回到 IDLE。
 * 说明：sim_advance_minutes 内部按固定 tick 顺序执行，无需保存快照。 */
static void test_aging_does_not_bypass_timeout(void)
{
    state_reset();
    CHECK(window_pause(0) == 1);
    CHECK(window_pause(1) == 1);
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(request_at(1)->windowId == -1);
    CHECK(sim_advance_minutes(29) == 348);
    CHECK(nowTick == 348);
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(req_effective_urgency(1) == 3);
    CHECK(request_at(1)->urgency == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 360);
    CHECK(request_at(1)->state == REQ_STATE_TIMEOUT);
    CHECK(request_at(1)->windowId == -1);
    CHECK(request_at(1)->serviceStartTick == -1);
    CHECK(request_at(1)->finishTick == -1);
    CHECK(windows[0].status == WINDOW_PAUSED);
    CHECK(windows[0].pausedTicks == 360);
    CHECK(windows[1].pausedTicks == 360);
    CHECK(windows[2].status == WINDOW_IDLE);
    CHECK(window_resume(0) == 1);
    CHECK(window_resume(1) == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 372);
    CHECK(request_at(1)->state == REQ_STATE_TIMEOUT);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[1].status == WINDOW_IDLE);
}

/* 测试场景：收厅后调度被冻结的保护（规则 2、5.2）。
 *
 * 构造：t=0 录入一条 SOCIAL 请求后，手工置 dayClosed=1（不经过真实收厅流程），
 * 再直接调用 schedule_dispatch()。预期请求保持 WAITING、windowId=-1，
 * 空闲的 W1 也不开始办理——收厅后内存状态不再变化，调度函数必须直接返回。
 * 测试末尾把 dayClosed 复位为 0，保持全局状态干净。 */
static void test_dispatch_guard_when_closed(void)
{
    state_reset();
    CHECK(add_request(REQ_TYPE_SOCIAL, 0, 1) == 1);
    dayClosed = 1;
    schedule_dispatch();
    CHECK(request_at(1)->state == REQ_STATE_WAITING);
    CHECK(request_at(1)->windowId == -1);
    CHECK(windows[0].status == WINDOW_IDLE);
    dayClosed = 0;
}

/* 测试入口：依次运行 8 个测试场景，最后输出检查总数与失败数，
 * 返回 0 表示全部通过、1 表示存在失败。测试名仅用于输出统计。 */
int main(void)
{
    test_window_transitions();
    test_pending_pause_cancel_and_effective();
    test_pending_pause_without_alternative();
    test_allocation_rules();
    test_aging_rules();
    test_aging_cap();
    test_aging_does_not_bypass_timeout();
    test_dispatch_guard_when_closed();
    return test_finish("Window and scheduling tests");
}
