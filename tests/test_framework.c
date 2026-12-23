#include "bank.h"
#include <stdio.h>
#include <string.h>

/*
 * tests/test_framework.c
 * A 模块（成员 A：state.c、ui.c、request.c、sim.c）的框架冒烟测试。
 *
 * 测试范围：
 *   1. 新营业日的共享状态默认值，以及业务类型/状态名称、固定业务规则表
 *      （办理时长、窗口技能）；
 *   2. ui_format_clock 的 tick 到 HH:MM:SS 显示与负 tick、非法参数处理；
 *   3. req_add 的校验顺序（已收厅/18:00 → 输入字段 → 到达时间范围 → 容量）、
 *      失败不改状态、不消耗 id 的约束，以及恰好 18:00 的边界；
 *   4. req_release_due（到点释放）与 req_timeout_waiting（等待满 30 分钟超时）
 *      的阈值边界和状态限制；
 *   5. S1 等待老化下的有效紧急程度，以及 req_precedes 的排序与并列规则；
 *   6. sim_advance_minutes 的整分钟推进、非法输入、释放/超时时机、收厅条件
 *      （两类任务都清空、18:00 起、可发生在非整分钟）与收厅后冻结。
 *
 * 测试替身：本文件只链接 A 的四个源文件；B/C/D 模块（窗口计时、服务完成、
 *   调度、电梯、审计、存储）以及 log_event 由文件末尾的空桩函数提供，
 *   因此这里只验证 A 自身的行为，不验证 B/C/D 业务规则。调度、服务完成、
 *   电梯、持久化与整系统场景由各自的测试可执行文件覆盖。
 *
 * 编译命令（在仓库根目录执行）：
 *   gcc -std=c99 -Wall -Wextra -pedantic-errors -Iinclude ^
 *       tests\test_framework.c src\state.c src\ui.c src\request.c ^
 *       src\sim.c -o test_framework.exe
 */

/* 本文件累计的断言总数与失败数：由六个测试函数共享，各用例之间不清零，
 * 最终在 main() 中统一输出汇总。 */
static int gChecks = 0;
static int gFailures = 0;

/*
 * 函数：check
 * 用途：记录一次布尔断言并报告失败位置（与 test_support.h 的 test_check 等价，
 *       本文件自带实现，使 framework 测试只依赖 A 模块）。
 * 参数：
 *   condition  - 断言结果，非 0 表示成功；
 *   expression - 断言表达式文本（CHECK 用 #expr 生成）；
 *   line       - 调用处行号（CHECK 用 __LINE__ 传入）。
 * 返回值：无。
 * 副作用：gChecks 自增；失败时 gFailures 自增并打印 "FAIL line <行号>: <表达式>"。
 *         失败不中止程序，便于一次看到本场景的全部问题。
 */
static void check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("FAIL line %d: %s\n", line, expression);
    }
}

/* 布尔断言宏：expr 只求值一次；失败信息保留表达式原文与调用行号。 */
#define CHECK(expr) check((expr) != 0, #expr, __LINE__)

/*
 * 函数：streq
 * 用途：判断两个 ASCII 字符串是否完全相等，用于核对名称与时间显示文本。
 * 参数：a、b - 以 '\0' 结尾的字符串，且都必须非 NULL（内部直接调用 strcmp）。
 * 返回值：相等返回 1，否则返回 0。
 * 副作用：无。
 */
static int streq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

/*
 * 测试场景：state_reset() 的新营业日默认值，以及请求模块的只读查询函数
 *           （req_type_valid、req_service_ticks、req_window_can_serve、
 *            req_type_name、req_state_name）。
 * 验证规则（规则冻结 v1.1 第 2、3.1、4.1 节）：
 *   - 初始 nowTick=0（08:00）、dayClosed=0、nextRequestId=1、nextGuideTaskId=1、
 *     requestCount=0、guideTaskCount=0；
 *   - 四个窗口均为 IDLE、pausePending=0、currentRequestId=-1、各项累计 tick 为 0；
 *   - 电梯初始在 1 楼、targetFloor=1、方向 IDLE、占用 0、状态 IDLE、容量 8、
 *     空驶与超载计数均为 0；
 *   - 业务类型只接受 0..3，REQ_TYPE_COUNT(4) 与 -1 非法；
 *   - 办理时长固定为 SOCIAL 72、MEDICAL 96、HOUSEHOLD 144、ENTERPRISE 180 tick，
 *     非法类型返回 0；
 *   - 窗口技能固定为 W1={SOCIAL,MEDICAL}、W2={SOCIAL,MEDICAL,HOUSEHOLD}、
 *     W3={MEDICAL,HOUSEHOLD}、W4={ENTERPRISE}；非法类型或窗口编号返回 0；
 *   - 名称函数输出大写英文名称，未知类型/状态统一返回 "UNKNOWN"。
 */
static void test_defaults_and_lookups(void)
{
    int i;

    /* 先重置，确保从干净的新营业日状态开始检查。 */
    state_reset();
    CHECK(nowTick == 0);
    CHECK(dayClosed == 0);
    CHECK(nextRequestId == 1);
    CHECK(nextGuideTaskId == 1);
    CHECK(requestCount == 0);
    CHECK(guideTaskCount == 0);
    /* 四个窗口的状态与累计计数全部复位。 */
    for (i = 0; i < WINDOW_COUNT; ++i) {
        CHECK(windows[i].status == WINDOW_IDLE);
        CHECK(windows[i].pausePending == 0);
        CHECK(windows[i].currentRequestId == -1);
        CHECK(windows[i].completedCount == 0);
        CHECK(windows[i].busyTicks == 0);
        CHECK(windows[i].pausedTicks == 0);
        CHECK(windows[i].maintTicks == 0);
    }
    /* 电梯默认在 1 楼、空闲、无占用，容量固定为 8，计数从 0 开始。 */
    CHECK(elevator.floor == 1);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.capacity == ELEVATOR_CAPACITY);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(elevator.overloadCount == 0);

    /* 业务类型合法性：0..3 合法，负数与哨兵值 REQ_TYPE_COUNT 非法。 */
    CHECK(req_type_valid(REQ_TYPE_SOCIAL) == 1);
    CHECK(req_type_valid(REQ_TYPE_ENTERPRISE) == 1);
    CHECK(req_type_valid(-1) == 0);
    CHECK(req_type_valid(REQ_TYPE_COUNT) == 0);
    /* 固定办理时长表：对应规则表的 72/96/144/180 tick；非法类型返回 0。 */
    CHECK(req_service_ticks(REQ_TYPE_SOCIAL) == 72);
    CHECK(req_service_ticks(REQ_TYPE_MEDICAL) == 96);
    CHECK(req_service_ticks(REQ_TYPE_HOUSEHOLD) == 144);
    CHECK(req_service_ticks(REQ_TYPE_ENTERPRISE) == 180);
    CHECK(req_service_ticks(REQ_TYPE_COUNT) == 0);
    CHECK(req_service_ticks(-1) == 0);

    /* 窗口技能表：逐业务类型核对 W1..W4 的可办理情况。 */
    /* SOCIAL 只能由 W1、W2 办理。 */
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 0) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 1) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 2) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, 3) == 0);
    /* MEDICAL 可由 W1、W2、W3 办理，W4 不可。 */
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 0) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 1) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 2) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_MEDICAL, 3) == 0);
    /* HOUSEHOLD 可由 W2、W3 办理，W1、W4 不可。 */
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 0) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 1) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 2) == 1);
    CHECK(req_window_can_serve(REQ_TYPE_HOUSEHOLD, 3) == 0);
    /* ENTERPRISE 是企业服务/综合专窗，仅 W4 可办理。 */
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 0) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 1) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 2) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_ENTERPRISE, 3) == 1);
    /* 非法类型与越界窗口编号（-1、WINDOW_COUNT）一律返回 0。 */
    CHECK(req_window_can_serve(REQ_TYPE_COUNT, 0) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, -1) == 0);
    CHECK(req_window_can_serve(REQ_TYPE_SOCIAL, WINDOW_COUNT) == 0);

    /* 名称函数：四类业务与五种请求状态返回约定的英文标识，越界值返回 UNKNOWN。 */
    CHECK(streq(req_type_name(REQ_TYPE_SOCIAL), "SOCIAL"));
    CHECK(streq(req_type_name(REQ_TYPE_MEDICAL), "MEDICAL"));
    CHECK(streq(req_type_name(REQ_TYPE_HOUSEHOLD), "HOUSEHOLD"));
    CHECK(streq(req_type_name(REQ_TYPE_ENTERPRISE), "ENTERPRISE"));
    CHECK(streq(req_type_name(REQ_TYPE_COUNT), "UNKNOWN"));
    CHECK(streq(req_state_name(REQ_STATE_SCHEDULED), "SCHEDULED"));
    CHECK(streq(req_state_name(REQ_STATE_WAITING), "WAITING"));
    CHECK(streq(req_state_name(REQ_STATE_SERVING), "SERVING"));
    CHECK(streq(req_state_name(REQ_STATE_DONE), "DONE"));
    CHECK(streq(req_state_name(REQ_STATE_TIMEOUT), "TIMEOUT"));
    CHECK(streq(req_state_name(99), "UNKNOWN"));
}

/*
 * 测试场景：ui_format_clock 的 tick → HH:MM:SS 显示。
 * 规则：08:00 对应 tick 0，1 tick = 5 秒（12 tick = 1 分钟，720 tick = 1 小时）。
 * 覆盖点：
 *   - 0 -> "08:00:00"、1 -> "08:00:05"（最小非零 tick）、12 -> "08:01:00"；
 *   - 720 -> "09:00:00"、1440 -> "10:00:00"（整小时）；
 *   - 7200 -> "18:00:00"（录入截止/收厅判定时刻）、8639 -> "19:59:55"；
 *   - 负 tick 没有对应的实际时刻，显示占位符 "--:--:--"；
 *   - buffer 为 NULL 或 size 为 0 时不写入、不崩溃（防御性边界，无返回值可查）。
 */
static void test_clock_formatting(void)
{
    char buffer[16];

    /* 起点与分钟边界：12 tick = 1 分钟，所以 12 显示为 08:01:00。 */
    ui_format_clock(0, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "08:00:00"));
    ui_format_clock(1, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "08:00:05"));
    ui_format_clock(12, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "08:01:00"));
    /* 整小时与营业日较晚时刻：720 tick = 1 小时；7200 tick 为 18:00；
     * 8639 tick 为 19:59:55。 */
    ui_format_clock(720, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "09:00:00"));
    ui_format_clock(1440, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "10:00:00"));
    ui_format_clock(7200, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "18:00:00"));
    ui_format_clock(8639, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "19:59:55"));
    /* 负 tick 视为无效时刻，使用占位符。 */
    ui_format_clock(-1, buffer, (int)sizeof(buffer));
    CHECK(streq(buffer, "--:--:--"));
    /* 非法参数：函数应立即返回；这里只验证不会崩溃，buffer 内容不被检查。 */
    ui_format_clock(0, NULL, 16);
    ui_format_clock(0, buffer, 0);
}

/*
 * 测试场景：req_add 的字段初始化、校验顺序与失败不变量。
 * 规则（规则冻结 v1.1 第 3.2 节）：校验顺序固定为
 *   已收厅/nowTick>=7200 → 类型/紧急程度/到达时间为整分钟 → 到达时间范围 → 容量；
 *   任何失败都不得改变请求表、不得消耗 nextRequestId，并应记录拒绝日志
 *   （日志内容由 test_tick_order.c 验证，本文件不检查）。
 * 覆盖点：
 *   - 录入成功时：到达时间等于当前时间立即为 WAITING，晚于当前时间先记
 *     SCHEDULED；durationTick 由类型带出；windowId/serviceStartTick/finishTick
 *     初始均为 -1；请求数与 nextRequestId 同步递增；
 *   - 非法类型、紧急程度 0/4、到达不是 12 的倍数（1、-1、7199）→ REQ_ERR_INPUT；
 *   - 到达早于 nowTick（-12）或晚于 7200（7212）→ REQ_ERR_TIME；
 *   - 到达恰好等于 7200（18:00）可以预约（当前时间仍早于 18:00）；
 *   - dayClosed=1 或 nowTick>=7200 时优先返回 REQ_ERR_CLOSED，即使字段全错；
 *   - 多次失败调用不改变 requestCount 与 nextRequestId；
 *   - 容量边界：已有 499 条时可成功录入第 500 条；再录入返回 REQ_ERR_FULL，
 *     且计数与 nextRequestId 不变。
 * 说明：为快速到达容量边界，测试直接设置 requestCount/nextRequestId，
 *       不执行 500 次真实录入；本文件不依赖 B/C/D 模块。
 */
static void test_request_add_validation(void)
{
    int i;
    int rejected;

    /* 起点 nowTick=0（08:00）：录入一条当前到达的 SOCIAL（紧急程度 2）。 */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 2) == 1);
    /* 成功录入的字段：id 从 1 开始、到达/紧急程度按输入保存、时长 72 tick、
     * 到达==当前故为 WAITING；未分配窗口和未开始/未完成时刻都用 -1 表示。 */
    CHECK(requestCount == 1);
    CHECK(nextRequestId == 2);
    CHECK(requests[0].id == 1);
    CHECK(requests[0].type == REQ_TYPE_SOCIAL);
    CHECK(requests[0].arrivalTick == 0);
    CHECK(requests[0].urgency == 2);
    CHECK(requests[0].durationTick == 72);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(requests[0].windowId == -1);
    CHECK(requests[0].serviceStartTick == -1);
    CHECK(requests[0].finishTick == -1);

    /* 预约到达 12 > 当前 0：先记 SCHEDULED，由时间推进到点再释放；时长按 MEDICAL 为 96。 */
    CHECK(req_add(REQ_TYPE_MEDICAL, 12, 1) == 2);
    CHECK(requests[1].state == REQ_STATE_SCHEDULED);
    CHECK(requests[1].durationTick == 96);
    CHECK(nextRequestId == 3);

    /* 输入字段非法：类型 4 为哨兵、紧急程度必须为 1..3、到达必须是 12 的倍数
     * （1 和 -1 都不是），都在字段校验阶段返回 REQ_ERR_INPUT。 */
    CHECK(req_add(REQ_TYPE_COUNT, 0, 1) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 0) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 4) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, 1, 1) == REQ_ERR_INPUT);
    CHECK(req_add(REQ_TYPE_SOCIAL, -1, 1) == REQ_ERR_INPUT);
    /* 到达 -12 与 7212 虽是整分钟，但分别早于 nowTick(0) 和晚于 18:00，
     * 返回 REQ_ERR_TIME。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, -12, 1) == REQ_ERR_TIME);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7212, 1) == REQ_ERR_TIME);
    /* 7199 在时间范围内但不是 12 的整数倍：字段校验在时间范围校验之前，
     * 因此返回 REQ_ERR_INPUT 而不是 REQ_ERR_TIME。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, 7199, 1) == REQ_ERR_INPUT);
    /* 以上所有失败调用都不改变请求数与下一个 id。 */
    CHECK(requestCount == 2);
    CHECK(nextRequestId == 3);

    /* 边界：当前仍早于 18:00，到达恰好为 7200（18:00）的预约仍可录入；
     * 紧接着再录入一条，证明 18:00 到达的请求可有多条且 id 正常递增。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 3) == 3);
    CHECK(requests[2].state == REQ_STATE_SCHEDULED);
    CHECK(requests[2].urgency == 3);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == 4);

    /* 收厅检查先于字段校验：即使类型、到达、紧急程度都非法，
     * dayClosed=1 或 nowTick>=ENTRY_CLOSE_TICK 时也一律返回 REQ_ERR_CLOSED。 */
    state_reset();
    /* 路径一：dayClosed=1（已收厅）。 */
    dayClosed = 1;
    CHECK(req_add(REQ_TYPE_COUNT, -1, 99) == REQ_ERR_CLOSED);
    state_reset();
    /* 路径二：nowTick 恰好等于 7200（18:00 起停止录入），同样返回 REQ_ERR_CLOSED。 */
    nowTick = ENTRY_CLOSE_TICK;
    CHECK(req_add(REQ_TYPE_COUNT, -1, 99) == REQ_ERR_CLOSED);
    /* 两次拒绝之后请求表与 id 计数器都不能有任何变化。 */
    CHECK(requestCount == 0);
    CHECK(nextRequestId == 1);

    /* 重复失败无副作用：连续十次非法调用都返回 REQ_ERR_INPUT，
     * requestCount 始终为 0、nextRequestId 始终为 1。 */
    state_reset();
    for (i = 0; i < 10; ++i) {
        rejected = req_add(REQ_TYPE_SOCIAL, 1, 1);
        CHECK(rejected == REQ_ERR_INPUT);
    }
    CHECK(requestCount == 0);
    CHECK(nextRequestId == 1);

    /* 容量边界与 REQ_ERR_FULL：手工把请求表补到 499 条、下一个 id 设为 500
     * （等价于已有 499 条记录），随后第 500 条应成功，第 501 条必须被拒。 */
    state_reset();
    requestCount = MAX_REQUESTS - 1;
    nextRequestId = MAX_REQUESTS;
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == MAX_REQUESTS);
    /* 第 500 条成功：计数达到 MAX_REQUESTS(500)，id 计数器推进到 501。 */
    CHECK(requestCount == MAX_REQUESTS);
    CHECK(nextRequestId == MAX_REQUESTS + 1);
    CHECK(requests[MAX_REQUESTS - 1].id == MAX_REQUESTS);
    /* 请求表已满：第 501 条返回 REQ_ERR_FULL，计数与 id 均保持不变。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == REQ_ERR_FULL);
    CHECK(requestCount == MAX_REQUESTS);
    CHECK(nextRequestId == MAX_REQUESTS + 1);
}

/*
 * 测试场景：req_release_due（tick 步骤 1）与 req_timeout_waiting（tick 步骤 3）。
 * 验证规则（规则冻结 v1.1 第 3.2、3.6 节）：
 *   - 只有 SCHEDULED 且 arrivalTick == nowTick 的请求转为 WAITING，
 *     释放时把 windowId 清为 -1；已经过去的 SCHEDULED 不会被释放；
 *   - 只有 WAITING 且 nowTick - arrivalTick >= 360（30 分钟）的请求转为 TIMEOUT，
 *     超时时 windowId 清为 -1；等满 359 tick 不超时、360 tick 超时；
 *   - DONE/SERVING 等非 WAITING 状态不参与超时，正在办理的服务不会中断；
 *   - 已收厅（dayClosed=1）时两个函数都不做任何释放或超时。
 * 说明：测试直接设置 nowTick 模拟时间推进，不经过 sim_advance_minutes，
 *       以隔离这两个 A 的 tick 步骤，不依赖 B/C/D 模块行为。
 */
static void test_release_and_timeout(void)
{
    state_reset();
    /* 三条请求：到达 0 的立即 WAITING；到达 12、24 的未来预约先记 SCHEDULED，
     * 其中第三条紧急程度为 3。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    CHECK(req_add(REQ_TYPE_MEDICAL, 12, 1) == 2);
    CHECK(req_add(REQ_TYPE_HOUSEHOLD, 24, 3) == 3);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(requests[1].state == REQ_STATE_SCHEDULED);
    CHECK(requests[2].state == REQ_STATE_SCHEDULED);

    /* nowTick=0 还没有到点请求：到达 12 的仍是 SCHEDULED。 */
    req_release_due();
    CHECK(requests[1].state == REQ_STATE_SCHEDULED);
    /* nowTick=12 时恰好到点的第二条释放为 WAITING、windowId=-1；
     * 到达 24 的仍 SCHEDULED，原本就 WAITING 的第一条保持 WAITING。 */
    nowTick = 12;
    req_release_due();
    CHECK(requests[1].state == REQ_STATE_WAITING);
    CHECK(requests[1].windowId == -1);
    CHECK(requests[2].state == REQ_STATE_SCHEDULED);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    /* nowTick=24 时第三条释放。 */
    nowTick = 24;
    req_release_due();
    CHECK(requests[2].state == REQ_STATE_WAITING);
    CHECK(requests[0].state == REQ_STATE_WAITING);

    /* 超时边界：nowTick=360 时到达 0 的请求恰好等满 360 tick → TIMEOUT，
     * windowId 置 -1；到达 12、24 的分别只等了 348、336 tick，仍 WAITING。 */
    nowTick = 360;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);
    CHECK(requests[0].windowId == -1);
    CHECK(requests[1].state == REQ_STATE_WAITING);
    CHECK(requests[2].state == REQ_STATE_WAITING);
    /* nowTick=372：到达 12 的请求等满 360 tick → TIMEOUT；到达 24 的还没满。 */
    nowTick = 372;
    req_timeout_waiting();
    CHECK(requests[1].state == REQ_STATE_TIMEOUT);
    CHECK(requests[2].state == REQ_STATE_WAITING);
    /* nowTick=384：到达 24 的请求等满 360 tick → TIMEOUT。 */
    nowTick = 384;
    req_timeout_waiting();
    CHECK(requests[2].state == REQ_STATE_TIMEOUT);

    /* 阈值精确性：nowTick=359（还差 1 tick 满 30 分钟）不得超时；
     * 到 nowTick=360 才变为 TIMEOUT，说明判定条件是 >= WAIT_TIMEOUT_TICKS。 */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    nowTick = 359;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_WAITING);
    nowTick = 360;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);

    /* 非 WAITING 状态不参与超时：DONE 与 SERVING 在 nowTick=7200 时保持原状态，
     * 其中 SERVING 的请求不会因为等待阈值而中断办理。 */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    requests[0].state = REQ_STATE_DONE;
    nowTick = 7200;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_DONE);
    requests[0].state = REQ_STATE_SERVING;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_SERVING);

    /* 收厅后冻结：dayClosed=1 时，到点的 SCHEDULED 不释放，
     * 早已超过 30 分钟的 WAITING 也不超时；两个函数都直接返回。 */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    requests[0].state = REQ_STATE_SCHEDULED;
    requests[0].arrivalTick = 12;
    nowTick = 12;
    dayClosed = 1;
    req_release_due();
    CHECK(requests[0].state == REQ_STATE_SCHEDULED);
    requests[0].state = REQ_STATE_WAITING;
    nowTick = 7200;
    req_timeout_waiting();
    CHECK(requests[0].state == REQ_STATE_WAITING);
}

/*
 * 测试场景：S1 等待老化与同窗口排队比较规则（req_effective_urgency、
 *           req_precedes）。
 * 规则（规则冻结 v1.1 第 3.5 节“窗口取请求规则”）：
 *   - 有效紧急程度 = min(MAX_URGENCY, urgency + (nowTick - arrivalTick) / 120)，
 *     除法为整数除法：每等待满 AGING_INTERVAL_TICKS=120 tick（10 分钟）加 1 级，
 *     最高 MAX_URGENCY=3 级；只读计算，不回写请求的原始 urgency；
 *   - req_precedes(x, y) 对 WAITING 请求排序：先比有效紧急程度（高者优先），
 *     再比 arrivalTick（早者优先），最后比 id（小者优先）；两参数任一非法、
 *     相同 id 或不是 WAITING 时返回 0。
 * 覆盖点：三条 SOCIAL 请求 a(id=1, 到达 0, 紧急 1)、b(id=2, 到达 0, 紧急 2)、
 *   c(id=3, 到达 12, 紧急 1)；nowTick=12 时 c 到点释放。
 *   - nowTick=12：a=1、b=2、c=1，都还没等满 120 tick；b 因紧急程度更高优先于 a，
 *     a 与 c 同级时 a 因到达更早优先于 c；
 *   - nowTick=120：a=2、b=3、c=1，a 等待满 120 tick 升 1 级；
 *   - nowTick=132：c 也等满 120 tick 升到 2，a、c 同级时 a 仍因到达更早优先；
 *     c 仍低于 b 的 3 级，b 仍优先于 a；
 *   - nowTick=10000：三者都封顶到 3 级（不会超过 MAX_URGENCY），此时完全按
 *     到达先后（再按 id 升序）决定：a 优先于 b 和 c，b 优先于 c；
 *   - a/b/c 的原始 urgency 始终保持 1/2/1，证明老化只是计算值；
 *   - 与自身比较、非法 id、非 WAITING 状态都返回 0；未知 id 的有效紧急程度为 -1。
 * 说明：直接给 nowTick 赋值模拟时间，不推进 tick 循环，以隔离这两个只读查询函数。
 */
static void test_aging_and_precedes(void)
{
    int a;
    int b;
    int c;

    state_reset();
    a = req_add(REQ_TYPE_SOCIAL, 0, 1);
    b = req_add(REQ_TYPE_SOCIAL, 0, 2);
    c = req_add(REQ_TYPE_SOCIAL, 12, 1);
    CHECK(a == 1);
    CHECK(b == 2);
    CHECK(c == 3);
    nowTick = 12;
    req_release_due();
    CHECK(requests[2].state == REQ_STATE_WAITING);

    CHECK(req_effective_urgency(a) == 1);
    CHECK(req_effective_urgency(b) == 2);
    CHECK(req_effective_urgency(c) == 1);
    CHECK(req_precedes(b, a) == 1);
    CHECK(req_precedes(a, b) == 0);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, a) == 0);

    nowTick = 120;
    CHECK(req_effective_urgency(a) == 2);
    CHECK(req_effective_urgency(b) == 3);
    CHECK(req_effective_urgency(c) == 1);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, a) == 0);

    nowTick = 132;
    CHECK(req_effective_urgency(c) == 2);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, b) == 0);
    CHECK(req_precedes(b, a) == 1);
    CHECK(requests[0].urgency == 1);
    CHECK(requests[1].urgency == 2);
    CHECK(requests[2].urgency == 1);

    nowTick = 10000;
    CHECK(req_effective_urgency(a) == 3);
    CHECK(req_effective_urgency(b) == 3);
    CHECK(req_effective_urgency(c) == 3);
    CHECK(req_precedes(a, b) == 1);
    CHECK(req_precedes(b, a) == 0);
    CHECK(req_precedes(a, c) == 1);
    CHECK(req_precedes(c, b) == 0);

    CHECK(req_precedes(a, a) == 0);
    CHECK(req_precedes(a, 999) == 0);
    CHECK(req_precedes(999, a) == 0);
    CHECK(req_effective_urgency(999) == -1);

    requests[1].state = REQ_STATE_DONE;
    CHECK(req_precedes(a, b) == 0);
    CHECK(req_precedes(b, a) == 0);
    requests[1].state = REQ_STATE_WAITING;

    state_reset();
    nowTick = 0;
}

/*
 * 测试场景：sim_advance_minutes（A 的 sim.c 提供的真实 tick 驱动）的推进量、
 *           到点释放与超时时机、18:00 收厅及收厅后的冻结。
 * 规则（规则冻结 v1.1 第 2、3.6、5.1 节）：
 *   - 每次推进必须从整分钟开始（nowTick 为 12 的倍数），否则返回 0 且不推进；
 *   - 每个 tick 固定调用顺序为：window_account_tick（此时 nowTick 还是旧值）→
 *     nowTick 加 1 → req_release_due → window_complete_services →
 *     req_timeout_waiting → schedule_dispatch → elevator_tick → 末尾收厅判定；
 *     本文件的 B/C/D 函数都是空桩，不检查该顺序，顺序由 test_tick_order.c 验证；
 *   - 到 nowTick>=7200（18:00）且没有 SCHEDULED/WAITING/SERVING 请求，
 *     也没有 WAITING/RUNNING 引导任务时，在 tick 末尾置 dayClosed=1 并立即停止，
 *     所以实际推进量可能小于请求的分钟数，收厅可发生在非整分钟时刻；
 *   - 收厅后拒绝继续推进（返回 0）。
 * 覆盖点：0/负数分钟、非整分钟起点、正常推进 2 分钟 = 24 tick、预约请求到点释放、
 *   等待满 30 分钟（360 tick）超时、无未完成工作时 7188→7200 只推进 12 tick 并收厅、
 *   未完成请求或未完成引导任务分别阻止收厅（置 DONE 后下一 tick 收厅）、
 *   DONE/TIMEOUT 记录不阻止收厅。
 * 说明：本文件链接的是空桩（见下方“测试替身”），所以本场景只验证 A 的 sim.c
 *   的推进、到点释放/超时与收厅逻辑，不验证 B/C/D 模块的办理、调度或电梯行为。
 */
static void test_simulation_driver(void)
{
    state_reset();
    CHECK(sim_advance_minutes(0) == 0);
    CHECK(sim_advance_minutes(-3) == 0);
    CHECK(nowTick == 0);

    /* 正常推进：2 分钟 = 24 tick，未到收厅时刻且无未完成工作，dayClosed 保持 0。 */
    state_reset();
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 24);
    CHECK(dayClosed == 0);

    /* 非整分钟起点（nowTick=5 不是 12 的倍数）必须被拒绝：返回 0 且时间不变。 */
    state_reset();
    nowTick = 5;
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(nowTick == 5);
    CHECK(dayClosed == 0);

    /* 通过真实 tick 驱动验证释放与超时边界：
     * 到达 12 的请求在推进到 nowTick=12 时释放（变为 WAITING）；
     * 再推进 29 分钟到 nowTick=360，它只等了 348 tick（<360），仍 WAITING；
     * 再推进 1 分钟到 nowTick=372，恰好等满 360 tick，本 tick 结束时已变为 TIMEOUT。
     * 按规则超时检查排在调度之前，因此等满 30 分钟不会进入办理；不过本文件
     * schedule_dispatch 是空桩，这里的断言只说明超时时刻，顺序由 test_tick_order.c 验证。 */
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 12, 1) == 1);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 12);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(sim_advance_minutes(29) == 348);
    CHECK(nowTick == 360);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 372);
    CHECK(requests[0].state == REQ_STATE_TIMEOUT);

    /* 无未完成工作时在 18:00 提前收厅：nowTick=7188 请求推进 3 分钟（最多 36 tick），
     * 但到 7200 即满足收厅条件，tick 末尾置 dayClosed=1 并立即停止，实际只推进 12 tick；
     * 收厅后继续推进返回 0，新录入返回 REQ_ERR_CLOSED。 */
    state_reset();
    nowTick = 7188;
    CHECK(sim_advance_minutes(3) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
    CHECK(sim_advance_minutes(1) == 0);
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == REQ_ERR_CLOSED);

    /* 未完成请求阻止收厅：nowTick=7188 时录入到达 7200 的请求，记录为 SCHEDULED；
     * 推进 2 分钟到 7212：请求在 7200 已释放为 WAITING 且一直未被办理（空桩调度），
     * 因此 7200 处收厅条件不成立，循环继续跑完整分钟；
     * 将请求手工置为 DONE 后，从 7212 再推进 1 分钟，只需 1 tick 到 7213 就收厅
     * （收厅不要求在整分钟时刻），返回值为实际推进的 1 tick。 */
    state_reset();
    nowTick = 7188;
    CHECK(req_add(REQ_TYPE_SOCIAL, 7200, 1) == 1);
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 7212);
    CHECK(dayClosed == 0);
    CHECK(requests[0].state == REQ_STATE_WAITING);
    requests[0].state = REQ_STATE_DONE;
    CHECK(sim_advance_minutes(1) == 1);
    CHECK(nowTick == 7213);
    CHECK(dayClosed == 1);

    /* 未完成引导任务同样阻止收厅：这里手工建一条 WAITING 引导任务，
     * 7188 推进 2 分钟到 7212 时仍未完成，故 dayClosed 保持 0；
     * 将其置为 DONE 后再推进 1 分钟，在下一个 tick（7213）末尾收厅，返回 1。 */
    state_reset();
    nowTick = 7188;
    guideTaskCount = 1;
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 1;
    guideTasks[0].toFloor = 5;
    guideTasks[0].count = 2;
    guideTasks[0].state = GUIDE_TASK_WAITING;
    CHECK(sim_advance_minutes(2) == 24);
    CHECK(nowTick == 7212);
    CHECK(dayClosed == 0);
    guideTasks[0].state = GUIDE_TASK_DONE;
    CHECK(sim_advance_minutes(1) == 1);
    CHECK(nowTick == 7213);
    CHECK(dayClosed == 1);

    /* 已结束记录不阻止收厅：DONE 与 TIMEOUT 的请求都不属于未完成工作，
     * 从 7188 推进 1 分钟（12 tick）到 7200 就立即收厅，返回 12。 */
    state_reset();
    nowTick = 7188;
    requestCount = 2;
    requests[0].state = REQ_STATE_DONE;
    requests[1].state = REQ_STATE_TIMEOUT;
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(nowTick == 7200);
    CHECK(dayClosed == 1);
}

/* ---- 测试替身：成员 B/C/D 的符号以及日志、存储、菜单等 ----
 * 本测试只链接 A 的 state.c、ui.c、request.c、sim.c，下列函数仅用于满足链接，
 * 除 audit_build_summary 做最小清零外均为空实现，不体现任何正式业务规则。
 * 这样 A 的 sim.c 调用的 B/C/D 步骤不会产生真实效果，便于隔离验证 A 的行为；
 * 正式实现见 B/C/D 负责的模块，切勿把这些桩函数复制到正式代码中。
 */

/* 忽略全部日志输出，不存储也不打印；fmt 未使用，用 (void) 消除编译警告。 */
void log_event(const char *fmt, ...)
{
    (void)fmt;
}

/* 空实现：真实实现负责在 nowTick 自增前累计各窗口的忙碌/暂停/维护 tick；
 * 这里不做任何计时、不改变窗口状态，因此不会干扰 sim.c 的调用顺序测试。 */
void window_account_tick(void)
{
}

/* 空实现：真实实现负责把 finishTick==nowTick 的 SERVING 请求置为 DONE、
 * 释放窗口并更新完成计数；这里不改变任何请求或窗口状态，避免干扰 A 的
 * 推进与收厅测试。 */
void window_complete_services(void)
{
}

/* 空实现：真实菜单由 B 模块的 UI 负责交互；这里不打印、不读输入。 */
void window_menu(void)
{
}

/* 空实现：不检查 windowId 是否合法、不设置暂停标志、不改变窗口状态；
 * 直接返回 0，因此调用方无法据此判断真实暂停是否成功。 */
int window_pause(int windowId)
{
    (void)windowId;
    return 0;
}

/* 空实现：不检查 windowId、不恢复窗口、不修改暂停标志；直接返回 0。 */
int window_resume(int windowId)
{
    (void)windowId;
    return 0;
}

/* 空实现：不检查 windowId、不累计维护 tick、不改变窗口状态；直接返回 0。 */
int window_start_maintenance(int windowId)
{
    (void)windowId;
    return 0;
}

/* 空实现：不结束维护、不恢复窗口、不修改维护相关字段；直接返回 0。 */
int window_end_maintenance(int windowId)
{
    (void)windowId;
    return 0;
}

/* 空实现：真实实现负责按规则从 WAITING 请求中挑选并分配给可用窗口；
 * 本测试没有 B 模块，因此请求不会自动开始办理。 */
void schedule_dispatch(void)
{
}

/* 空实现：真实审计菜单由 D 模块提供；这里不交互。 */
void audit_menu(void)
{
}

/* 最小实现：out 非 NULL 时把整个摘要结构体清零，使调用者得到确定的空摘要；
 * 不做任何统计计算。out 为 NULL 时直接返回，不写入。 */
void audit_build_summary(AuditSummary *out)
{
    if (out != 0) {
        memset(out, 0, sizeof(*out));
    }
}

/* 空实现：真实实现负责电梯每 tick 的运动、停靠与引导任务推进；
 * 这里电梯始终不动，引导任务也不会因时间推进而完成。 */
void elevator_tick(void)
{
}

/* 空实现：真实电梯菜单由 D 模块提供；这里不交互。 */
void elevator_menu(void)
{
}

/* 空实现：不校验楼层范围与人数、不创建引导任务、不改变电梯状态；
 * 直接返回 -1 表示未受理。三个参数均用 (void) 消除未使用警告。 */
int elevator_add_task(int fromFloor, int toFloor, int count)
{
    (void)fromFloor;
    (void)toFloor;
    (void)count;
    return -1;
}

/* 空实现：不检查电梯状态、不设置维护标志；直接返回 0。 */
int elevator_start_maintenance(void)
{
    return 0;
}

/* 空实现：不结束维护、不修改电梯维护状态；直接返回 0。 */
int elevator_end_maintenance(void)
{
    return 0;
}

/* 空实现：不保存程序路径；真实实现在 C 模块中用于确定快照/日志文件的相对位置，
 * 本测试不涉及文件读写，故忽略该参数。 */
void storage_set_program_path(const char *programPath)
{
    (void)programPath;
}

/* 空实现：不读取任何文件、不修改全局状态，直接返回 0；
 * 因此不会覆盖测试中手工构造的请求/窗口/电梯数据，也不验证加载内容。 */
int storage_load(void)
{
    return 0;
}

/* 空实现：真实实现负责把当前营业状态写入快照文件并记录日志；这里不向磁盘
 * 写任何数据、不修改全局状态，直接返回 0，以免测试在仓库或运行目录留下文件。 */
int storage_save(void)
{
    return 0;
}

/* 空实现：真实存储菜单由 C 模块提供；这里不写文件、不修改状态。 */
void storage_menu(void)
{
}

/*
 * 测试入口：依次运行六个场景，各场景内部自行 state_reset() 恢复初态，
 * 共享 gChecks 与 gFailures 统计。最后输出汇总行，
 * 全部通过返回 0，否则返回 1，便于构建脚本和 CTest 判断。
 */
int main(void)
{
    test_defaults_and_lookups();
    test_clock_formatting();
    test_request_add_validation();
    test_release_and_timeout();
    test_aging_and_precedes();
    test_simulation_driver();

    printf("Framework smoke tests: %d checks, %d failure(s).\n",
           gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
