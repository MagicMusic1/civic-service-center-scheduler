#include "bank.h"

/*
 * schedule.c - 业务请求的窗口分配与开始办理（成员 B；规则冻结书 v1.1 第 3.4、
 * 3.5 节，以及第 5.1 节 tick 第 4 步）
 *
 * 【总体流程】schedule_dispatch() 一轮固定做两件事，顺序不能颠倒：
 *   第一步“分配”（规则 3.4）：按 id 升序检查每个请求；对仍未分配（windowId==-1）
 *     的 WAITING 请求，从候选窗口中选 (工作量最小, 队列长度最小, 窗口编号最小)
 *     的一个，把请求预分配给它（只改 windowId，请求仍是 WAITING）。
 *   第二步“开始办理”（规则 3.5）：按 W1..W4 顺序检查每个 IDLE 窗口，从分配给
 *     它的 WAITING 请求中按 (有效紧急程度高, arrivalTick 早, id 小) 取一条，
 *     置为 SERVING 并记录 serviceStartTick / finishTick，窗口转为 SERVING。
 * 先分配再开始办理：这样刚录入或被窗口释放的请求，在同一轮里就能被分配并
 * 立即开始办理。注意本轮总是先把所有请求分配完，再进入“开始办理”，所以窗口
 * 开始办理后新增的剩余服务时间不会影响本轮更早的分配，而是在后续调度轮次
 * （下一次请求录入、成功的窗口命令或 tick 调度）中计入工作量，影响后面的选择。
 *
 * 【工作量与队列长度】（窗口分配的比较关键字，规则 3.4）
 *   工作量 = 当前正在办理请求的剩余 tick（finishTick - nowTick，负值按 0 处理）
 *          + 该窗口所有已分配且 WAITING 请求的 durationTick 之和；
 *   队列长度 = 该窗口已分配且 WAITING 的请求条数（不含正在办理的那一条）。
 *   空闲窗口两者均为 0。尚未分配（windowId==-1）的请求不属于任何窗口，不参与
 *   任何窗口的工作量/队列长度统计。工作量和队列长度按“当前时刻”计算：每分配
 *   一条请求，目标窗口的这两项随之变化，下一条请求看到的是更新后的值。
 *
 * 【候选窗口】（规则 3.4 第 1 条）
 *   技能包含该业务类型（req_window_can_serve）、状态为 IDLE 或 SERVING、
 *   且 pausePending==0。PAUSED、MAINTENANCE 以及暂停待生效的 SERVING 窗口
 *   都不能成为候选。没有候选时请求保持 windowId==-1，等待下一次调度再试。
 *
 * 【平局规则】
 *   1) 工作量小者优先；2) 工作量相同则队列长度小者优先；3) 仍相同则窗口编号
 *   小者优先——实现上按 0..3 升序扫描，且只在“严格更小”时替换当前最优，
 *   因此并列时先遇到的小号窗口自然胜出（第 3 关键字不需要单独的判断）。
 *
 * 【有效紧急程度与等待老化】（规则 3.5 与 S1）
 *   有效紧急程度 = min(3, urgency + (nowTick - arrivalTick) / 120)，整数除法，
 *   即等待每满 10 分钟（120 tick）加 1，封顶 3。老化只用于“同一窗口取请求”的
 *   排序（由 req_precedes / req_effective_urgency 实现，不改写原始 urgency），
 *   不参与分配窗口（规则 3.4 不看紧急程度）、不抢占正在办理的请求，也不影响
 *   超时判定（超时由 sim.c 的 req_timeout_waiting 在调度之前完成）。
 *
 * 【调用时机与副作用】
 *   本函数不推进时间、不保存快照（规则 5.2：内部步骤函数不保存）。调用者：
 *   sim.c 在每个 tick 的第 4 步（超时检查之后）、请求成功录入后，以及每条成功的
 *   窗口命令之后。收厅（dayClosed=1）后直接返回，不再分配或开始办理。
 *   日志 REQ_ASSIGN / REQ_START 由本文件写出。
 */

/* window_remaining_service - 窗口正在办理请求的剩余 tick 数。
 * 参数：windowId 窗口下标 0..3（调用方保证合法）。
 * 返回值：仅当窗口状态为 SERVING 且 currentRequestId >= 0、且能在请求表中按 id
 *   找到该请求时，返回 finishTick - nowTick；若剩余值 <= 0 或上述任一条件不满足
 *   （空闲、未在办理、引用不一致等防御情形），返回 0，保证结果非负。
 * 为什么按 id 而非数组下标查找：请求表按录入/加载情况存放，id 与数组下标不保证
 *   相同，按 id 查找才与“currentRequestId 保存请求 id”的接口约定一致。
 * 只读，不改变任何状态。该值只用于工作量计算，不用于推进业务结束（结束由
 *   window_complete_services 按 finishTick 判定）。 */
static int window_remaining_service(int windowId)
{
    const ServiceWindow *win = &windows[windowId];
    const Request *request;
    int remaining;

    if (win->status != WINDOW_SERVING || win->currentRequestId < 0) {
        return 0;
    }
    request = 0;
    {
        int i;
        for (i = 0; i < requestCount; ++i) {
            if (requests[i].id == win->currentRequestId) {
                request = &requests[i];
                break;
            }
        }
    }
    if (request == 0) {
        return 0;
    }
    remaining = request->finishTick - nowTick;
    return remaining > 0 ? remaining : 0;
}

/* window_waiting_count - 统计某窗口已分配且仍在等待的请求条数（队列长度）。
 * 参数：windowId 窗口下标 0..3。返回值：state==WAITING 且 windowId==windowId 的
 *   请求条数；只数等待中的，不含正在办理（SERVING）的那一条，也不含已分配后
 *   超时/完成/未分配/属于其他窗口的请求。
 * 用途：窗口分配的第 2 个比较关键字，以及 REQ_ASSIGN 日志里的 queue=。
 * 只读，遍历整个请求表。 */
static int window_waiting_count(int windowId)
{
    int i;
    int count = 0;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            requests[i].windowId == windowId) {
            count++;
        }
    }
    return count;
}

/* window_workload - 计算某窗口的“工作量”（窗口分配的第 1 个比较关键字）。
 * 参数：windowId 窗口下标 0..3。
 * 返回值： 正在办理请求的剩余 tick（window_remaining_service）
 *        + 该窗口已分配且 WAITING 的请求的 durationTick 之和。
 *   不包含未分配请求、其他窗口的请求，也不包含 DONE / TIMEOUT 请求。
 *   窗口为 IDLE 时剩余服务为 0，若无等待请求则工作量为 0。
 * 为什么这样定义：规则 3.4 把工作量定义为“当前正在办理请求的剩余时间 + 已排队
 *   请求的预计办理时间”，用它估计该窗口还要多久才能轮到新请求，以平衡各窗口
 *   的负担。只读，不改变任何状态。 */
static int window_workload(int windowId)
{
    int i;
    int load = window_remaining_service(windowId);

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            requests[i].windowId == windowId) {
            load += requests[i].durationTick;
        }
    }
    return load;
}

/* window_eligible - 判断某窗口能否作为业务类型 type 的候选窗口。
 * 参数：windowId 窗口下标 0..3；type 业务类型（REQ_TYPE_*）。
 * 返回值：1 = 可候选；0 = 不可候选。
 * 三项条件必须同时满足（规则 3.4 第 1 条）：
 *   1. 状态为 IDLE 或 SERVING（PAUSED / MAINTENANCE 不可，且 SERVING 的窗口
 *      可以继续接排队请求，只是要计入工作量）；
 *   2. pausePending == 0（待生效暂停的 SERVING 窗口不再接新分配）；
 *   3. 窗口技能包含该业务类型（req_window_can_serve，按 W1..W4 各自技能表）。
 * 只读；不做工作量计算，也不考虑请求的紧急程度或到达时间。 */
static int window_eligible(int windowId, int type)
{
    const ServiceWindow *win = &windows[windowId];

    if (win->status != WINDOW_IDLE && win->status != WINDOW_SERVING) {
        return 0;
    }
    if (win->pausePending) {
        return 0;
    }
    return req_window_can_serve(type, windowId);
}

/* find_best_window - 为业务类型 type 选出当前最佳候选窗口（规则 3.4 第 2、3 条）。
 * 参数：type 业务类型（0..3）。
 * 返回值：窗口下标 0..3；没有任何合格候选时返回 -1（调用方令请求保持未分配）。
 * 选择规则：在 window_eligible() 合格的窗口中，依次比较
 *   (工作量最小, 队列长度最小, 窗口编号最小)。
 * 实现：按窗口编号 0..3（即 W1..W4）升序扫描；best<0 时接受第一个合格窗口；
 *   之后仅当 load 严格小于 bestLoad，或 load 相等且 queue 严格小于 bestQueue 时
 *   才替换。因此 load 与 queue 都相同时会保留先遇到的小编号窗口，这就是平局
 *   规则的第 3 关键字。
 * 注意：工作量与队列长度在每次调用时即时计算，分配是一条一条进行的，所以同一轮
 *   调度中后面请求看到的负载已经包含前面刚分配的请求。只读。 */
static int find_best_window(int type)
{
    int best = -1;
    int bestLoad = 0;
    int bestQueue = 0;
    int w;

    for (w = 0; w < WINDOW_COUNT; ++w) {
        int load;
        int queue;

        if (!window_eligible(w, type)) {
            continue;
        }
        load = window_workload(w);
        queue = window_waiting_count(w);
        if (best < 0 || load < bestLoad ||
            (load == bestLoad && queue < bestQueue)) {
            best = w;
            bestLoad = load;
            bestQueue = queue;
        }
        /* 工作量与队列长度都相等时不替换：按窗口编号升序扫描，先遇到的小编号窗口获胜。 */
    }
    return best;
}

/* choose_next_for_window - 从某窗口的等待队列中选出下一条要办理的请求（规则 3.5）。
 * 参数：windowId 窗口下标 0..3。
 * 返回值：被选中请求的 id；该窗口没有 WAITING 请求时返回 -1。
 * 选择规则：只在本窗口名下（windowId 匹配）的 WAITING 请求中比较，排序关键字为
 *   有效紧急程度高 -> arrivalTick 早 -> id 小，具体比较交给 req_precedes()。
 *   有效紧急程度由 req_effective_urgency() 按当前 nowTick 计算（等待每满 120 tick
 *   加 1，封顶 MAX_URGENCY=3），不修改请求原始的 urgency 字段。
 * 为什么老化只在这里生效：按规则 3.5，老化只影响“同一窗口取请求”的顺序，
 *   既不改变分配窗口的结果，也不抢占正在办理的请求，更不影响超时判定。
 * 实现：线性扫描，bestId 保存当前最优；用 req_precedes(候选id, bestId) 判断是否
 *   应替换，最终得到排序最靠前的一条。只读。 */
static int choose_next_for_window(int windowId)
{
    int bestId = -1;
    int i;

    for (i = 0; i < requestCount; ++i) {
        const Request *request = &requests[i];

        if (request->state != REQ_STATE_WAITING ||
            request->windowId != windowId) {
            continue;
        }
        if (bestId < 0 || req_precedes(request->id, bestId)) {
            bestId = request->id;
        }
    }
    return bestId;
}

/* find_request - 按 id 在请求表中查找请求。
 * 参数：id 请求编号（成功录入时从 1 开始递增分配）。
 * 返回值：指向 requests[] 中对应元素的指针；找不到时返回 0（空指针）。
 * 只读查找，不检查状态。用 id 而不是下标定位，因为请求表顺序与 id 不保证一一
 *   对应（例如加载的快照或测试构造的数据）。 */
static Request *find_request(int id)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return 0;
}

/* schedule_dispatch - 执行一轮“预分配 + 开始办理”（规则 3.4、3.5，tick 第 4 步）。
 * 参数：无。返回值：无。
 * 前置守卫：dayClosed 为 1 时直接返回（收厅后不再分配或开始新业务；正常收厅时
 *   也不存在未完成的请求）。
 *
 * 第 1 段：按 id 升序分配所有未分配的 WAITING 请求。
 *   循环变量 i 从 1 到 nextRequestId-1，而不是遍历数组下标，是为了严格按请求
 *   id 升序处理（规则 3.4 要求“按 id 升序逐条”）；find_request(i)==0 表示该 id
 *   不存在（空洞），跳过；不是 WAITING 或 windowId != -1（已有预分配）的请求
 *   也跳过——这里不会改派已经分配给某窗口的请求，改派只发生在窗口不可用时由
 *   window.c 的 window_release_waiting() 把 windowId 置回 -1 之后。
 *   对每条未分配请求调用 find_best_window()：返回 -1 表示暂无候选窗口，保持
 *   windowId=-1，等下一次调度再试；否则写入 windowId 并记 REQ_ASSIGN 日志。
 *   注意日志中的 workload 与 queue 是“分配完成之后”的即时值（已包含刚分到的
 *   这条请求），用于观察分配时的负载与平局情况。
 *
 * 第 2 段：让每个 IDLE 窗口开始办理一条请求。
 *   按窗口编号 0..3（W1..W4）顺序扫描；只处理 status==IDLE 且 pausePending==0
 *   的窗口（正常 IDLE 时 pausePending 应为 0，这里显式检查是防御）。
 *   choose_next_for_window() 返回 -1 表示该窗口没有等待请求，跳过；按契约
 *   请求 id 必定存在，find_request() 再找不到时只能跳过（防御分支）。
 *   选中后一次性完成开始办理：
 *     - 请求 state = SERVING；
 *     - serviceStartTick = nowTick（审计的等待时间 = serviceStartTick - arrivalTick）；
 *     - finishTick = nowTick + durationTick（按业务类型的固定办理时长，不随机）；
 *     - 窗口 status = SERVING、pausePending = 0、currentRequestId = 请求 id；
 *     - 记 REQ_START 日志。
 *   每个 IDLE 窗口在一轮调度中最多开始一条；其余等待请求继续排队，等该窗口
 *   办完（window_complete_services 转回 IDLE）后的后续调度。已经在 SERVING 的
 *   窗口不在这里取新请求，但仍可作为后续分配的候选，其工作量包含剩余服务时间。
 *
 * 副作用：修改 requests[].state / windowId / serviceStartTick / finishTick，
 *   修改 windows[].status / pausePending / currentRequestId；写 REQ_ASSIGN、
 *   REQ_START 日志。不推进 nowTick，不调度超时（由 sim.c 负责），不保存快照。 */
void schedule_dispatch(void)
{
    int i;
    int w;

    if (dayClosed) {
        return;
    }

    /* 按请求 id 升序，把所有尚未分配的 WAITING 请求预分配给最佳候选窗口。 */
    for (i = 1; i < nextRequestId; ++i) {
        Request *request = find_request(i);
        int windowId;

        if (request == 0 || request->state != REQ_STATE_WAITING ||
            request->windowId != -1) {
            continue;
        }
        windowId = find_best_window(request->type);
        if (windowId < 0) {
            continue;
        }
        request->windowId = windowId;
        log_event("REQ_ASSIGN id=%d window=W%d workload=%d queue=%d",
                  request->id, windowId + 1,
                  window_workload(windowId), window_waiting_count(windowId));
    }

    /* 让每个空闲且无待生效暂停的窗口，按老化后的优先级开始办理一条等待请求。 */
    for (w = 0; w < WINDOW_COUNT; ++w) {
        ServiceWindow *win = &windows[w];
        int requestId;
        Request *request;

        if (win->status != WINDOW_IDLE || win->pausePending) {
            continue;
        }
        requestId = choose_next_for_window(w);
        if (requestId < 0) {
            continue;
        }
        request = find_request(requestId);
        if (request == 0) {
            continue;
        }
        request->state = REQ_STATE_SERVING;
        request->serviceStartTick = nowTick;
        request->finishTick = nowTick + request->durationTick;
        win->status = WINDOW_SERVING;
        win->pausePending = 0;
        win->currentRequestId = request->id;
        log_event("REQ_START id=%d window=W%d serviceStartTick=%d finishTick=%d",
                  request->id, w + 1, request->serviceStartTick, request->finishTick);
    }
}
