#include "bank.h"
#include <stdio.h>

/*
 * elevator.c - 简化电梯 E1 与引导任务（成员 D；规则冻结书 v1.1 第 4 节）
 *
 * 【对象与约束】
 *   - 引导任务：id、fromFloor/toFloor（1..5 且不相等）、count（1..8）、
 *     state（WAITING/RUNNING/DONE）；记录总数上限 MAX_GUIDE_TASKS=500（含 DONE，
 *     用于上限判断与快照恢复，已完成记录不删除）。
 *   - 电梯：floor（1..5）、targetFloor、direction（IDLE/UP/DOWN）、occupancy
 *     （0..ELEVATOR_CAPACITY=8）、status、capacity=8、emptyRunCount、overloadCount。
 *     初始在 1 楼、IDLE、occupancy=0、targetFloor=1、direction=IDLE。
 *   - 一次只执行一个任务（至多一个 RUNNING），不并客、不中途停靠，开关门与
 *     上下客不另加时间；每 tick（5 秒）最多移动一层。任务状态迁移：WAITING ->
 *     RUNNING 在电梯取中时，RUNNING -> DONE 在下客时。
 *
 * 【录入校验顺序（规则 4.2，顺序不可调换）】elevator_add_task()：
 *   1. 已收厅或 nowTick >= ENTRY_CLOSE_TICK（7200，即 18:00） -> GUIDE_ERR_CLOSED；
 *   2. 楼层不在 1..5、fromFloor==toFloor 或 count<1 -> GUIDE_ERR_INPUT（不计超载）；
 *   3. count > 8 -> overloadCount 加 1、记超载日志、GUIDE_ERR_OVERLOAD
 *      （不创建任务、不消耗 id、不记入任务表）；
 *   4. 电梯处于 MAINTENANCE -> GUIDE_ERR_MAINTENANCE（不消耗 id）；
 *   5. 引导任务记录数已达 MAX_GUIDE_TASKS(500) -> GUIDE_ERR_FULL；
 *   6. 成功：分配 id（nextGuideTaskId 自增）、state=WAITING、追加到队列尾，返回新 id。
 *   顺序为何重要：收厅后即使人数 >8 也返回 CLOSED 且不计超载；检修中提交 9 人
 *   仍先判为 OVERLOAD 并计超载（测试覆盖这一优先级）；满表时超载仍先判 OVERLOAD。
 *
 * 【每个 tick（elevator_tick，规则 4.3）】
 *   由 sim.c 在 tick 第 5 步（窗口调度之后）调用，每次最多移动一层，不保存快照。
 *   1. 收厅后直接返回（防御；正常收厅时已无未完成任务）；MAINTENANCE 本 tick 不移动。
 *   2. status==IDLE 且存在 WAITING 任务：取 id 最小（最早）的任务置为 RUNNING；
 *      若电梯已在出发层则立即上客（occupancy=count）并转 MOVING_LOADED，否则
 *      转 MOVING_EMPTY 去接人层，空载人数为 0；随后继续执行第 3 步，因此已在
 *      出发层的任务可在启动的同一 tick 载客并移动一层。
 *   3. MOVING_EMPTY / MOVING_LOADED 向 targetFloor 移动一层。
 *   4. 到达 targetFloor 时处理到达事件，且本 tick 不再移动：
 *      - MOVING_EMPTY 到达接人层：emptyRunCount 加 1（一次空载调位完成），上客，
 *        转 MOVING_LOADED，目标改为目的楼层，方向指向目的楼层；
 *      - MOVING_LOADED 到达目的层：occupancy 清零，转 IDLE，任务置 DONE。
 *   【空驶计数口径】只计“空载前往接人层”的完整调位：仅在 MOVING_EMPTY 到达
 *   接人层（第 4 步）时加 1；开始时已在出发层、载客运行、空闲不动、检修都不计。
 *
 * 【检修（规则 4.4）】
 *   开始检修仅当 status==IDLE、occupancy==0 且不存在 WAITING 或 RUNNING 任务；
 *   成功则转 MAINTENANCE，否则按原因拒绝并记日志、状态不变。检修中 elevator_tick
 *   不移动，新任务在录入第 4 步被拒。结束检修转回 IDLE（楼层保持不动），不自动
 *   接任务，下一次 tick 才按 4.3 取任务。收厅后禁止开始/结束检修。
 *
 * 【保存与调度责任】elevator_add_task / elevator_start_maintenance /
 *   elevator_end_maintenance 只校验、改状态并记日志，绝不自行保存快照，也不调用
 *   schedule_dispatch()（纯电梯操作与窗口排队/等待/利用率相互独立，规则 1 与
 *   4.2）；成功后的快照保存由 elevator_menu() 在命令成功后统一调用一次
 *   storage_save()。失败命令只提示并记日志，状态不变、不保存。
 */

/* 把 ElevatorStatus 枚举值转换为显示用的英文状态名：IDLE / MOVING_EMPTY /
 * MOVING_LOADED / MAINTENANCE；未知值返回 "UNKNOWN" 便于排查。
 * 仅用于界面输出，不参与业务判断。 */
static const char *elevator_status_name(int status)
{
    switch (status) {
    case ELEVATOR_IDLE: return "IDLE";
    case ELEVATOR_MOVING_EMPTY: return "MOVING_EMPTY";
    case ELEVATOR_MOVING_LOADED: return "MOVING_LOADED";
    case ELEVATOR_MAINTENANCE: return "MAINTENANCE";
    default: return "UNKNOWN";
    }
}

/* 把 ElevatorDirection 枚举值转换为显示用的英文方向名：IDLE / UP / DOWN；
 * 未知值返回 "UNKNOWN"。仅用于界面输出。 */
static const char *elevator_direction_name(int direction)
{
    switch (direction) {
    case ELEVATOR_DIR_IDLE: return "IDLE";
    case ELEVATOR_DIR_UP: return "UP";
    case ELEVATOR_DIR_DOWN: return "DOWN";
    default: return "UNKNOWN";
    }
}

/* 把 GuideTaskState 枚举值转换为显示用的英文状态名：WAITING / RUNNING / DONE；
 * 未知值返回 "UNKNOWN"。仅用于界面输出。 */
static const char *guide_state_name(int state)
{
    switch (state) {
    case GUIDE_TASK_WAITING: return "WAITING";
    case GUIDE_TASK_RUNNING: return "RUNNING";
    case GUIDE_TASK_DONE: return "DONE";
    default: return "UNKNOWN";
    }
}

/* direction_to - 根据目标楼层相对当前楼层的高低返回方向枚举。
 * 参数：fromFloor 当前（或出发）楼层；toFloor 目标楼层。
 * 返回值：toFloor > fromFloor -> ELEVATOR_DIR_UP；toFloor < fromFloor ->
 *   ELEVATOR_DIR_DOWN；相等 -> ELEVATOR_DIR_IDLE。
 * 本函数不校验楼层范围，也不修改任何状态。任务在录入时已保证 fromFloor !=
 *   toFloor，因此取任务相关的方向总是 UP 或 DOWN；相等分支用于防御与通用性。 */
static int direction_to(int fromFloor, int toFloor)
{
    if (toFloor > fromFloor) {
        return ELEVATOR_DIR_UP;
    }
    if (toFloor < fromFloor) {
        return ELEVATOR_DIR_DOWN;
    }
    return ELEVATOR_DIR_IDLE;
}

/* find_running_task - 查找当前正在执行的引导任务。
 * 参数：无。返回值：请求表中第一条 state==GUIDE_TASK_RUNNING 的任务指针；
 *   没有 RUNNING 任务时返回 0（空指针）。
 * 不变量：电梯一次只执行一个任务，因此至多有一条 RUNNING；线性扫描返回第一条。
 * 只读，不改变任务状态。 */
static GuideTask *find_running_task(void)
{
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_RUNNING) {
            return &guideTasks[i];
        }
    }
    return 0;
}

/* has_pending_task - 判断是否还有未完成的引导任务（WAITING 或 RUNNING）。
 * 参数：无。返回值：存在任一条 WAITING 或 RUNNING 返回 1，否则返回 0
 *   （DONE 记录不算未完成，不影响检修前置条件）。
 * 用途：开始电梯检修的前置条件之一（规则 4.4：不存在 WAITING 或 RUNNING 的
 *   引导任务时才允许检修），保证检修期间不会留下等待执行的任务。只读。 */
static int has_pending_task(void)
{
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_WAITING ||
            guideTasks[i].state == GUIDE_TASK_RUNNING) {
            return 1;
        }
    }
    return 0;
}

/* find_earliest_waiting_task - 在等待任务中找出最早创建（id 最小）的一条。
 * 参数：无。返回值：指向该任务的只读指针；没有 WAITING 任务时返回 0。
 * 为什么按 id：任务按创建顺序追加到队尾，id 单调递增，按 id 最小即 FIFO
 *   “最早的任务优先”；即使数组顺序与 id 顺序在加载或测试数据中不一致，按 id
 *   比较仍然得到同一结果。只读，不改变任务状态。 */
static const GuideTask *find_earliest_waiting_task(void)
{
    const GuideTask *best = 0;
    int i;

    for (i = 0; i < guideTaskCount; ++i) {
        const GuideTask *task = &guideTasks[i];

        if (task->state != GUIDE_TASK_WAITING) {
            continue;
        }
        if (best == 0 || task->id < best->id) {
            best = task;
        }
    }
    return best;
}

/* start_waiting_task - 电梯空闲并选中一条 WAITING 任务时，启动该任务。
 * 参数：task 指向 guideTasks 中待启动的任务（调用方已确认 state==WAITING）。
 * 返回值：无。
 * 动作：
 *   1. task->state 置为 RUNNING（WAITING -> RUNNING 发生在被电梯取中时）；
 *   2. 先把 occupancy 清 0，避免残留人数影响空载状态；
 *   3. 若电梯已在出发层（floor == fromFloor）：立即上客，occupancy=count，
 *      status=MOVING_LOADED，targetFloor=toFloor，direction 指向目的楼层，
 *      记 GUIDE_START（mode=LOADED）与 GUIDE_BOARD 日志；
 *      随后调用方在本 tick 的第 3 步会让电梯载客移动一层（这是“就在出发层”
 *      的情形，与“空车到达接人层的那一 tick 只上客、不再移动”不同）；
 *   4. 否则：status=MOVING_EMPTY，occupancy 保持 0，targetFloor=fromFloor，
 *      direction 指向接人楼层，记 GUIDE_START（mode=EMPTY）与 GUIDE_EMPTY_START
 *      日志；电梯本 tick 随后最多只移动到相邻一层，到达接人层时由 elevator_tick
 *      的第 4 步完成上客与空驶计数。
 * 副作用：task->state 与 elevator 的 status / occupancy / targetFloor / direction；
 *   写日志。不移动楼层（移动由调用方完成），不保存快照，不调度窗口。 */
static void start_waiting_task(GuideTask *task)
{
    task->state = GUIDE_TASK_RUNNING;
    elevator.occupancy = 0;
    if (elevator.floor == task->fromFloor) {
        elevator.status = ELEVATOR_MOVING_LOADED;
        elevator.occupancy = task->count;
        elevator.targetFloor = task->toFloor;
        elevator.direction = direction_to(elevator.floor, task->toFloor);
        log_event("GUIDE_START id=%d from=%d to=%d count=%d mode=LOADED",
                  task->id, task->fromFloor, task->toFloor, task->count);
        log_event("GUIDE_BOARD id=%d floor=%d count=%d",
                  task->id, elevator.floor, task->count);
    } else {
        elevator.status = ELEVATOR_MOVING_EMPTY;
        elevator.targetFloor = task->fromFloor;
        elevator.direction = direction_to(elevator.floor, task->fromFloor);
        log_event("GUIDE_START id=%d from=%d to=%d count=%d mode=EMPTY",
                  task->id, task->fromFloor, task->toFloor, task->count);
        log_event("GUIDE_EMPTY_START id=%d target=%d",
                  task->id, task->fromFloor);
    }
}

/* elevator_tick - 每个 5 秒 tick 推进电梯一步（规则 4.3；tick 第 5 步）。
 * 参数：无。返回值：无。
 * 调用者：sim.c 在每个 tick 的 schedule_dispatch() 之后调用一次。
 * 位置不变量：每次最多移动一层；到达后的上客/下客不额外耗时，且到达的那个
 *   tick 处理完到达事件就结束，不再继续移动。
 * 步骤：
 *   0. 收厅（dayClosed）后直接返回（收厅时正常已无未完成任务，防御性检查）；
 *      电梯处于 MAINTENANCE 时本 tick 不移动、不接任务、不计数，直接返回。
 *   1. 第 2 步：status==IDLE 且存在 WAITING 任务时，取 id 最小者启动
 *      （start_waiting_task）。若电梯已在出发层，启动后状态为 MOVING_LOADED，
 *      会在下面的第 3 步载客移动一层；若不在出发层，状态为 MOVING_EMPTY，
 *      第 3 步空载移动一层。没有等待任务时直接返回（IDLE 维持不动）。
 *   2. 第 3 步：MOVING_EMPTY / MOVING_LOADED 时比较 floor 与 targetFloor：
 *      低于目标则 floor++、方向 UP；高于目标则 floor--、方向 DOWN；相等则不动。
 *      用 if / else if 保证一个 tick 只走一层。
 *   3. 第 4 步：到达处理（只在 floor == targetFloor 时触发，因每次只走一层，
 *      不会越过目标层）：
 *      - MOVING_EMPTY 到达接人层：emptyRunCount++（本次空载调位完成，计入空驶），
 *        找到 RUNNING 任务后记 GUIDE_EMPTY_ARRIVE，上客 occupancy=running->count，
 *        转 MOVING_LOADED，targetFloor=running->toFloor，direction 指向目的楼层，
 *        记 GUIDE_BOARD；本 tick 到此结束；
 *        若内存中找不到 RUNNING 任务（不一致状态的防御分支）：仍已计数，
 *        将 occupancy 清 0、转 IDLE、targetFloor=floor、direction=IDLE。
 *      - MOVING_LOADED 到达目的层：occupancy 清 0、转 IDLE、targetFloor=floor、
 *        direction=IDLE；若找到 RUNNING 任务则将其置 DONE 并记 GUIDE_DONE；
 *        电梯停在目的层，等待下一次 tick 再取队首等待任务。
 * 空驶计数口径：仅第 4 步 MOVING_EMPTY 到达接人层时加 1（见模块头注释）。
 * 副作用：elevator.floor / targetFloor / direction / occupancy / status、
 *   emptyRunCount，任务 state 由 RUNNING 转 DONE；写日志。不保存快照、不调度窗口。 */
void elevator_tick(void)
{
    const GuideTask *waiting;
    GuideTask *running;

    if (dayClosed) {
        return;
    }
    if (elevator.status == ELEVATOR_MAINTENANCE) {
        return;
    }

    /* 第 2 步：空闲且有等待任务时，取最早的（id 最小的）一条启动。 */
    if (elevator.status == ELEVATOR_IDLE) {
        GuideTask *task;

        waiting = find_earliest_waiting_task();
        if (waiting == 0) {
            return;
        }
        /* find_earliest_waiting_task 返回只读指针，这里按 id 在表内找回可写指针；
         * 找不到时直接返回（理论上不会发生，属于防御分支）。 */
        task = 0;
        {
            int i;
            for (i = 0; i < guideTaskCount; ++i) {
                if (guideTasks[i].id == waiting->id) {
                    task = &guideTasks[i];
                    break;
                }
            }
        }
        if (task == 0) {
            return;
        }
        start_waiting_task(task);
    }

    /* 第 3 步：向 targetFloor 方向移动恰好一层。 */
    if (elevator.status == ELEVATOR_MOVING_EMPTY ||
        elevator.status == ELEVATOR_MOVING_LOADED) {
        if (elevator.floor < elevator.targetFloor) {
            elevator.floor++;
            elevator.direction = ELEVATOR_DIR_UP;
        } else if (elevator.floor > elevator.targetFloor) {
            elevator.floor--;
            elevator.direction = ELEVATOR_DIR_DOWN;
        }
    }

    /* 第 4 步：到达处理。本 tick 只移动一层，处理后不再额外移动。 */
    if (elevator.status == ELEVATOR_MOVING_EMPTY &&
        elevator.floor == elevator.targetFloor) {
        /* 空载到达接人层：先累计一次空驶，然后上客并改为载客去目的层。 */
        running = find_running_task();
        elevator.emptyRunCount++;
        if (running != 0) {
            log_event("GUIDE_EMPTY_ARRIVE id=%d floor=%d emptyRuns=%d",
                      running->id, elevator.floor, elevator.emptyRunCount);
            elevator.occupancy = running->count;
            elevator.status = ELEVATOR_MOVING_LOADED;
            elevator.targetFloor = running->toFloor;
            elevator.direction = direction_to(elevator.floor, running->toFloor);
            log_event("GUIDE_BOARD id=%d floor=%d count=%d",
                      running->id, elevator.floor, elevator.occupancy);
        } else {
            /* 防御分支：内存状态不一致（MOVING_EMPTY 却没有 RUNNING 任务）时，
             * 把电梯恢复为空闲停在当前层。空驶计数已经在上面加过。 */
            elevator.occupancy = 0;
            elevator.status = ELEVATOR_IDLE;
            elevator.targetFloor = elevator.floor;
            elevator.direction = ELEVATOR_DIR_IDLE;
        }
    } else if (elevator.status == ELEVATOR_MOVING_LOADED &&
               elevator.floor == elevator.targetFloor) {
        /* 载客到达目的层：清空人数并回到空闲，任务在下客时置 DONE。 */
        running = find_running_task();
        elevator.occupancy = 0;
        elevator.status = ELEVATOR_IDLE;
        elevator.targetFloor = elevator.floor;
        elevator.direction = ELEVATOR_DIR_IDLE;
        if (running != 0) {
            running->state = GUIDE_TASK_DONE;
            log_event("GUIDE_DONE id=%d floor=%d",
                      running->id, elevator.floor);
        }
    }
}

/* elevator_add_task - 校验并创建一条引导任务（规则 4.2）。
 * 参数：fromFloor 出发楼层；toFloor 目标楼层；count 人数。
 *   合法范围：fromFloor / toFloor 为 1..FLOOR_COUNT(5) 且不相等；count 至少 1，
 *   <= ELEVATOR_CAPACITY(8) 才创建任务，9 及以上视为超载拒绝。
 * 返回值：成功时返回新建任务的编号（> 0，取 nextGuideTaskId 后自增）；失败时
 *   返回 GUIDE_ERR_* 负码：GUIDE_ERR_CLOSED / INPUT / OVERLOAD / MAINTENANCE / FULL。
 * 校验顺序（规则 4.2，不可调换）：
 *   1. 已收厅或 nowTick >= ENTRY_CLOSE_TICK(7200, 18:00) -> CLOSED：记 GUIDE_REJECT
 *      （reason=CLOSED）；不消耗 id、不记超载、不创建任务；
 *   2. 楼层越界、fromFloor==toFloor 或 count<1 -> INPUT：记 GUIDE_REJECT（reason=INPUT）；
 *      这是无效输入，不算超载，overloadCount 不变；
 *   3. count > ELEVATOR_CAPACITY(8) -> OVERLOAD：overloadCount 加 1，记
 *      GUIDE_REJECT（reason=OVERLOAD，含累计超载数）；不创建任务、不消耗 id；
 *      由于排在检修与满表检查之前，检修中或满表时提交超载人数仍返回 OVERLOAD；
 *   4. 电梯处于 MAINTENANCE -> MAINTENANCE：记 GUIDE_REJECT（reason=MAINTENANCE）；
 *   5. guideTaskCount >= MAX_GUIDE_TASKS(500) -> FULL：记 GUIDE_REJECT（reason=FULL）；
 *   6. 成功：id = nextGuideTaskId 并自增；把字段写入 guideTasks[guideTaskCount]，
 *      state 置 WAITING，guideTaskCount 加 1，记 GUIDE_CREATE，返回 id。
 * 任务追加在记录表尾部；后续由 elevator_tick 按 id 最小（最早）取用。
 * 副作用：成功时追加记录、推进 nextGuideTaskId；超载时增加 overloadCount；
 *   所有分支都写日志。不保存快照、不调度窗口、不移动电梯（调用方负责保存）。
 * 不变量：成功创建的任务满足 1 <= count <= 8 且 fromFloor != toFloor；已分配的
 *   id 永不复用，DONE 记录仍保留在表中用于 500 上限判断。 */
int elevator_add_task(int fromFloor, int toFloor, int count)
{
    int i;

    /* 1. 已收厅或已到 18:00 录入截止：拒绝，不记超载。 */
    if (dayClosed || nowTick >= ENTRY_CLOSE_TICK) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=CLOSED",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_CLOSED;
    }
    /* 2. 基本输入合法性：楼层越界、出发与目标同层、人数 < 1 均为 INPUT；
     *    无效输入不改变 overloadCount。 */
    if (fromFloor < 1 || fromFloor > FLOOR_COUNT ||
        toFloor < 1 || toFloor > FLOOR_COUNT ||
        fromFloor == toFloor || count < 1) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=INPUT",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_INPUT;
    }
    /* 3. 超过容量视为一次超载拒绝：计数加 1 并记日志，不创建任务、不消耗 id。 */
    if (count > ELEVATOR_CAPACITY) {
        elevator.overloadCount++;
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=OVERLOAD overloads=%d",
                  fromFloor, toFloor, count, elevator.overloadCount);
        return GUIDE_ERR_OVERLOAD;
    }
    /* 4. 检修中拒绝新任务（在超载之后、满表之前判断，顺序见函数头注释）。 */
    if (elevator.status == ELEVATOR_MAINTENANCE) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=MAINTENANCE",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_MAINTENANCE;
    }
    /* 5. 引导任务记录表已满（500 条，含已完成记录）。 */
    if (guideTaskCount >= MAX_GUIDE_TASKS) {
        log_event("GUIDE_REJECT from=%d to=%d count=%d reason=FULL",
                  fromFloor, toFloor, count);
        return GUIDE_ERR_FULL;
    }
    /* 6. 成功：分配 id、以 WAITING 状态追加到记录表尾部、写创建日志并返回 id。 */
    i = nextGuideTaskId;
    nextGuideTaskId++;
    guideTasks[guideTaskCount].id = i;
    guideTasks[guideTaskCount].fromFloor = fromFloor;
    guideTasks[guideTaskCount].toFloor = toFloor;
    guideTasks[guideTaskCount].count = count;
    guideTasks[guideTaskCount].state = GUIDE_TASK_WAITING;
    guideTaskCount++;
    log_event("GUIDE_CREATE id=%d from=%d to=%d count=%d",
              i, fromFloor, toFloor, count);
    return i;
}

/* elevator_start_maintenance - 尝试开始电梯检修（规则 4.4）。
 * 参数：无。返回值：1 = 已进入 MAINTENANCE；0 = 被拒绝（状态不变）。
 * 允许条件（必须同时满足）：未收厅；当前不是 MAINTENANCE；
 *   status == ELEVATOR_IDLE 且 occupancy == 0；不存在 WAITING 或 RUNNING 的
 *   引导任务（has_pending_task() 为假）。
 * 拒绝顺序与原因码：
 *   - dayClosed -> CLOSED；
 *   - 已处于 MAINTENANCE -> ALREADY_MAINTENANCE；
 *   - 不是 IDLE 或 occupancy != 0（正在空载/载客移动等） -> BUSY；
 *   - 还有 WAITING 或 RUNNING 任务 -> TASKS_PENDING。
 *   每个拒绝分支只打印英文提示并记 ELEV_MAINT_REJECT 日志，不改变任何状态。
 * 成功动作：status 改为 MAINTENANCE；occupancy 清 0；targetFloor 置为当前
 *   floor；direction 置 IDLE；记 ELEV_MAINT_START（含 floor）；打印提示；返回 1。
 *   楼层不因开始检修而改变；检修期间 elevator_tick 不移动，且新任务在
 *   elevator_add_task() 第 4 步被拒。由于进入检修前确认没有未完成任务，
 *   不会出现“任务执行到一半被检修打断”的情况。
 * 快照：本函数不保存，由 elevator_menu() 在返回 1 后统一保存一次；也不调度窗口。 */
int elevator_start_maintenance(void)
{
    if (dayClosed) {
        printf("Elevator maintenance rejected: the center is closed.\n");
        log_event("ELEV_MAINT_REJECT reason=CLOSED");
        return 0;
    }
    if (elevator.status == ELEVATOR_MAINTENANCE) {
        printf("Elevator maintenance rejected: already under maintenance.\n");
        log_event("ELEV_MAINT_REJECT reason=ALREADY_MAINTENANCE");
        return 0;
    }
    if (elevator.status != ELEVATOR_IDLE || elevator.occupancy != 0) {
        printf("Elevator maintenance rejected: elevator is not idle and empty.\n");
        log_event("ELEV_MAINT_REJECT reason=BUSY");
        return 0;
    }
    if (has_pending_task()) {
        printf("Elevator maintenance rejected: waiting or running guide tasks exist.\n");
        log_event("ELEV_MAINT_REJECT reason=TASKS_PENDING");
        return 0;
    }
    elevator.status = ELEVATOR_MAINTENANCE;
    elevator.occupancy = 0;
    elevator.targetFloor = elevator.floor;
    elevator.direction = ELEVATOR_DIR_IDLE;
    log_event("ELEV_MAINT_START floor=%d", elevator.floor);
    printf("Elevator maintenance started.\n");
    return 1;
}

/* elevator_end_maintenance - 结束电梯检修（规则 4.4）。
 * 参数：无。返回值：1 = 已结束检修并回到 IDLE；0 = 被拒绝（状态不变）。
 * 允许条件：未收厅（否则 CLOSED）且当前 status == MAINTENANCE（否则
 *   NOT_MAINTENANCE）；拒绝分支只打印提示并记 ELEV_MAINT_REJECT 日志。
 * 成功动作：status 改为 IDLE；occupancy 清 0；targetFloor 置为当前 floor；
 *   direction 置 IDLE；记 ELEV_MAINT_END（含 floor）；打印提示；返回 1。
 *   楼层在检修开始与结束时都不自动改变（电梯停在检修前所在楼层）。
 *   本命令不自动接任务：即使队列里已有 WAITING 任务，它也保持 WAITING，
 *   等下一次 elevator_tick() 才按 4.3 的“空闲时取最早任务”规则启动。
 * 快照：本函数不保存，由 elevator_menu() 在返回 1 后统一保存一次；也不调度窗口。 */
int elevator_end_maintenance(void)
{
    if (dayClosed) {
        printf("Elevator maintenance end rejected: the center is closed.\n");
        log_event("ELEV_MAINT_REJECT reason=CLOSED");
        return 0;
    }
    if (elevator.status != ELEVATOR_MAINTENANCE) {
        printf("Elevator maintenance end rejected: not under maintenance.\n");
        log_event("ELEV_MAINT_REJECT reason=NOT_MAINTENANCE");
        return 0;
    }
    elevator.status = ELEVATOR_IDLE;
    elevator.occupancy = 0;
    elevator.targetFloor = elevator.floor;
    elevator.direction = ELEVATOR_DIR_IDLE;
    log_event("ELEV_MAINT_END floor=%d", elevator.floor);
    printf("Elevator maintenance ended; it will take new tasks on the next tick.\n");
    return 1;
}

/* elevator_show - 只读显示电梯当前状态与全部引导任务（界面文本为英文 ASCII）。
 * 输出内容：当前时间与 tick、OPEN/CLOSED；电梯所在楼层、目标楼层、方向、占用
 *   人数/容量、状态；空驶次数与超载拒绝次数；引导任务总数；以及每条任务的
 *   ID / From / To / Count / State 一行表。没有任务时打印 (none) 并返回。
 * clockText 为 16 字节局部缓冲，足够容纳 ui_format_clock() 的 “HH:MM:SS”。
 * 不修改状态、不写日志、不调度、不保存快照。 */
static void elevator_show(void)
{
    char clockText[16];
    int i;

    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("\n--- Elevator E1 at %s (ticks %d, %s) ---\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("Floor: %d  Target: %d  Direction: %s  Occupancy: %d/%d  Status: %s\n",
           elevator.floor, elevator.targetFloor,
           elevator_direction_name(elevator.direction), elevator.occupancy,
           elevator.capacity, elevator_status_name(elevator.status));
    printf("Empty runs: %d  Overload rejections: %d\n",
           elevator.emptyRunCount, elevator.overloadCount);
    printf("\nGuide tasks: %d\n", guideTaskCount);
    if (guideTaskCount == 0) {
        printf("(none)\n");
        return;
    }
    printf("%-6s %-6s %-5s %-7s %-8s\n", "ID", "From", "To", "Count", "State");
    for (i = 0; i < guideTaskCount; ++i) {
        const GuideTask *task = &guideTasks[i];
        printf("%-6d %-6d %-5d %-7d %-8s\n",
               task->id, task->fromFloor, task->toFloor, task->count,
               guide_state_name(task->state));
    }
}

/* elevator_menu_add_task - “提交引导任务”的交互录入与结果提示。
 * 交互读入：出发楼层（1..5）、目标楼层（1..5）、人数（1..99）。
 *   这里只做输入范围限制：人数上限 99 是为了让超载人数也能被读入并交给
 *   elevator_add_task() 判定为 OVERLOAD 并计入超载次数；楼层相同、9 人及以上
 *   等业务校验全部由 elevator_add_task() 负责，菜单层不重复判断。
 *   任一 ui_input_range 返回 0（EOF 或读入失败）时直接返回：不调用命令、不保存。
 * 调用 elevator_add_task() 后按返回码提示：
 *   - 返回 > 0：成功，任务以 WAITING 追加，打印新任务编号；随后调用 storage_save()
 *     保存快照，失败仅提示警告（内存状态保留，下一次成功状态变更再尝试）；
 *   - GUIDE_ERR_CLOSED / INPUT / OVERLOAD / MAINTENANCE / FULL：分别打印固定英文
 *     原因提示；其他未知负码打印通用拒绝提示（防御）。
 * 引导任务与窗口排队相互独立，因此成功或失败都不调用 schedule_dispatch()。
 * 返回：无。副作用：可能创建任务、计超载、写日志、保存快照；提示文本固定英文 ASCII。 */
static void elevator_menu_add_task(void)
{
    int fromFloor;
    int toFloor;
    int count;
    int result;

    if (!ui_input_range("From floor (1-5): ", 1, FLOOR_COUNT, &fromFloor)) {
        return;
    }
    if (!ui_input_range("To floor (1-5): ", 1, FLOOR_COUNT, &toFloor)) {
        return;
    }
    if (!ui_input_range("Passengers (1-99; over 8 is recorded as overload): ",
                        1, 99, &count)) {
        return;
    }
    result = elevator_add_task(fromFloor, toFloor, count);
    if (result > 0) {
        printf("Guide task #%d accepted (WAITING).\n", result);
        /* 成功创建后才保存快照；保存失败只警告，不回滚内存状态。 */
        if (storage_save() != 0) {
            printf("Warning: snapshot could not be saved; state remains in memory.\n");
        }
    } else if (result == GUIDE_ERR_CLOSED) {
        printf("Guide task rejected: center closed or 18:00 entry cutoff reached.\n");
    } else if (result == GUIDE_ERR_INPUT) {
        printf("Guide task rejected: floors must be 1-5 with from != to, and passengers must be at least 1.\n");
    } else if (result == GUIDE_ERR_OVERLOAD) {
        printf("Guide task rejected: more than 8 passengers; overload recorded.\n");
    } else if (result == GUIDE_ERR_MAINTENANCE) {
        printf("Guide task rejected: elevator is under maintenance.\n");
    } else if (result == GUIDE_ERR_FULL) {
        printf("Guide task rejected: guide task table is full.\n");
    } else {
        printf("Guide task rejected.\n");
    }
}

/* elevator_menu - “电梯引导（E1）”交互菜单（规则 4.2、4.4、7.3）。
 * 菜单项：1 提交引导任务；2 查看电梯与任务；3 开始检修；4 结束检修；0 返回。
 * 流程：ui_input_range 读入 0..4；读入失败（EOF）或 0 时退出菜单。
 *   1 -> elevator_menu_add_task()：成功时由它自行保存一次快照；
 *   2 -> 只调用 elevator_show()，不产生状态变化、不保存；
 *   3 / 4 -> 调用开始/结束检修函数，只有返回 1（成功）才在菜单层调用一次
 *     storage_save()；返回 0（被拒绝）说明状态未变，不保存（规则：命令失败
 *     不产生状态变化）；保存失败只打印警告，不回滚内存状态，等待下一次成功
 *     状态变更时再尝试保存。
 * 本菜单不推进时间（tick 只由 sim.c 推进），也不调用 schedule_dispatch()
 * （纯电梯操作不触发窗口调度）。每次循环都重新显示菜单，直到用户选择 0。 */
void elevator_menu(void)
{
    int choice;

    for (;;) {
        printf("\n--- Elevator guidance (E1) ---\n");
        printf("1. Submit a guide task\n");
        printf("2. View elevator and guide tasks\n");
        printf("3. Start elevator maintenance\n");
        printf("4. End elevator maintenance\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 4, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 1) {
            elevator_menu_add_task();
            continue;
        }
        if (choice == 2) {
            elevator_show();
            continue;
        }
        if (choice == 3) {
            if (elevator_start_maintenance()) {
                /* 检修开始成功才保存快照；失败仅提示警告，不回滚内存状态。 */
                if (storage_save() != 0) {
                    printf("Warning: snapshot could not be saved; state remains in memory.\n");
                }
            }
            continue;
        }
        if (choice == 4) {
            if (elevator_end_maintenance()) {
                /* 检修结束成功才保存快照；失败仅提示警告，不回滚内存状态。 */
                if (storage_save() != 0) {
                    printf("Warning: snapshot could not be saved; state remains in memory.\n");
                }
            }
            continue;
        }
    }
}
