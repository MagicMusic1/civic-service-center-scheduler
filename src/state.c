#include "bank.h"
#include <string.h>

/*
 * state.c —— 全部共享全局变量的唯一定义与“新营业日”重置（负责人：A）。
 *
 * 设计约定：
 *   - 共享全局变量只在本文定义一次，其他模块通过 bank.h 的 extern 声明访问，
 *     避免重复定义；
 *   - 这些变量承载整个模拟器的运行时状态（虚拟时钟、请求表、窗口、电梯、
 *     引导任务），快照保存/加载（storage.c）也是围绕它们整体替换；
 *   - 本文件只负责“定义变量”和“恢复新营业日默认值”，不写运行日志、不保存快照。
 */

/* 共享状态：每个变量在本文档中恰好定义一次。                       */
/* 当前虚拟时间（tick，1 tick = 5 秒，08:00 = 0）；只有 sim.c 修改，见 bank.h。 */
int nowTick;
/* 收厅标志：0 营业中；1 已收厅（此后时间、录入和资源操作都被禁止，只能查看/保存）。 */
int dayClosed;
/* 下一个请求编号：成功录入请求时分配并自增，失败不消耗，因此单调递增、不回收。 */
int nextRequestId;
/* 下一个引导任务编号：成功创建任务时分配并自增，失败不消耗。 */
int nextGuideTaskId;
/* 请求表当前有效记录数（0..MAX_REQUESTS），新请求追加在 requests[requestCount] 处。 */
int requestCount;
/* 请求表：下标 0..requestCount-1 为有效记录，按录入顺序排列；容量 MAX_REQUESTS。 */
Request requests[MAX_REQUESTS];
/* 四个服务窗口的运行状态，下标 0..3 依次对应 W1..W4。 */
ServiceWindow windows[WINDOW_COUNT];
/* 唯一的客梯 E1 的运行状态。 */
Elevator elevator;
/* 引导任务表当前有效记录数（0..MAX_GUIDE_TASKS），新任务追加在尾部。 */
int guideTaskCount;
/* 引导任务表：下标 0..guideTaskCount-1 为有效记录，按创建顺序排列；
 * 已完成（DONE）的任务也保留在表中，用于总数上限判断和快照恢复。 */
GuideTask guideTasks[MAX_GUIDE_TASKS];

/* 把所有共享状态恢复为新营业日的默认值（规则第 2、3、4 节）：
 *   - nowTick = OPEN_TIME_TICK（08:00，即 0 tick），dayClosed = 0；
 *   - nextRequestId = nextGuideTaskId = 1；
 *   - 请求表清空（requestCount = 0，数组内容清零）；
 *   - 四个窗口全部回到 WINDOW_IDLE：pausePending = 0、currentRequestId = -1、
 *     completedCount 与 busyTicks/pausedTicks/maintTicks 全部清零；
 *   - 引导任务表清空（guideTaskCount = 0，数组内容清零）；
 *   - 电梯 E1 位于 1 楼、目标层 1 楼、方向 IDLE、occupancy = 0、状态 IDLE、
 *     容量 ELEVATOR_CAPACITY、空驶与超载计数清零。
 * 参数：无。返回值：无。
 * 副作用：只修改内存中的共享状态，不保存快照；不触碰 data/run.log
 * （运行日志归 storage.c 所有；启动时的新营业日日志 NEW_DAY 由 storage_load 记录）。
 * 调用时机：程序启动时先重置再尝试加载快照；两个快照都不存在时由 storage_load
 * 再次得到干净的新营业日状态。 */
void state_reset(void)
{
    int i;

    nowTick = OPEN_TIME_TICK;
    dayClosed = 0;
    nextRequestId = 1;
    nextGuideTaskId = 1;

    requestCount = 0;
    /* 清空请求数组，保证未使用槽位不残留旧数据（快照恢复也不会带上旧记录）。 */
    memset(requests, 0, sizeof(requests));

    /* 逐窗口恢复初始状态：currentRequestId 必须是 -1（表示没有正在办理的请求），
     * 其余标志与计时计数清零，避免新营业日继承上一日的利用率。 */
    for (i = 0; i < WINDOW_COUNT; ++i) {
        windows[i].status = WINDOW_IDLE;
        windows[i].pausePending = 0;
        windows[i].currentRequestId = -1;
        windows[i].completedCount = 0;
        windows[i].busyTicks = 0;
        windows[i].pausedTicks = 0;
        windows[i].maintTicks = 0;
    }

    guideTaskCount = 0;
    memset(guideTasks, 0, sizeof(guideTasks));

    /* 电梯初始状态（规则第 4.1 节）：1 楼待命、无方向、空载、无空驶/超载记录。 */
    elevator.floor = 1;
    elevator.targetFloor = 1;
    elevator.direction = ELEVATOR_DIR_IDLE;
    elevator.occupancy = 0;
    elevator.status = ELEVATOR_IDLE;
    elevator.capacity = ELEVATOR_CAPACITY;
    elevator.emptyRunCount = 0;
    elevator.overloadCount = 0;
}
