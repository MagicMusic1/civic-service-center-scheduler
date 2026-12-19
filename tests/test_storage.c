/*
 * test_storage.c - 存储模块测试：快照文件格式、损坏/不完整快照的校验拒绝与
 * 原子加载、复杂状态的保存—加载往返、移动中与已收厅快照、run.log 时间戳。
 * 对应《规则冻结_v1.1》第 7 节（数据保存与恢复）及验收场景 T18
 * （损坏或不完整的快照不得污染内存状态）。
 *
 * 运行前提：测试进程的当前工作目录必须是 CWD 沙箱，其中包含
 * CMakeLists.txt、include/bank.h 与 data/ 目录；CMake 为 ctest 创建并选定
 * 该沙箱，避免读写真实仓库的 data/。测试中的英文字符串是文件内容或
 * CHECK 的调试输出，属于数据而非注释，不能改动。
 */
#include "bank.h"
#include "test_support.h"
#include <stdio.h>
#include <string.h>

/* 测试读写的相对路径与缓冲区大小：
 * - REQ_PATH：请求表快照（storage_save 写入、storage_load 读取）；
 * - RES_PATH：资源快照（时钟、窗口、电梯、引导任务等）；
 * - LOG_PATH：运行日志，由 log_event() 追加写入；
 * - TEST_TEXT_MAX：测试文本缓冲区 16384 字节，足够容纳本文件生成的全部快照；
 *   read_text_file() 最多读 bufferSize-1 个字符并在末尾补 NUL。 */
#define REQ_PATH "data/requests.txt"
#define RES_PATH "data/resources.txt"
#define LOG_PATH "data/run.log"
#define TEST_TEXT_MAX 16384

/* SavedState：当前全局营业状态的完整内存镜像，仅用于本测试比较“加载失败
 * 前后内存是否完全一致”以及“往返前后是否一致”，不写入文件。
 * 字段依次为：nowTick（当前 tick）、dayClosed（是否已收厅）、nextRequestId /
 * nextGuideTaskId（下一个待分配编号）、requestCount 与 requests[]（请求表）、
 * windows[]（4 个服务窗口）、elevator（电梯状态）、guideTaskCount 与
 * guideTasks[]（引导任务表）。 */
typedef struct {
    int nowTick;
    int dayClosed;
    int nextRequestId;
    int nextGuideTaskId;
    int requestCount;
    Request requests[MAX_REQUESTS];
    ServiceWindow windows[WINDOW_COUNT];
    Elevator elevator;
    int guideTaskCount;
    GuideTask guideTasks[MAX_GUIDE_TASKS];
} SavedState;

/* 文件内共享的期望状态镜像，由 save_state_copy() 填充。 */
static SavedState gSaved;

/* 把当前全局营业状态完整复制到 gSaved：时钟与收厅标志、两个“下一个 id”
 * 计数器、请求数、请求数组、窗口数组、电梯、引导任务数及任务数组。
 * 只记录内存镜像，不写文件、不改变业务状态；供往返测试和失败加载后的
 * “内存未被改动”断言使用。 */
static void save_state_copy(void)
{
    gSaved.nowTick = nowTick;
    gSaved.dayClosed = dayClosed;
    gSaved.nextRequestId = nextRequestId;
    gSaved.nextGuideTaskId = nextGuideTaskId;
    gSaved.requestCount = requestCount;
    memcpy(gSaved.requests, requests, sizeof(requests));
    memcpy(gSaved.windows, windows, sizeof(windows));
    gSaved.elevator = elevator;
    gSaved.guideTaskCount = guideTaskCount;
    memcpy(gSaved.guideTasks, guideTasks, sizeof(guideTasks));
}

/* 把当前全局状态与 gSaved 逐项比较：先比标量（时钟、标志、计数器、表长），
 * 再用 memcmp 比较整个窗口数组与电梯结构，最后只比较请求表和引导任务表
 * 前 requestCount / guideTaskCount 个有效元素。全部相同返回 1，任一不同返回 0。 */
static int state_matches_saved(void)
{
    int i;

    if (nowTick != gSaved.nowTick || dayClosed != gSaved.dayClosed ||
        nextRequestId != gSaved.nextRequestId ||
        nextGuideTaskId != gSaved.nextGuideTaskId ||
        requestCount != gSaved.requestCount ||
        guideTaskCount != gSaved.guideTaskCount) {
        return 0;
    }
    if (memcmp(windows, gSaved.windows, sizeof(windows)) != 0) {
        return 0;
    }
    if (memcmp(&elevator, &gSaved.elevator, sizeof(elevator)) != 0) {
        return 0;
    }
    for (i = 0; i < requestCount; i++) {
        if (memcmp(&requests[i], &gSaved.requests[i], sizeof(Request)) != 0) {
            return 0;
        }
    }
    for (i = 0; i < guideTaskCount; i++) {
        if (memcmp(&guideTasks[i], &gSaved.guideTasks[i],
                   sizeof(GuideTask)) != 0) {
            return 0;
        }
    }
    return 1;
}

/* 断言 storage_load() 必须拒绝当前磁盘上的损坏快照：既要求返回 -1，
 * 又要求内存状态与 gSaved 完全一致（state_matches_saved()）。两者同时
 * 成立才返回 1 供 CHECK 使用，用来验证“加载失败是原子的，不会留下半解析结果”。 */
static int load_must_fail(void)
{
    int rc = storage_load();

    return rc == -1 && state_matches_saved();
}

/* 删除三个数据文件（忽略 remove() 的返回值），为每个用例提供干净的 data/；
 * 不重置内存状态，调用方随后自行调用 state_reset()。 */
static void clear_data(void)
{
    remove(REQ_PATH);
    remove(RES_PATH);
    remove(LOG_PATH);
}

/* 判断 path 能否以只读方式打开：能打开则关闭并返回 1，否则返回 0。
 * 用于确认新营业日是否创建了 run.log。 */
static int file_exists(const char *path)
{
    FILE *fp = fopen(path, "r");

    if (fp == 0) {
        return 0;
    }
    fclose(fp);
    return 1;
}

/* 把 path 的文本读入 buffer：最多读 bufferSize-1 个字节，然后补 NUL。
 * 成功返回读到的字节数（0 表示空文件），打不开或 bufferSize<=0 返回 -1。
 * 不检查文件是否超过缓冲区；本测试生成的快照都远小于 TEST_TEXT_MAX。 */
static int read_text_file(const char *path, char *buffer, int bufferSize)
{
    FILE *fp = fopen(path, "r");
    size_t got;

    if (fp == 0 || bufferSize <= 0) {
        return -1;
    }
    got = fread(buffer, 1, (size_t)(bufferSize - 1), fp);
    fclose(fp);
    buffer[got] = '\0';
    return (int)got;
}

/* 以覆盖方式把 text 写入 path：fputs 成功且 fclose 成功返回 1，
 * 打开文件或写入/关闭失败返回 0。用于构造合法快照和故意损坏的变体。 */
static int write_text_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    int ok;

    if (fp == 0) {
        return 0;
    }
    ok = fputs(text, fp) >= 0;
    if (fclose(fp) != 0) {
        ok = 0;
    }
    return ok;
}

/* 生成损坏快照的辅助函数：在 src 中查找首次出现的子串 find，把它替换成
 * replacement 后写入 dst。找不到 find 或结果长度（含结尾 NUL）放不进
 * dstSize 时返回 0；成功返回 1。只替换第一处，不修改 src。 */
static int replace_text(const char *src, const char *find,
                        const char *replacement, char *dst, int dstSize)
{
    const char *p = strstr(src, find);
    int prefix;
    int replLen;
    int suffix;
    int total;

    if (p == 0) {
        return 0;
    }
    prefix = (int)(p - src);
    replLen = (int)strlen(replacement);
    suffix = (int)strlen(p + strlen(find));
    total = prefix + replLen + suffix;
    if (total >= dstSize) {
        return 0;
    }
    memcpy(dst, src, (size_t)prefix);
    memcpy(dst + prefix, replacement, (size_t)replLen);
    memcpy(dst + prefix + replLen, p + strlen(find), (size_t)suffix);
    dst[total] = '\0';
    return 1;
}

/* 测试场景 T18（规则 7.1–7.3）：快照格式、损坏/不完整/交叉引用不一致的
 * 快照必须被拒绝且不影响内存，以及“两个快照都缺失 = 新营业日”。
 *
 * 1) 干净 data/ 下录入到达 0、紧急度 1 的 SOCIAL 请求并调度：W1 办理，
 *    0 tick 开始、72 tick 结束；storage_save() 返回 0。读回两个文件，用子串
 *    核对精确格式：
 *    - requests.txt：首行 CIVIC_REQUESTS 1、count 1、请求行
 *      request 1 0 0 1 72 2 0 0 72、END_REQUESTS。字段依次为 id、类型、
 *      到达 tick、原始紧急度、业务时长、状态、窗口、服务开始、结束；
 *      状态 2=SERVING，窗口 0=W1；
 *    - resources.txt：头部 nowTick/dayClosed/nextRequestId/nextGuideTaskId，
 *      windows 4，窗口行 window 0 1 0 1 0 0 0 0（下标、SERVING、pausePending、
 *      当前请求 1、已完成 0、忙/暂停/检修 tick 均为 0），电梯行
 *      elevator 1 1 0 0 0 8 0 0（1 楼、目标 1、方向 IDLE、占用 0、状态 IDLE、
 *      容量 8、空驶 0、超载 0），以及 guideCount 0、END_RESOURCES。
 * 2) state_reset() 后另录入到达 0、紧急度 2 的 MEDICAL 请求（id 1，不调度），
 *    save_state_copy() 作为内存基准。随后逐类写入非法快照，每个都必须
 *    load_must_fail()（返回 -1 且内存完全不变）：
 *    - 只存在 requests 或只存在 resources；任一文件为空；
 *    - 分别删去 END_REQUESTS / END_RESOURCES（截断）；
 *    - 版本号 CIVIC_REQUESTS 1→2 或 CIVIC_RESOURCES 1→2；
 *    - 在 END_REQUESTS 前插入多余行 EXTRA；
 *    - count 1→2；请求行业务时长 72→73（与 SOCIAL 类型不符）；
 *    - dayClosed 0→2（只允许 0/1）；nowTick 0→1（未收厅必须为整分钟边界）；
 *    - nextRequestId 2→3；nextGuideTaskId 1→2（与已有计数不一致）；
 *    - 窗口行当前请求 1→2（引用不存在的请求）。
 * 3) 全部失败后断言内存仍是 MEDICAL 那一条请求的基准状态。
 * 4) 最后删除两个快照并调用 storage_load()：返回 1 表示“全新营业日”——
 *    内部 state_reset()，时钟回 OPEN_TIME_TICK(0)、dayClosed=0、无请求与
 *    引导任务、两个 next*Id 复位为 1、W1 空闲且 currentRequestId=-1、
 *    busyTicks=0、电梯回 IDLE/1 楼/占用 0，并创建 data/run.log 记录新营业日。 */
static void test_reject_and_new_day(void)
{
    char reqValid[TEST_TEXT_MAX];
    char resValid[TEST_TEXT_MAX];
    char buf[TEST_TEXT_MAX];

    clear_data();
    state_reset();
    /* 构造一条到达 0 tick、紧急度 1 的 SOCIAL 请求并立即调度：
     * W1 开始办理（开始 0、结束 72），用它生成最简单的合法快照。 */
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(storage_save() == 0);
    CHECK(read_text_file(REQ_PATH, reqValid, (int)sizeof(reqValid)) > 0);
    CHECK(read_text_file(RES_PATH, resValid, (int)sizeof(resValid)) > 0);
    CHECK(strstr(reqValid, "CIVIC_REQUESTS 1\ncount 1\nrequest 1 0 0 1 72 2 0 0 72\nEND_REQUESTS\n") != 0);
    CHECK(strstr(resValid, "CIVIC_RESOURCES 1\nnowTick 0\ndayClosed 0\nnextRequestId 2\nnextGuideTaskId 1\nwindows 4\n") != 0);
    CHECK(strstr(resValid, "window 0 1 0 1 0 0 0 0\n") != 0);
    CHECK(strstr(resValid, "elevator 1 1 0 0 0 8 0 0\n") != 0);
    CHECK(strstr(resValid, "guideCount 0\nEND_RESOURCES\n") != 0);

    /* 恢复初态，录入另一条 MEDICAL 请求（id 1），作为后续“失败加载不得改动
     * 内存”的比较基准。 */
    state_reset();
    CHECK(req_add(REQ_TYPE_MEDICAL, 0, 2) == 1);
    save_state_copy();

    /* 只存在一个快照文件（另一个缺失）：加载必须整体失败，内存保持原样。 */
    /* 先只写请求快照、删掉资源快照。 */
    CHECK(write_text_file(REQ_PATH, reqValid));
    remove(RES_PATH);
    CHECK(load_must_fail());
    remove(REQ_PATH);
    /* 反过来只保留资源快照。 */
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());

    /* 空文件：任一快照为空都视为格式错误。 */
    CHECK(write_text_file(REQ_PATH, ""));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, ""));
    CHECK(load_must_fail());

    /* 被截断的快照：缺少结束标记 END_REQUESTS / END_RESOURCES。 */
    CHECK(replace_text(reqValid, "END_REQUESTS\n", "", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "END_RESOURCES\n", "", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());

    /* 快照版本号不匹配（1→2）：当前实现只接受版本 1。 */
    CHECK(replace_text(reqValid, "CIVIC_REQUESTS 1", "CIVIC_REQUESTS 2", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "CIVIC_RESOURCES 1", "CIVIC_RESOURCES 2", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());

    /* 尾部多余内容、请求计数与行数不符，以及时长与业务类型不符的
     * 非法请求行，都必须被解析器识别并拒绝。 */
    CHECK(replace_text(reqValid, "END_REQUESTS\n", "EXTRA\nEND_REQUESTS\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(reqValid, "count 1\n", "count 2\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());
    CHECK(replace_text(reqValid, "request 1 0 0 1 72 2 0 0 72", "request 1 0 0 1 73 2 0 0 72", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, buf));
    CHECK(write_text_file(RES_PATH, resValid));
    CHECK(load_must_fail());

    /* 资源快照非法字段（dayClosed 越界、nowTick 未落在整分钟边界、
     * next*Id 与计数不一致）以及窗口引用了不存在的请求。 */
    CHECK(replace_text(resValid, "dayClosed 0", "dayClosed 2", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "nowTick 0\n", "nowTick 1\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "nextRequestId 2\n", "nextRequestId 3\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "nextGuideTaskId 1\n", "nextGuideTaskId 2\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());
    CHECK(replace_text(resValid, "window 0 1 0 1 0 0 0 0\n", "window 0 1 0 2 0 0 0 0\n", buf, (int)sizeof(buf)));
    CHECK(write_text_file(REQ_PATH, reqValid));
    CHECK(write_text_file(RES_PATH, buf));
    CHECK(load_must_fail());

    /* 上述每次失败都不得消耗或修改任何内存数据。 */
    CHECK(state_matches_saved());
    CHECK(requestCount == 1);
    CHECK(requests[0].id == 1);
    CHECK(requests[0].type == REQ_TYPE_MEDICAL);
    CHECK(windows[0].status == WINDOW_IDLE);

    /* 两个快照文件都不存在：视为新营业日。 */
    /* 删除两个快照后加载：应进入新营业日分支并创建日志文件，而不是报错。 */
    remove(REQ_PATH);
    remove(RES_PATH);
    CHECK(storage_load() == 1);
    CHECK(nowTick == OPEN_TIME_TICK);
    CHECK(dayClosed == 0);
    CHECK(requestCount == 0);
    CHECK(guideTaskCount == 0);
    CHECK(nextRequestId == 1);
    CHECK(nextGuideTaskId == 1);
    CHECK(windows[0].status == WINDOW_IDLE);
    CHECK(windows[0].currentRequestId == -1);
    CHECK(windows[0].busyTicks == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.floor == 1);
    CHECK(elevator.occupancy == 0);
    CHECK(file_exists(LOG_PATH));
}

/* 测试场景：营业中复杂状态的“保存—清空—加载”无损往返（规则 7.1–7.2）。
 *
 * 构造（从 t=0 空状态开始，每录入一条请求就调用一次 schedule_dispatch）：
 * - SOCIAL id1→W1 办理（0–72）；SOCIAL id2→W2 办理（0–72）；
 *   SOCIAL id3→W1 排队（W1 正在办理，故为 WAITING）；
 *   MEDICAL id4→W3 办理（0–96）；
 * - window_pause(3) 先暂停 W4，再录入 ENTERPRISE id5：唯一能办理
 *   ENTERPRISE 的 W4 已暂停，请求停在 WAITING 且未分配（windowId=-1）；
 * - 录入引导任务 (1→3,2) 占 id 1；推进 1 分钟（12 tick）：W1–W3 各累计
 *   busyTicks=12，W4 累计 pausedTicks=12；电梯在 tick 1 于 1 楼直接上客并
 *   上到 2 楼，tick 2 到 3 楼完成（任务 DONE），之后空闲；
 * - 再录入引导任务 (2→5,1) 占 id 2，保持 WAITING；此时 nowTick=12。
 *
 * 保存前断言：请求状态依次为 SERVING/W1、SERVING/W2、WAITING/W1、
 * SERVING/W3、WAITING/-1；W4 为 PAUSED 且 pausedTicks=12；W1–W3
 * busyTicks=12；guideTaskCount=2（id1 DONE、id2 WAITING）；电梯在 3 楼、
 * IDLE、占用 0。
 * 往返与恢复断言：storage_save()==0 → save_state_copy() → state_reset()
 * （确认请求已清零）→ storage_load()==0 → state_matches_saved()；再逐项
 * 核对 nowTick=12、5 条请求、nextRequestId=6、2 条引导任务、
 * nextGuideTaskId=3、W1 SERVING 且当前请求 1、W4 PAUSED 且 paused=12、
 * 排队请求 windowId=0 与未分配请求 windowId=-1、两条任务的状态，以及
 * 电梯 3 楼 IDLE。说明办理中、等待、暂停、未分配和已完成的电梯任务等
 * 混合状态都能无损保存和恢复。 */
static void test_round_trip_complex_state(void)
{
    clear_data();
    state_reset();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 1);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 2);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_SOCIAL, 0, 1) == 3);
    schedule_dispatch();
    CHECK(req_add(REQ_TYPE_MEDICAL, 0, 1) == 4);
    schedule_dispatch();
    /* W4（下标 3）先暂停，随后录入的 ENTERPRISE 请求暂时无法分配窗口。 */
    CHECK(window_pause(3) == 1);
    CHECK(req_add(REQ_TYPE_ENTERPRISE, 0, 1) == 5);
    schedule_dispatch();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    /* 推进 1 分钟：W1–W3 各计忙 12 tick，W4 计暂停 12 tick；
     * 电梯任务 (1→3,2) 在 tick 1 上客上行、tick 2 到达 3 楼完成，随后空闲。 */
    CHECK(sim_advance_minutes(1) == 12);
    CHECK(elevator_add_task(2, 5, 1) == 2);
    CHECK(nowTick == 12);
    CHECK(requestCount == 5);
    CHECK(requests[0].state == REQ_STATE_SERVING);
    CHECK(requests[0].windowId == 0);
    CHECK(requests[1].state == REQ_STATE_SERVING);
    CHECK(requests[1].windowId == 1);
    CHECK(requests[2].state == REQ_STATE_WAITING);
    CHECK(requests[2].windowId == 0);
    CHECK(requests[3].state == REQ_STATE_SERVING);
    CHECK(requests[3].windowId == 2);
    CHECK(requests[4].state == REQ_STATE_WAITING);
    CHECK(requests[4].windowId == -1);
    CHECK(windows[3].status == WINDOW_PAUSED);
    CHECK(windows[3].pausedTicks == 12);
    CHECK(windows[0].busyTicks == 12);
    CHECK(windows[1].busyTicks == 12);
    CHECK(windows[2].busyTicks == 12);
    CHECK(guideTaskCount == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.occupancy == 0);
    /* 保存当前复杂状态并记录内存镜像，随后清空全局状态再加载核对。 */
    CHECK(storage_save() == 0);
    save_state_copy();
    /* 先清空内存，确保后面比较的不是残留数据。 */
    state_reset();
    CHECK(requestCount == 0);
    /* 返回 0 表示两个快照都合法，并已用文件内容整体替换内存状态。 */
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(nowTick == 12);
    CHECK(requestCount == 5);
    CHECK(nextRequestId == 6);
    CHECK(guideTaskCount == 2);
    CHECK(nextGuideTaskId == 3);
    CHECK(windows[0].status == WINDOW_SERVING);
    CHECK(windows[0].currentRequestId == 1);
    CHECK(windows[3].status == WINDOW_PAUSED);
    CHECK(windows[3].pausedTicks == 12);
    CHECK(requests[2].windowId == 0);
    CHECK(requests[4].windowId == -1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_IDLE);
}

/* 测试场景：过渡状态（MOVING_EMPTY、MOVING_LOADED）与合法已收厅状态
 * 也必须通过快照校验并完整往返（规则 4 电梯移动、规则 7 快照校验）。
 *
 * 三段结构相同：clear_data() → state_reset() → 构造状态 → save_state_copy()
 * → storage_save()==0 → state_reset() → storage_load()==0 →
 * state_matches_saved()。
 * 1) 空载移动中：录入任务 (3→1,2) 后只调用一次 elevator_tick()。电梯不在
 *    3 楼，转 MOVING_EMPTY 从 1 楼空载上行：到 2 楼、目标 3、方向 UP，
 *    任务 RUNNING；尚未到达接人层，空驶计数不增加。加载后应仍为
 *    MOVING_EMPTY、2 楼、任务 RUNNING。
 * 2) 载客移动中：录入任务 (1→4,3) 后调用一次 elevator_tick()。电梯已在
 *    出发层 1 楼，直接上客 occupancy=3 并移动到 2 楼，目标 4、方向 UP、
 *    任务 RUNNING。加载后应保持 MOVING_LOADED 且占用 3 人。
 * 3) 已收厅：手工置 nowTick=ENTRY_CLOSE_TICK(7200)、dayClosed=1，且无任何
 *    请求和引导任务（满足收厅条件）。保存后 state_reset() 会把 dayClosed
 *    清回 0，再加载应恢复 dayClosed=1、nowTick=7200、requestCount=0。
 * 说明带移动状态的合法快照和收厅快照都不会被校验误拒。 */
static void test_moving_and_closed_snapshots(void)
{
    /* 第一段：MOVING_EMPTY（空载上行去接人）快照往返。 */
    clear_data();
    state_reset();
    CHECK(elevator_add_task(3, 1, 2) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    save_state_copy();
    CHECK(storage_save() == 0);
    state_reset();
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);

    /* 第二段：MOVING_LOADED（已上客、正在送客）快照往返。 */
    clear_data();
    state_reset();
    CHECK(elevator_add_task(1, 4, 3) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 2);
    CHECK(elevator.targetFloor == 4);
    CHECK(elevator.occupancy == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    save_state_copy();
    CHECK(storage_save() == 0);
    state_reset();
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 3);

    /* 第三段：无未完成工作、已收厅的合法快照往返。 */
    clear_data();
    state_reset();
    nowTick = ENTRY_CLOSE_TICK;
    dayClosed = 1;
    save_state_copy();
    CHECK(storage_save() == 0);
    state_reset();
    CHECK(dayClosed == 0);
    CHECK(storage_load() == 0);
    CHECK(state_matches_saved());
    CHECK(dayClosed == 1);
    CHECK(nowTick == ENTRY_CLOSE_TICK);
    CHECK(requestCount == 0);
}

/* 测试场景：run.log 的追加写入与时间戳换算式（规则 7 日志格式）。
 *
 * 时间戳 = 08:00:00 + nowTick × 5 秒（每个 tick 为 5 秒）。构造：
 * - nowTick=0（08:00）写 TEST log line one → 行首时间戳应为 [08:00:00]；
 * - nowTick=TICKS_PER_MINUTE(12)（08:01）写带格式参数的
 *   "TEST log line two %d"（参数 7）→ 时间戳 [08:01:00]、正文末尾为 7；
 *   读回整个文件并用 strstr 校验两行都存在，验证日志是追加而不是覆盖；
 * - nowTick=2*TICKS_PER_HOUR(1440)（10:00）再写 TEST log line three，
 *   重新读回校验时间戳 [10:00:00]。
 * 这些英文日志内容是测试数据（不能改动），不属于英文注释。 */
static void test_log_timestamps(void)
{
    char logText[TEST_TEXT_MAX];

    clear_data();
    state_reset();
    nowTick = 0;
    log_event("TEST log line one");
    /* 推进 12 tick（1 分钟）后写第二行，验证追加与分钟换算。 */
    nowTick = TICKS_PER_MINUTE;
    log_event("TEST log line two %d", 7);
    CHECK(read_text_file(LOG_PATH, logText, (int)sizeof(logText)) > 0);
    CHECK(strstr(logText, "[08:00:00] TEST log line one\n") != 0);
    CHECK(strstr(logText, "[08:01:00] TEST log line two 7\n") != 0);
    /* 推进到 2 小时（1440 tick）后写第三行，验证 10:00:00。 */
    nowTick = 2 * TICKS_PER_HOUR;
    log_event("TEST log line three");
    CHECK(read_text_file(LOG_PATH, logText, (int)sizeof(logText)) > 0);
    CHECK(strstr(logText, "[10:00:00] TEST log line three\n") != 0);
}

/* 测试入口：依次执行 T18 拒绝/新营业日、复杂状态往返、移动中/已收厅
 * 快照往返、日志时间戳四个场景，最后输出检查总数与失败数。 */
int main(void)
{
    test_reject_and_new_day();
    test_round_trip_complex_state();
    test_moving_and_closed_snapshots();
    test_log_timestamps();
    return test_finish("Storage tests");
}
