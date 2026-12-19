#include "bank.h"
#include <stdio.h>

/*
 * request.c —— 顾客业务请求的类型/状态查询、等待老化排序、录入校验、
 * tick 步骤（到点释放、等待超时）、请求列表与请求管理子菜单（负责人：A）。
 *
 * 业务口径（《规则冻结_v1.1.md》第 3 节）：
 *   - 业务类型与办理时长固定：SOCIAL=72、MEDICAL=96、HOUSEHOLD=144、
 *     ENTERPRISE=180 tick（1 tick = 5 秒）；预计办理时长就是实际办理时长；
 *   - 请求只能新增，不能修改、撤销或插队；状态迁移只有
 *     SCHEDULED→WAITING→SERVING→DONE 以及 WAITING→TIMEOUT；
 *   - 录入校验顺序固定：收厅/18:00 → 字段合法（类型、紧急程度、到达时间为整分钟）
 *     → 到达时间范围 → 记录上限；失败不改状态、不消耗 id，并记日志；
 *   - S1 等待老化只影响“同一窗口取 WAITING 请求”的排序：有效紧急程度 =
 *     min(3, urgency + 等待满 10 分钟的次数)，不改写原始 urgency，不影响分配/超时；
 *   - 本文件所有函数都不保存快照：录入成功后由 req_menu 负责调度与保存，
 *     req_release_due / req_timeout_waiting 由 sim.c 在 tick 循环中调用且不保存。
 */

#define REQ_SHORT_BUFFER 16   /* 列表里 HH:MM 文本的缓冲区长度 */
#define REQ_WINDOW_BUFFER 16  /* 列表里窗口文本（如 W1）的缓冲区长度 */

/* 按请求编号在请求表中线性查找。
 * 参数：id 请求编号（任意整数）。
 * 返回：指向请求表中对应记录的指针；找不到返回 NULL。
 * 只读；返回的指针指向共享请求表内部，调用方不得越界或删除记录。 */
static Request *req_find(int id)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].id == id) {
            return &requests[i];
        }
    }
    return NULL;
}

/* 记录一条请求录入被拒绝的日志（事件名 REQ_REJECT）。
 * 参数：reason 英文原因码字符串（CLOSED/INPUT/TIME/FULL）；
 *       type、arrivalTick、urgency 为原始录入参数，便于审计追查。
 * 副作用：只追加 data/run.log，不修改任何业务状态；日志失败由 storage.c 报错。 */
static void req_log_reject(const char *reason, int type, int arrivalTick, int urgency)
{
    log_event("REQ_REJECT reason=%s type=%d arrivalTick=%d urgency=%d",
              reason, type, arrivalTick, urgency);
}

/* 把 tick 格式化成 HH:MM（只到分钟），用于请求列表的到达时间显示。
 * 参数：tick 虚拟时间；buffer 输出缓冲区；size 缓冲区容量。
 * 返回：无。tick < 0 时写入 "--:--"；否则以 08:00 为基准加 tick*5 秒换算。
 * 只写调用方缓冲区，不修改业务状态。 */
static void req_format_hm(int tick, char *buffer, int size)
{
    int totalSeconds;
    int hour;
    int minute;

    if (tick < 0) {
        snprintf(buffer, (size_t)size, "--:--");
        return;
    }
    totalSeconds = OPEN_TIME_SECONDS + tick * SECONDS_PER_TICK;
    hour = totalSeconds / 3600;
    minute = (totalSeconds % 3600) / 60;
    snprintf(buffer, (size_t)size, "%02d:%02d", hour, minute);
}

/* 把 req_add 的返回码翻译成给用户看的英文原因说明（仅界面显示用）。
 * 参数：code req_add 返回的负值错误码。
 * 返回：静态字符串；未知错误码返回 "unknown error"。只读，不改状态。 */
static const char *req_error_text(int code)
{
    switch (code) {
    case REQ_ERR_INPUT:
        return "invalid type, urgency, or arrival time (not a multiple of 12 ticks)";
    case REQ_ERR_CLOSED:
        return "new requests are closed (at/after 18:00 or after closing)";
    case REQ_ERR_TIME:
        return "arrival time must be at or after the current time and not after 18:00";
    case REQ_ERR_FULL:
        return "request table is full (limit 500)";
    default:
        return "unknown error";
    }
}

/* 判断 type 是否为四种冻结业务类型之一（0..3）。
 * 参数：type 任意整数。返回：1 合法，0 非法（含 REQ_TYPE_COUNT）。 */
int req_type_valid(int type)
{
    return (type >= REQ_TYPE_SOCIAL && type < REQ_TYPE_COUNT) ? 1 : 0;
}

/* 返回业务类型对应的办理时长（tick）。
 * 参数：type 业务类型。返回：SERVICE_TICKS_* 常量之一；类型非法时返回 0。
 * 办理时长由类型唯一决定，不随机波动（规则第 3.1 节）。 */
int req_service_ticks(int type)
{
    switch (type) {
    case REQ_TYPE_SOCIAL:
        return SERVICE_TICKS_SOCIAL;
    case REQ_TYPE_MEDICAL:
        return SERVICE_TICKS_MEDICAL;
    case REQ_TYPE_HOUSEHOLD:
        return SERVICE_TICKS_HOUSEHOLD;
    case REQ_TYPE_ENTERPRISE:
        return SERVICE_TICKS_ENTERPRISE;
    default:
        return 0;
    }
}

/* 固定窗口技能表（规则第 3.1 节）：W1={SOCIAL,MEDICAL}、
 * W2={SOCIAL,MEDICAL,HOUSEHOLD}、W3={MEDICAL,HOUSEHOLD}、W4={ENTERPRISE}。
 * 用位掩码存放在本文件内的唯一技能表中，window.c 与 schedule.c 都调用本函数，
 * 避免各处重复维护一份技能表而出现不一致。
 * 参数：type 业务类型；windowId 窗口下标 0..3。
 * 返回：1 该窗口可办理该业务；0 不可办理，或 type/windowId 越界。只读。 */
int req_window_can_serve(int type, int windowId)
{
    static const int skillMask[WINDOW_COUNT] = {
        (1 << REQ_TYPE_SOCIAL) | (1 << REQ_TYPE_MEDICAL),
        (1 << REQ_TYPE_SOCIAL) | (1 << REQ_TYPE_MEDICAL) | (1 << REQ_TYPE_HOUSEHOLD),
        (1 << REQ_TYPE_MEDICAL) | (1 << REQ_TYPE_HOUSEHOLD),
        (1 << REQ_TYPE_ENTERPRISE)
    };

    if (!req_type_valid(type) || windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    return (skillMask[windowId] & (1 << type)) != 0 ? 1 : 0;
}

/* 返回业务类型的英文显示名；非法类型返回 UNKNOWN。
 * 返回指向静态字符串的指针，调用方不要修改。只读，不改状态。 */
const char *req_type_name(int type)
{
    switch (type) {
    case REQ_TYPE_SOCIAL:
        return "SOCIAL";
    case REQ_TYPE_MEDICAL:
        return "MEDICAL";
    case REQ_TYPE_HOUSEHOLD:
        return "HOUSEHOLD";
    case REQ_TYPE_ENTERPRISE:
        return "ENTERPRISE";
    default:
        return "UNKNOWN";
    }
}

/* 返回请求状态的英文显示名；非法状态返回 UNKNOWN。
 * 返回指向静态字符串的指针，调用方不要修改。只读，不改状态。 */
const char *req_state_name(int state)
{
    switch (state) {
    case REQ_STATE_SCHEDULED:
        return "SCHEDULED";
    case REQ_STATE_WAITING:
        return "WAITING";
    case REQ_STATE_SERVING:
        return "SERVING";
    case REQ_STATE_DONE:
        return "DONE";
    case REQ_STATE_TIMEOUT:
        return "TIMEOUT";
    default:
        return "UNKNOWN";
    }
}

/* 计算并返回请求的有效紧急程度（S1 等待老化，用于同窗口取请求排序）：
 *   有效值 = min(MAX_URGENCY, urgency + (nowTick - arrivalTick) / AGING_INTERVAL_TICKS)。
 * 等待每满 10 分钟（120 tick，整数除法）有效等级 +1，封顶 3；若请求到达时间
 * 晚于当前时间（理论上只可能在异常数据中出现），等待按 0 计，不会降低原等级。
 * 参数：id 请求编号。返回：有效紧急程度（1..MAX_URGENCY）；请求不存在返回 -1。
 * 只读：不改写存储的原始 urgency，不改变任何调度结果或超时判定。 */
int req_effective_urgency(int id)
{
    Request *request;
    int waitedTicks;
    int effective;

    request = req_find(id);
    if (request == NULL) {
        return -1;
    }
    waitedTicks = nowTick - request->arrivalTick;
    if (waitedTicks < 0) {
        waitedTicks = 0;
    }
    effective = request->urgency + waitedTicks / AGING_INTERVAL_TICKS;
    if (effective > MAX_URGENCY) {
        effective = MAX_URGENCY;
    }
    return effective;
}

/* 比较两个请求在同一窗口等待队列中的先后（仅用于从“分配给同一窗口的 WAITING
 * 请求”里选下一条，规则第 3.5 节）。排序键依次为：
 *   1. 有效紧急程度（高者优先，含 S1 等待老化）；
 *   2. arrivalTick（早到者优先）；
 *   3. id（小者优先）。
 * 参数：aId、bId 请求编号（可为任意整数）。
 * 返回：1 表示 a 应排在 b 前；0 表示不排在 b 前——包括 aId == bId、
 *       任一 id 不存在、或任一请求当前不是 WAITING 的情形（此时不可比较，
 *       调度方不会把它们当作合法候选）。
 * 只读：读取当前 nowTick 计算有效等级，不改写 urgency、不调整任何存储顺序。 */
int req_precedes(int aId, int bId)
{
    Request *a;
    Request *b;
    int aEffective;
    int bEffective;

    if (aId == bId) {
        return 0;
    }
    a = req_find(aId);
    b = req_find(bId);
    if (a == NULL || b == NULL ||
        a->state != REQ_STATE_WAITING || b->state != REQ_STATE_WAITING) {
        return 0;
    }

    aEffective = req_effective_urgency(aId);
    bEffective = req_effective_urgency(bId);
    if (aEffective != bEffective) {
        return (aEffective > bEffective) ? 1 : 0;
    }
    if (a->arrivalTick != b->arrivalTick) {
        return (a->arrivalTick < b->arrivalTick) ? 1 : 0;
    }
    return (a->id < b->id) ? 1 : 0;
}

/* 校验并追加一条新请求到请求表尾。
 * 参数：
 *   type        业务类型，合法范围 REQ_TYPE_SOCIAL..REQ_TYPE_ENTERPRISE；
 *   arrivalTick 到达时间（tick），必须是整分钟（12 的倍数）；等于 nowTick
 *               表示现场取号，晚于 nowTick 表示提前预约；
 *   urgency     原始紧急程度，合法范围 1..MAX_URGENCY（1 普通/2 优先/3 绿色通道）。
 * 校验顺序（规则第 3.2 节，任一失败立即返回，不改状态、不消耗 id、不调度）：
 *   1. dayClosed 或 nowTick >= ENTRY_CLOSE_TICK → REQ_ERR_CLOSED；
 *   2. 类型非法、urgency 不在 1..3、或 arrivalTick 不是 12 的倍数
 *      → REQ_ERR_INPUT；
 *   3. arrivalTick < nowTick 或 arrivalTick > ENTRY_CLOSE_TICK → REQ_ERR_TIME；
 *   4. requestCount >= MAX_REQUESTS → REQ_ERR_FULL。
 * 每次失败都会记录 REQ_REJECT 日志（原因码 CLOSED/INPUT/TIME/FULL）。
 * 成功：先取 nextRequestId 作为新 id 并自增；durationTick 由业务类型查表带出；
 * windowId=-1、serviceStartTick=-1、finishTick=-1；arrivalTick == nowTick 直接
 * 置 WAITING（现场取号），arrivalTick > nowTick 置 SCHEDULED（到点由 tick 步骤 1
 * 释放）；记录 REQ_ACCEPT 日志。返回新 id（> 0），失败返回负的 REQ_ERR_*。
 * 注意：本函数不调用 schedule_dispatch()、不保存快照；调用方（如 req_menu）在成功
 * 后必须立即调度窗口并调用一次 storage_save()。 */
int req_add(int type, int arrivalTick, int urgency)
{
    Request *request;
    int id;
    int state;

    /* 1. 收厅后或 18:00 起，两类新录入都停止。 */
    if (dayClosed || nowTick >= ENTRY_CLOSE_TICK) {
        req_log_reject("CLOSED", type, arrivalTick, urgency);
        return REQ_ERR_CLOSED;
    }
    /* 2. 字段合法性：类型、紧急程度，以及到达时间必须落在整分钟边界
     *    （nowTick 本身也在整分钟边界，因此 12 的倍数保证与时间推进粒度一致）。 */
    if (!req_type_valid(type) || urgency < 1 || urgency > MAX_URGENCY ||
        arrivalTick % TICKS_PER_MINUTE != 0) {
        req_log_reject("INPUT", type, arrivalTick, urgency);
        return REQ_ERR_INPUT;
    }
    /* 3. 到达时间范围：不能早于当前时间，也不能晚于 18:00 截止 tick。 */
    if (arrivalTick < nowTick || arrivalTick > ENTRY_CLOSE_TICK) {
        req_log_reject("TIME", type, arrivalTick, urgency);
        return REQ_ERR_TIME;
    }
    /* 4. 记录上限：表满后不再接收新请求（已完成/超时记录同样占位）。 */
    if (requestCount >= MAX_REQUESTS) {
        req_log_reject("FULL", type, arrivalTick, urgency);
        return REQ_ERR_FULL;
    }

    /* 校验全部通过后才分配 id、写入记录并自增计数；上面任一处返回都不会消耗 id。 */
    id = nextRequestId;
    state = (arrivalTick == nowTick) ? REQ_STATE_WAITING : REQ_STATE_SCHEDULED;
    request = &requests[requestCount];
    request->id = id;
    request->type = type;
    request->arrivalTick = arrivalTick;
    request->urgency = urgency;
    request->durationTick = req_service_ticks(type);
    request->state = state;
    request->windowId = -1;
    request->serviceStartTick = -1;
    request->finishTick = -1;

    requestCount++;
    nextRequestId++;
    log_event("REQ_ACCEPT id=%d type=%s arrivalTick=%d urgency=%d durationTick=%d state=%s",
              id, req_type_name(type), arrivalTick, urgency,
              request->durationTick, req_state_name(state));
    return id;
}

/* tick 步骤 1：把已到点的预约请求从 SCHEDULED 释放为 WAITING。
 * 由 sim.c 在 nowTick 自增之后调用；只处理 arrivalTick == nowTick 的 SCHEDULED 请求，
 * 改状态为 WAITING、windowId 置 -1（未分配）并记录 REQ_RELEASE 日志。
 * 已收厅直接返回。
 * 参数/返回值：无。只改内存中的请求状态并记日志；不调度、不保存快照。 */
void req_release_due(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];

        if (request->state == REQ_STATE_SCHEDULED &&
            request->arrivalTick == nowTick) {
            request->state = REQ_STATE_WAITING;
            request->windowId = -1;
            log_event("REQ_RELEASE id=%d state=WAITING", request->id);
        }
    }
}

/* tick 步骤 3：等待满 30 分钟（WAIT_TIMEOUT_TICKS = 360 tick）的 WAITING 请求超时。
 * 由 sim.c 在“结束办理”之后、“调度”之前调用。对每个 WAITING 且
 * nowTick - arrivalTick >= WAIT_TIMEOUT_TICKS 的请求：状态改 TIMEOUT、windowId 置 -1，
 * 并记录 REQ_TIMEOUT 日志。因为本步骤先于 schedule_dispatch 执行，恰好等满 30 分钟
 * 的请求不会在同一 tick 被拉去办理（S1 老化只影响排序，不能绕过超时）。
 * 已经 SERVING 的请求不在此列，不因超时中断；TIMEOUT 后不再参与调度和等待统计。
 * 已收厅直接返回。
 * 参数/返回值：无。只改内存并记日志；不调度、不保存快照。 */
void req_timeout_waiting(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];

        if (request->state == REQ_STATE_WAITING &&
            nowTick - request->arrivalTick >= WAIT_TIMEOUT_TICKS) {
            request->state = REQ_STATE_TIMEOUT;
            request->windowId = -1;
            log_event("REQ_TIMEOUT id=%d arrivalTick=%d nowTick=%d",
                      request->id, request->arrivalTick, nowTick);
        }
    }
}

/* 按纯 ASCII 表格打印请求表全部记录。
 * 列：ID、业务类型、到达时刻 HH:MM、原始紧急程度、办理分钟数、状态、窗口 W1..W4
 * （未分配显示 -）、开始时刻与结束时刻 HH:MM:SS（尚未发生显示 -）。
 * 参数/返回值：无。只读共享状态并写标准输出；不调度、不保存。 */
void req_list(void)
{
    int i;

    printf("\n--- Requests (%d total) ---\n", requestCount);
    if (requestCount == 0) {
        printf("No requests.\n");
        return;
    }
    printf("%-4s %-11s %-6s %-3s %-4s %-10s %-5s %-9s %-9s\n",
           "ID", "Type", "Arrive", "Urg", "Min", "State", "Win", "Start", "Finish");
    for (i = 0; i < requestCount; ++i) {
        const Request *request = &requests[i];
        char arrival[REQ_SHORT_BUFFER];
        char start[REQ_SHORT_BUFFER];
        char finish[REQ_SHORT_BUFFER];
        char window[REQ_WINDOW_BUFFER];

        req_format_hm(request->arrivalTick, arrival, (int)sizeof(arrival));
        /* 未开始/未结束的请求用 '-' 占位；已发生的时间用 HH:MM:SS 显示。 */
        if (request->serviceStartTick >= 0) {
            ui_format_clock(request->serviceStartTick, start, (int)sizeof(start));
        } else {
            snprintf(start, sizeof(start), "-");
        }
        if (request->finishTick >= 0) {
            ui_format_clock(request->finishTick, finish, (int)sizeof(finish));
        } else {
            snprintf(finish, sizeof(finish), "-");
        }
        /* 内部窗口下标 0..3 显示为 W1..W4；windowId=-1 表示尚未分配。 */
        if (request->windowId >= 0) {
            snprintf(window, sizeof(window), "W%d", request->windowId + 1);
        } else {
            snprintf(window, sizeof(window), "-");
        }
        /* 办理时长以分钟显示（durationTick / 12）；Urg 列显示原始 urgency，
         * 不是含等待老化的有效紧急程度。 */
        printf("%-4d %-11s %-6s %-3d %-4d %-10s %-5s %-9s %-9s\n",
               request->id, req_type_name(request->type), arrival,
               request->urgency, request->durationTick / TICKS_PER_MINUTE,
               req_state_name(request->state), window, start, finish);
    }
}

/* 请求管理子菜单（主菜单选项 1）。
 * 菜单项：1 添加请求、2 列出请求、0 返回上级；读输入遇到 EOF 直接返回。
 * 添加请求遵循冻结的命令流程：
 *   1. 若已收厅或 nowTick >= 18:00，直接提示已停止录入，不进入输入流程；
 *   2. 依次读取业务类型（1..4）、到达时间 HH:MM、紧急程度（1..3）；
 *   3. 调用 req_add(typeChoice - 1, arrivalTick, urgency)；被拒绝时只打印错误原因，
 *      不改状态、不调度、不保存；
 *   4. 成功后打印新请求编号，立即调用 schedule_dispatch()（可能让它直接开始办理或
 *      分配给窗口），重新查找该请求并打印最新状态（若已分配窗口一并显示）；
 *   5. 调用 storage_save() 保存快照；保存失败只警告并保留内存状态，
 *      留待下一次成功的状态变更再尝试保存。
 * 参数/返回值：无。通过 req_add/schedule_dispatch/storage_save 间接改变状态；
 * 输入失败（EOF）时返回上级菜单。 */
void req_menu(void)
{
    int choice;

    for (;;) {
        int typeChoice;
        int arrivalTick;
        int urgency;
        int id;
        Request *request;

        printf("\n--- Request management ---\n");
        printf("1. Add request\n");
        printf("2. List requests\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 2, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 2) {
            req_list();
            continue;
        }

        /* 18:00 起或收厅后不再接受新请求：早于字段输入拦下，避免用户白填一遍。 */
        if (dayClosed || nowTick >= ENTRY_CLOSE_TICK) {
            printf("New requests are closed (at/after 18:00 or after closing).\n");
            continue;
        }
        printf("\nBusiness types:\n");
        printf("  1. SOCIAL     (social security, 6 min, W1/W2)\n");
        printf("  2. MEDICAL    (medical insurance, 8 min, W1/W2/W3)\n");
        printf("  3. HOUSEHOLD  (household registration, 12 min, W2/W3)\n");
        printf("  4. ENTERPRISE (enterprise services, 15 min, W4)\n");
        /* 界面编号 1..4 与 RequestType 0..3 相差 1，传入 req_add 时再减 1。 */
        if (!ui_input_range("Business type (1-4): ", 1, 4, &typeChoice)) {
            return;
        }
        if (!ui_input_time("Arrival time (HH:MM): ", &arrivalTick)) {
            return;
        }
        if (!ui_input_range("Urgency (1 normal, 2 priority, 3 green channel): ", 1, 3, &urgency)) {
            return;
        }

        id = req_add(typeChoice - 1, arrivalTick, urgency);
        if (id <= 0) {
            /* 录入被拒：req_add 已记 REQ_REJECT 日志且未改状态，这里只显示原因。 */
            printf("Request rejected: %s.\n", req_error_text(id));
            continue;
        }
        printf("Request #%d accepted.\n", id);
        /* 成功录入后立即调度一次：预约请求通常仍是 SCHEDULED，现场取号可能直接
         * 被分配窗口并开始办理。 */
        schedule_dispatch();
        request = req_find(id);
        if (request != NULL) {
            if (request->windowId >= 0) {
                printf("Current state: %s (window W%d).\n",
                       req_state_name(request->state), request->windowId + 1);
            } else {
                printf("Current state: %s.\n", req_state_name(request->state));
            }
        }
        /* 整条命令的最后一步：保存一次快照；失败只警告、不丢内存状态。 */
        if (storage_save() != 0) {
            printf("Warning: snapshot could not be saved; state remains in memory.\n");
        }
    }
}
