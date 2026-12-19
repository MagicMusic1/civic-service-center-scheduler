#include "bank.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

/*
 * tests/test_tick_order.c
 * A 模块（Member A 的 sim.c）的 tick 驱动顺序测试。
 *
 * 验证内容：
 *   - 每个 tick 内 B/C 步骤的调用顺序与次数：window_account_tick（记为 '0'，
 *     在 nowTick 自增前调用）→ window_complete_services（'2'）→
 *     schedule_dispatch（'4'）→ elevator_tick（'5'），即每 tick 序列 "0245"；
 *   - 规则规定的完整 tick 顺序为：先由 window_account_tick 按旧 nowTick 计时，
 *     再 nowTick 自增，随后依次调用 req_release_due、window_complete_services、
 *     req_timeout_waiting、schedule_dispatch、elevator_tick，最后做收厅判定；
 *     req_release_due 与 req_timeout_waiting 是 A 的真实函数、没有替身记录，
 *     因此测试用“到点已释放/已超时”和 gOrderViolations 是否仍为 0 间接验证它们
 *     排在 window_complete_services 与 schedule_dispatch 之前；
 *   - 释放、超时阈值与完成边界（到点释放、满 360 tick 超时、finishTick 到点完成）；
 *   - 18:00 无未完成工作时收厅、有未完成引导任务时延后到任务完成的那一 tick
 *     收厅（可发生在非整分钟），以及收厅后的冻结；
 *   - A 的 sim.c 在 tick 过程中写入的日志文本。
 *
 * 测试替身说明：
 *   B 的函数（window_account_tick、window_complete_services、schedule_dispatch）
 *   与 C 的函数（elevator_tick、storage_* 等）在本文件中由小型替身实现。它们只
 *   提供检查 A 的 tick 顺序、调用次数、收厅边界与日志所需的最小可观察行为，
 *   并不验证也不实现 B/C 的正式业务规则（如完整调度、暂停/维护、引导路线等）；
 *   这些替身不得复制到正式模块中。
 *
 * 编译命令（在仓库根目录执行）：
 *   gcc -std=c99 -Wall -Wextra -pedantic-errors -Iinclude ^
 *       tests\test_tick_order.c src\state.c src\ui.c src\request.c ^
 *       src\sim.c -o test_tick_order.exe
 */

/* 日志缓冲区最多保存的日志条数；达到上限后 log_event 替身会丢弃新日志。 */
#define MOCK_LOG_CAPACITY 128
/* 单条日志的最大字符数（含结尾 '\0'），足以容纳本文件检查的事件文本。 */
#define MOCK_LOG_WIDTH 220
/* 调用序列缓冲区的字节数（含结尾 '\0'）；每 tick 写 4 个字符，可覆盖 255 个 tick。 */
#define MOCK_CALL_CAPACITY 1024
/* gAccountTicks 最多记录多少个 tick 值；超出后只累加 gAccountCalls 不再记录。 */
#define MOCK_TICK_CAPACITY 256

/* 整个文件累计的断言总数与失败数；各测试共享，由 main 统一输出。 */
static int gChecks = 0;
static int gFailures = 0;

/*
 * 函数：check
 * 用途：记录一次布尔断言；失败时打印行号和表达式原文，但不中止程序。
 * 参数：
 *   condition  - 断言结果，非 0 表示成功；
 *   expression - 断言表达式文本（由 CHECK 用 #expr 生成）；
 *   line       - 调用处行号（由 CHECK 用 __LINE__ 传入）。
 * 返回值：无。
 * 副作用：gChecks 自增；失败时 gFailures 自增并打印 "FAIL line %d: %s\n"。
 */
static void check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("FAIL line %d: %s\n", line, expression);
    }
}

/* 布尔断言宏：expr 只求值一次，失败时保留表达式文本与行号。 */
#define CHECK(expr) check((expr) != 0, #expr, __LINE__)

/* 捕获到的日志文本：gLogs[i] 是第 i 条日志（最多 MOCK_LOG_CAPACITY 条），
 * gLogCount 为当前已保存的日志条数。 */
static char gLogs[MOCK_LOG_CAPACITY][MOCK_LOG_WIDTH];
static int gLogCount = 0;
/* tick 步骤调用序列，每个字符对应一次替身调用：
 * '0'=window_account_tick、'2'=window_complete_services、
 * '4'=schedule_dispatch、'5'=elevator_tick；用于核对每 tick 的 "0245" 顺序。 */
static char gCallSequence[MOCK_CALL_CAPACITY];
static int gCallLength = 0;
/* 四个替身各自被调用的次数，用来核对每个 tick 每个步骤恰好执行一次。 */
static int gAccountCalls = 0;
static int gCompleteCalls = 0;
static int gDispatchCalls = 0;
static int gElevatorCalls = 0;
/* 第 i 次调用 window_account_tick 时看到的 nowTick 值（仅记录前
 * MOCK_TICK_CAPACITY 次）。若步骤 0 确实在 nowTick++ 之前执行，则 gAccountTicks[i]==i。 */
static int gAccountTicks[MOCK_TICK_CAPACITY];
/* 顺序违例计数：
 *   - window_complete_services 在步骤 2 仍看到“SCHEDULED 且已到点”的请求，
 *     说明 req_release_due 没有先执行；
 *   - schedule_dispatch 在步骤 4 仍看到“WAITING 且已等满 360 tick”的请求，
 *     说明 req_timeout_waiting 没有先执行。
 * 正常顺序下应始终为 0。 */
static int gOrderViolations = 0;
/* 测试开关（默认 0）：为 1 时 schedule_dispatch 替身会额外模拟启动一条 W1 可办的
 * WAITING 请求，用于验证完成边界；为 0 时只检查顺序，不改变请求状态。 */
static int gMockAutoServe = 0;
/* 测试开关（默认 0）：>0 时 elevator_tick 替身在 nowTick 到达该值后，
 * 把所有 WAITING/RUNNING 引导任务置为 DONE，用于模拟引导任务完成、测试非整分钟收厅；
 * 0 表示不主动完成任务。 */
static int gMockGuideFinishTick = 0;

/*
 * 函数：mock_reset
 * 用途：清空所有日志、调用序列、各步调用计数、记录到的 nowTick 与顺序违例，
 *       并把两个测试开关恢复默认 0；使每个测试场景从干净的观测状态开始。
 * 参数：无。返回值：无。
 * 副作用：修改本文件的全部全局观测变量；不改变 A/B/C 的共享业务状态（请求、窗口、
 *       电梯、nowTick 等），业务状态由各测试另外调用 state_reset() 或手工设置。
 */
static void mock_reset(void)
{
    gLogCount = 0;
    gCallLength = 0;
    gCallSequence[0] = '\0';
    gAccountCalls = 0;
    gCompleteCalls = 0;
    gDispatchCalls = 0;
    gElevatorCalls = 0;
    memset(gAccountTicks, 0, sizeof(gAccountTicks));
    gOrderViolations = 0;
    gMockAutoServe = 0;
    gMockGuideFinishTick = 0;
}

/*
 * 函数：append_call
 * 用途：把一次步骤调用的标记字符追加到 gCallSequence，供顺序检查使用。
 * 参数：code - 步骤标记字符，本文件用 '0'、'2'、'4'、'5'。
 * 返回值：无。
 * 副作用：gCallLength 加 1 并写入结尾 '\0'；若剩余容量不足以容纳新字符和结尾
 *       '\0'（gCallLength + 1 >= MOCK_CALL_CAPACITY），则静默丢弃本次记录，
 *       后续的顺序断言会失败，从而暴露实际 tick 数超过 mock 记录能力的问题。
 */
static void append_call(char code)
{
    if (gCallLength + 1 < MOCK_CALL_CAPACITY) {
        gCallSequence[gCallLength++] = code;
        gCallSequence[gCallLength] = '\0';
    }
}

/*
 * 函数：mock_log_contains
 * 用途：判断已捕获的任意一条日志是否包含给定子串。
 * 参数：text - 以 '\0' 结尾的待查子串（不可为 NULL，内部直接传给 strstr）。
 * 返回值：找到返回 1，否则返回 0。
 * 副作用：无。
 */
static int mock_log_contains(const char *text)
{
    int i;

    for (i = 0; i < gLogCount; ++i) {
        if (strstr(gLogs[i], text) != NULL) {
            return 1;
        }
    }
    return 0;
}

/*
 * 函数：call_sequence_is_pattern
 * 用途：核对完整调用序列是否恰好由 pattern 连续重复 repeats 次组成。
 * 参数：
 *   pattern - 以 '\0' 结尾的期望模式（如 "0245"）；
 *   repeats - 期望重复次数，须 >= 0。
 * 返回值：长度等于 strlen(pattern) * repeats，且每一段都与 pattern 相同，返回 1；
 *       否则返回 0（长度不符或任意一段不匹配）。
 * 副作用：无。
 */
static int call_sequence_is_pattern(const char *pattern, int repeats)
{
    size_t patternLength = strlen(pattern);
    int i;

    if (gCallLength != (int)(patternLength * (size_t)repeats)) {
        return 0;
    }
    for (i = 0; i < repeats; ++i) {
        if (strncmp(gCallSequence + (size_t)i * patternLength,
                    pattern, patternLength) != 0) {
            return 0;
        }
    }
    return 1;
}

/* ---- Member B / Member C 符号的测试替身 ----
 * 说明：这些替身只实现校验 A 的 tick 顺序所需的最小行为，不是正式业务实现。
 * 每个替身会在 gCallSequence 中记录自己的步骤字符，并让 gOrderViolations 在
 * 发现“前序步骤未生效”时递增。 */

/*
 * 函数：log_event
 * 用途：模拟 A 使用的日志接口，把格式化后的文本存入 gLogs，供后续检查。
 * 参数：fmt - printf 风格的格式串及可变参数；fmt 为 NULL 时不记录。
 * 返回值：无。
 * 副作用：成功接收时在 gLogs[gLogCount] 写入（超长文本由 vsnprintf 截断）并
 *       gLogCount 加 1；日志条数达到 MOCK_LOG_CAPACITY 后丢弃新日志。
 *       与真实日志系统不同，不写文件、不输出到控制台。
 */
void log_event(const char *fmt, ...)
{
    va_list args;
    int index;

    if (fmt == NULL || gLogCount >= MOCK_LOG_CAPACITY) {
        return;
    }
    index = gLogCount++;
    va_start(args, fmt);
    vsnprintf(gLogs[index], sizeof(gLogs[index]), fmt, args);
    va_end(args);
}

/*
 * 函数：window_account_tick（测试替身，对应 tick 步骤 0）
 * 用途：占位模拟窗口计时，并记录“本 tick 的计时在 nowTick 自增前执行”。
 * 参数：无。返回值：无。
 * 副作用：调用序列追加 '0'；gAccountCalls 加 1；若此前调用次数小于
 *       MOCK_TICK_CAPACITY，则先把当前（自增前的）nowTick 存入 gAccountTicks，
 *       再增加计数。不修改窗口累计 tick 或其他业务状态。
 */
void window_account_tick(void)
{
    append_call('0');
    if (gAccountCalls < MOCK_TICK_CAPACITY) {
        gAccountTicks[gAccountCalls] = nowTick;
    }
    gAccountCalls++;
}

/*
 * 函数：window_complete_services（测试替身，对应 tick 步骤 2）
 * 用途：模拟到点完成服务并检查释放步骤是否先于本步骤执行。
 * 参数：无。返回值：无。
 * 行为：
 *   1. 调用序列追加 '2'，gCompleteCalls 加 1；
 *   2. 顺序检查：若仍有 SCHEDULED 且 arrivalTick <= nowTick 的请求，说明
 *      req_release_due（步骤 1）没有先执行，gOrderViolations 加 1；
 *   3. 最小完成行为：把所有 SERVING 且 finishTick == nowTick 的请求置为 DONE；
 *      若请求的 windowId 在 0..WINDOW_COUNT-1 内，则把该窗口置为 IDLE、
 *      pausePending 清 0、currentRequestId 置 -1、completedCount 加 1。
 * 说明：这里没有实现暂停/维护、跨窗口等正式完成规则，仅用于本次 tick 顺序测试。
 */
void window_complete_services(void)
{
    int i;

    append_call('2');
    gCompleteCalls++;
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_SCHEDULED &&
            requests[i].arrivalTick <= nowTick) {
            gOrderViolations++;
        }
    }
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_SERVING &&
            requests[i].finishTick == nowTick) {
            int windowId = requests[i].windowId;

            requests[i].state = REQ_STATE_DONE;
            if (windowId >= 0 && windowId < WINDOW_COUNT) {
                windows[windowId].status = WINDOW_IDLE;
                windows[windowId].pausePending = 0;
                windows[windowId].currentRequestId = -1;
                windows[windowId].completedCount++;
            }
        }
    }
}

/*
 * 函数：schedule_dispatch（测试替身，对应 tick 步骤 4）
 * 用途：模拟调度，并检查超时步骤是否已先处理掉过期等待请求。
 * 参数：无。返回值：无。
 * 行为：
 *   1. 调用序列追加 '4'，gDispatchCalls 加 1；
 *   2. 顺序检查：若仍有 WAITING 且 nowTick - arrivalTick >= WAIT_TIMEOUT_TICKS 的
 *      请求，说明 req_timeout_waiting（步骤 3）没有先执行，gOrderViolations 加 1；
 *   3. 仅当测试开关 gMockAutoServe==1、窗口 0 为 IDLE 且 pausePending==0 时，
 *      才按请求数组顺序取第一条 WAITING、windowId 为 -1 或 0、且 W1 能办理的请求，
 *      赋给窗口 0 并置为 SERVING：serviceStartTick=nowTick、
 *      finishTick=nowTick+durationTick，同时把窗口 0 置为 SERVING、
 *      pausePending=0、currentRequestId=请求 id，然后返回；找不到就什么也不做。
 * 说明：本替身不实现其他窗口、优先级排序、暂停/维护等正式调度规则。
 */
void schedule_dispatch(void)
{
    int i;

    append_call('4');
    gDispatchCalls++;
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            nowTick - requests[i].arrivalTick >= WAIT_TIMEOUT_TICKS) {
            gOrderViolations++;
        }
    }
    if (!gMockAutoServe) {
        return;
    }
    if (windows[0].status != WINDOW_IDLE || windows[0].pausePending != 0) {
        return;
    }
    /* 以下仅为测试用的最小启动逻辑：只考虑窗口 0 与 W1 可办的请求，
     * 找到第一条满足条件者后立即返回，不继续调度其他请求。 */
    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_WAITING &&
            (requests[i].windowId == -1 || requests[i].windowId == 0) &&
            req_window_can_serve(requests[i].type, 0)) {
            requests[i].windowId = 0;
            requests[i].state = REQ_STATE_SERVING;
            requests[i].serviceStartTick = nowTick;
            requests[i].finishTick = nowTick + requests[i].durationTick;
            windows[0].status = WINDOW_SERVING;
            windows[0].pausePending = 0;
            windows[0].currentRequestId = requests[i].id;
            return;
        }
    }
}

/*
 * 函数：elevator_tick（测试替身，对应 tick 步骤 5）
 * 用途：占位模拟电梯每 tick 的运行，并按需在指定 tick 完成引导任务。
 * 参数：无。返回值：无。
 * 行为：调用序列追加 '5'，gElevatorCalls 加 1；若测试开关
 *       gMockGuideFinishTick > 0 且 nowTick >= 该值，则把所有 WAITING 或 RUNNING
 *       的引导任务置为 DONE（以便在模拟任务完成的 tick 测试收厅时机）。
 * 说明：不处理楼层移动、超载、维护等正式电梯规则；开关为 0 时任务永不完成。
 */
void elevator_tick(void)
{
    int i;

    append_call('5');
    gElevatorCalls++;
    if (gMockGuideFinishTick > 0 && nowTick >= gMockGuideFinishTick) {
        for (i = 0; i < guideTaskCount; ++i) {
            if (guideTasks[i].state == GUIDE_TASK_WAITING ||
                guideTasks[i].state == GUIDE_TASK_RUNNING) {
                guideTasks[i].state = GUIDE_TASK_DONE;
            }
        }
    }
}

/* 空实现：真实窗口菜单，本测试不交互。 */
void window_menu(void) {}
/* 空实现：真实审计菜单，本测试不交互。 */
void audit_menu(void) {}
/* 空实现：真实电梯菜单，本测试不交互。 */
void elevator_menu(void) {}
/* 空实现：真实存储菜单，本测试不交互。 */
void storage_menu(void) {}
/* 固定返回 1 的替身：不读取任何文件、不修改状态；真实加载语义由 C 模块决定。 */
int storage_load(void) { return 1; }
/* 固定返回 0 的替身：不写任何文件、不修改状态；真实保存语义由 C 模块决定。 */
int storage_save(void) { return 0; }

/* ---- 测试场景 ---- */

/*
 * 测试场景：正常推进时 tick 内各步骤的顺序与调用次数。
 * 前置：state_reset() 后 nowTick=0（08:00）、无请求；mock_reset() 清空观测。
 * 操作与预期：sim_advance_minutes(2) 推进 24 tick，nowTick=24、dayClosed=0；
 *   window_account_tick、window_complete_services、schedule_dispatch、elevator_tick
 *   各被调用 24 次；调用序列是 "0245" 连续重复 24 次，说明每 tick 的 B/C 步骤顺序为
 *   window_account_tick → window_complete_services → schedule_dispatch → elevator_tick
 *   （A 的释放/超时步骤穿插其中，但不由替身记录）；
 *   gAccountTicks[i]==i（i=0..23）证明步骤 0 在 nowTick 每次自增之前看到的都是旧值；
 *   gOrderViolations=0（不存在释放/超时步骤滞后的情况）；
 *   日志含 "TIME_ADVANCE ticks=24 nowTick=24 dayClosed=0"（尚未到 18:00 收厅条件）。
 */
static void test_driver_order_and_counts(void)
{
    int i;

    state_reset();
    mock_reset();
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 24);
    CHECK(dayClosed == 0);
    CHECK(gAccountCalls == 24);
    CHECK(gCompleteCalls == 24);
    CHECK(gDispatchCalls == 24);
    CHECK(gElevatorCalls == 24);
    CHECK(call_sequence_is_pattern("0245", 24));
    for (i = 0; i < 24; ++i) {
        CHECK(gAccountTicks[i] == i);
    }
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("TIME_ADVANCE ticks=24 nowTick=24 dayClosed=0"));
}

/*
 * 测试场景：释放、超时相对 B/C 步骤的执行顺序与日志文本。
 *   1. 非法类型录入：req_add(REQ_TYPE_COUNT, 0, 1) 返回 REQ_ERR_INPUT，
 *      requestCount 保持 0，并记录拒绝日志 "REQ_REJECT reason=INPUT"
 *      （真实的 req_add 经替身 log_event 捕获）；
 *   2. 到点释放：录入到达 12 的 SOCIAL，先记 SCHEDULED 并输出 REQ_ACCEPT 日志
 *      （字段 id/type/arrivalTick/urgency/durationTick/state 一次性核对）；
 *      推进 1 分钟到 nowTick=12，req_release_due 在步骤 1 把它变为 WAITING，
 *      因此步骤 2 的 window_complete_services 不会再看到“已到点却仍 SCHEDULED”的请求，
 *      gOrderViolations=0；日志含 "REQ_RELEASE id=1 state=WAITING"；
 *   3. 超时先于调度：录入到达 0 的 SOCIAL，推进 30 分钟到 nowTick=360，
 *      req_timeout_waiting 在步骤 3 把它变为 TIMEOUT 并清 windowId=-1，
 *      因此步骤 4 的 schedule_dispatch 不会再看到“已等满 360 tick 却仍 WAITING”的请求，
 *      gOrderViolations=0；日志含 "REQ_TIMEOUT id=1 arrivalTick=0 nowTick=360"。
 * 说明：时间推进与 req_add/req_release_due/req_timeout_waiting 均为 A 的真实实现，
 *   仅 B/C 步骤与日志接口使用替身。
 */
static void test_release_and_timeout_order(void)
{
    state_reset();
    mock_reset();
    CHECK(req_add(REQ_TYPE_COUNT, 0, 1) == REQ_ERR_INPUT);
    CHECK(requestCount == 0);
    CHECK(mock_log_contains("REQ_REJECT reason=INPUT"));

    /* 到达 12 的请求必须在 window_complete_services 运行前释放：
     * 推进到 nowTick=12 后它应是 WAITING；若释放滞后，替身在步骤 2 会记录顺序违例。 */
    state_reset();
    mock_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 12, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    CHECK(mock_log_contains("REQ_ACCEPT id=1 type=SOCIAL arrivalTick=12 urgency=1 durationTick=72 state=SCHEDULED"));
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 12);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("REQ_RELEASE id=1 state=WAITING"));

    /* 恰好等满 360 tick 时，请求必须在 schedule_dispatch 被调用之前
     * 已经是 TIMEOUT 且 windowId=-1；若超时滞后，步骤 4 的替身会记录顺序违例。 */
    state_reset();
    mock_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(sim_advance_minutes(30) == 360);
    CHECK(nowTick == 360);
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);
    CHECK(requests[0].windowId == -1);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("REQ_TIMEOUT id=1 arrivalTick=0 nowTick=360"));
}

/*
 * 测试场景：finishTick 到点完成与窗口释放（借助最小调度替身）。
 * 打开 gMockAutoServe=1 后录入到达 0 的 SOCIAL（durationTick=72），初始为 WAITING；
 * 立即手工调用 schedule_dispatch() 替身启动它：
 *   请求变为 SERVING、windowId=0、serviceStartTick=0、finishTick=72，
 *   窗口 0 的 status 变为 SERVING。
 * 再 sim_advance_minutes(6) 推进 72 tick 到 nowTick=72：
 *   在步骤 2，window_complete_services 替身看到 finishTick==nowTick，
 *   把请求置为 DONE，并把窗口 0 置回 IDLE、pausePending=0、currentRequestId=-1、
 *   completedCount 加 1；gOrderViolations=0；
 *   日志含 "TIME_ADVANCE ticks=72 nowTick=72 dayClosed=0"。
 * 验证要点：服务恰好在 finishTick 完成并被释放，且完成发生在正确的 tick。
 */
static void test_completion_boundary_with_mock_service(void)
{
    state_reset();
    mock_reset();
    gMockAutoServe = 1;
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(requests[0].state == REQ_STATE_SERVING);
    CHECK(requests[0].windowId == 0);
    CHECK(requests[0].serviceStartTick == 0);
    CHECK(requests[0].finishTick == 72);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(sim_advance_minutes(6) == 72);
    CHECK(nowTick == 72);
    CHECK(requests[0].state == REQ_STATE_DONE);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].completedCount == 1);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("TIME_ADVANCE ticks=72 nowTick=72 dayClosed=0"));
}

/*
 * 测试场景：18:00 无未完成工作（无请求、无引导任务）时立即收厅并冻结。
 * nowTick=7188（17:59）；请求推进 5 分钟（60 tick），但到 nowTick=7200 的 tick 末尾
 * 就满足收厅条件，因此实际只推进 12 tick。
 * 预期：sim_advance_minutes(5) 返回 12；nowTick=7200；dayClosed=1；
 *   四个替身各调用 12 次，调用序列为 "0245" 连续重复 12 次；
 *   日志含 "DAY_CLOSED nowTick=7200" 与
 *   "TIME_ADVANCE ticks=12 nowTick=7200 dayClosed=1"；
 *   收厅后再调用 sim_advance_minutes(1) 返回 0，gAccountCalls 仍为 12
 *   （不会再执行任何 tick）。
 */
static void test_close_at_1800_without_work(void)
{
    state_reset();
    mock_reset();
    nowTick = 7188;
    CHECK(sim_advance_minutes(5) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(gAccountCalls == 12);
    CHECK(gCompleteCalls == 12);
    CHECK(gDispatchCalls == 12);
    CHECK(gElevatorCalls == 12);
    CHECK(call_sequence_is_pattern("0245", 12));
    CHECK(mock_log_contains("DAY_CLOSED nowTick=7200"));
    CHECK(mock_log_contains("TIME_ADVANCE ticks=12 nowTick=7200 dayClosed=1"));
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(gAccountCalls == 12);
    CHECK(nowTick == 7200);
}

/*
 * 测试场景：未完成引导任务阻止 18:00 收厅，并在任务完成的那一 tick 收厅
 *           （收厅时刻不是整分钟）。
 * nowTick=7200；手工建一条 1 楼→5 楼、2 人、RUNNING 的引导任务；
 * gMockGuideFinishTick=7205，elevator_tick 替身在 nowTick>=7205 时把它置为 DONE。
 * 请求推进 2 分钟（24 tick），但到 nowTick=7205 的 tick 末尾，已无未完成请求/任务，
 * 故实际只推进 5 tick。
 * 预期：sim_advance_minutes(2) 返回 5；nowTick=7205；dayClosed=1；任务状态 DONE；
 *   gAccountCalls=5，调用序列 "0245" 连续重复 5 次；gOrderViolations=0；
 *   日志含 "DAY_CLOSED nowTick=7205"；收厅后再推进返回 0，gElevatorCalls 仍为 5。
 * 验证收厅不要求 nowTick 为整分钟，且引导任务也是阻止收厅的未完成工作。
 */
static void test_close_mid_minute_when_guide_finishes(void)
{
    state_reset();
    mock_reset();
    nowTick = 7200;
    guideTaskCount = 1;
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 1;
    guideTasks[0].toFloor = 5;
    guideTasks[0].count = 2;
    guideTasks[0].state = GUIDE_TASK_RUNNING;
    gMockGuideFinishTick = 7205;
    CHECK(sim_advance_minutes(2) == 5);
    CHECK(nowTick == 7205);
    CHECK(dayClosed == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(gAccountCalls == 5);
    CHECK(call_sequence_is_pattern("0245", 5));
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("DAY_CLOSED nowTick=7205"));
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(gElevatorCalls == 5);
}

/*
 * 测试场景：18:00 到达的请求在 18:00 后释放，等待满 30 分钟后超时，并在同一 tick 收厅。
 * nowTick=7188 时录入到达 7200 的 SOCIAL，初始为 SCHEDULED。
 * 推进 2 分钟到 nowTick=7212：请求在 7200 由 req_release_due 释放为 WAITING，
 *   只等了 12 tick，尚未超时；因仍有未完成请求，dayClosed=0；
 *   日志含 "REQ_RELEASE id=1 state=WAITING"，gOrderViolations=0。
 * 再推进 29 分钟（348 tick）到 nowTick=7560：请求从 7200 到 7560 恰好等待 360 tick，
 *   在步骤 3 变为 TIMEOUT、windowId=-1；同 tick 的步骤 6 收厅条件成立，dayClosed=1；
 *   日志含 "REQ_TIMEOUT id=1 arrivalTick=7200 nowTick=7560" 与
 *   "DAY_CLOSED nowTick=7560"；收厅后再推进返回 0。
 */
static void test_1800_request_times_out_then_closes(void)
{
    state_reset();
    mock_reset();
    nowTick = 7188;
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == 1);
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 7212);
    CHECK(dayClosed == 0);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(mock_log_contains("REQ_RELEASE id=1 state=WAITING"));
    CHECK(gOrderViolations == 0);
    CHECK(sim_advance_minutes(29) == 348);
    CHECK(nowTick == 7560);
    CHECK(dayClosed == 1);
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);
    CHECK(requests[0].windowId == -1);
    CHECK(gOrderViolations == 0);
    CHECK(mock_log_contains("REQ_TIMEOUT id=1 arrivalTick=7200 nowTick=7560"));
    CHECK(mock_log_contains("DAY_CLOSED nowTick=7560"));
    CHECK(sim_advance_minutes(1) == 0);
}

/*
 * 测试入口：依次运行六个场景；每个场景内部自行 state_reset() 与 mock_reset()，
 * 互不影响。最后输出 "Tick order tests: %d checks, %d failure(s)."，
 * 全部通过返回 0，否则返回 1，便于构建脚本与 CTest 判断。
 */
int main(void)
{
    test_driver_order_and_counts();
    test_release_and_timeout_order();
    test_completion_boundary_with_mock_service();
    test_close_at_1800_without_work();
    test_close_mid_minute_when_guide_finishes();
    test_1800_request_times_out_then_closes();

    printf("Tick order tests: %d checks, %d failure(s).\n",
           gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
