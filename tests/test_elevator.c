/*
 * test_elevator.c - 简化电梯 E1 的状态机、引导任务录入与检修规则测试。
 *
 * 对应《规则冻结_v1.1》第 4 节（4.1 字段与初始状态、4.2 录入校验及顺序、
 * 4.3 每个 5 秒 tick 的推进与到达事件、4.4 检修），覆盖验收场景
 * T19（引导任务 18:00 录入截止与 500 条上限）和 T20（满载 8 人可载、
 * 9 人拒绝并计超载）。tick 推进通过 elevator_tick() 直接驱动，
 * 断言只关注电梯字段、引导任务状态与空驶/超载计数。
 */
#include "bank.h"
#include "test_support.h"
#include <string.h>

/* 断言电梯处于“空闲停在 floor”的稳定状态：状态 IDLE、当前楼层与目标楼层
 * 都等于 floor、方向 IDLE、占用人数 0。用于任务完成后的收尾断言。 */
static void check_idle_at(int floor)
{
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.floor == floor);
    CHECK(elevator.targetFloor == floor);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
}

/* 测试场景：电梯初始字段与引导任务录入校验顺序（规则 4.1、4.2；T20 边界）。
 *
 * 初始状态：1 楼、IDLE、occupancy=0、targetFloor=1、方向 IDLE、
 * 容量 ELEVATOR_CAPACITY(8)、空驶/超载计数 0、任务表为空、nextGuideTaskId=1。
 * 录入校验（按规则 4.2 顺序：是否截止 → 输入合法性 → 超载 → 检修 → 满表）：
 * - fromFloor=0、fromFloor=6 越界；(3,3) 起止同层；count=0 与 count=-1 人数非法：
 *   均返回 GUIDE_ERR_INPUT，不创建任务、不消耗 id、不改变超载计数；
 * - (1,3,2) 合法：返回 id 1，任务字段正确、状态 WAITING，nextGuideTaskId 变 2；
 *   仅录入任务不会让电梯离开 IDLE；
 * - count=9 超过容量 8：返回 GUIDE_ERR_OVERLOAD 且 overloadCount 加 1，
 *   不创建任务、不消耗 id（T20 的超载边界）；
 * - (1,1,9) 同时“同层 + 超载”：输入校验先于超载，返回 GUIDE_ERR_INPUT，
 *   overloadCount 不增加；
 * - count=8 恰好满载：成功返回 id 2（T20 的可载边界），不增加超载计数，
 *   nextGuideTaskId 递增到 3。 */
static void test_initial_state_and_entry_validation(void)
{
    state_reset();
    CHECK(elevator.floor == 1);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.capacity == ELEVATOR_CAPACITY);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(elevator.overloadCount == 0);
    CHECK(guideTaskCount == 0);
    CHECK(nextGuideTaskId == 1);
    CHECK(elevator_add_task(0, 2, 1) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(6, 2, 1) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(3, 3, 2) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(1, 3, 0) == GUIDE_ERR_INPUT);
    CHECK(elevator_add_task(1, 3, -1) == GUIDE_ERR_INPUT);
    CHECK(elevator.overloadCount == 0);
    CHECK(guideTaskCount == 0);
    CHECK(nextGuideTaskId == 1);
    /* 合法任务：from!=to 且人数 2 在 1..8 内，应成功并分配 id 1。 */
    CHECK(elevator_add_task(1, 3, 2) == 1);
    CHECK(guideTaskCount == 1);
    CHECK(guideTasks[0].id == 1);
    CHECK(guideTasks[0].fromFloor == 1);
    CHECK(guideTasks[0].toFloor == 3);
    CHECK(guideTasks[0].count == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_WAITING);
    CHECK(nextGuideTaskId == 2);
    CHECK(elevator.status == ELEVATOR_IDLE);
    /* 9 人超过容量 8：返回超载错误，记录一次超载，不消耗 id、不创建任务。 */
    CHECK(elevator_add_task(1, 3, 9) == GUIDE_ERR_OVERLOAD);
    CHECK(elevator.overloadCount == 1);
    CHECK(guideTaskCount == 1);
    CHECK(nextGuideTaskId == 2);
    /* (1,1,9) 同时违反输入与容量：输入校验在前，返回输入错误且不计超载。 */
    CHECK(elevator_add_task(1, 1, 9) == GUIDE_ERR_INPUT);
    CHECK(elevator.overloadCount == 1);
    /* 恰好 8 人：满载合法，成功分配 id 2，nextGuideTaskId 递增到 3。 */
    CHECK(elevator_add_task(1, 3, 8) == 2);
    CHECK(elevator.overloadCount == 1);
    CHECK(guideTasks[1].id == 2);
    CHECK(guideTasks[1].count == 8);
    CHECK(nextGuideTaskId == 3);
}

/* 测试场景：电梯已在出发层时立即上客，并在同一 tick 移动一层（规则 4.3）。
 *
 * 第一段（上行）：t=0 任务 (1→3,2)。第 1 个 tick：任务 WAITING→RUNNING，
 * 因电梯就在 1 楼直接上客 occupancy=2、状态 MOVING_LOADED、目标 3、方向 UP，
 * 随后同 tick 移动一层到 2 楼；因为不是“空载前往接人层”，emptyRunCount 仍为 0。
 * 第 2 个 tick：移动到 3 楼并到达目标，任务变 DONE，电梯回到 IDLE、
 * 停在 3 楼、占用清零；check_idle_at(3) 校验楼层/目标/方向/占用。
 * 第二段（下行）：手动把电梯放在 5 楼，任务 (5→2,3)。三个 tick 依次为
 * 上客并下行到 4 楼（targetFloor=2、DOWN、occupancy=3、RUNNING）、到 3 楼、
 * 到 2 楼完成并回到 IDLE；同样不产生空驶计数。
 * 验证：开始任务时已在出发层，本 tick 可以载客并移动一层；每次最多一层。 */
static void test_same_floor_boarding_and_up_trip(void)
{
    state_reset();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(elevator.floor == 2);
    CHECK(elevator.emptyRunCount == 0);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    check_idle_at(3);
    CHECK(elevator.emptyRunCount == 0);
    CHECK(elevator.overloadCount == 0);

    /* 第二段：下行方向，电梯已在 5 楼，任务 5→2、3 人，逐 tick 验证下行与完成。 */
    state_reset();
    elevator.floor = 5;
    elevator.targetFloor = 5;
    CHECK(elevator_add_task(5, 2, 3) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 4);
    CHECK(elevator.targetFloor == 2);
    CHECK(elevator.direction == ELEVATOR_DIR_DOWN);
    CHECK(elevator.occupancy == 3);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    elevator_tick();
    CHECK(elevator.floor == 2);
    check_idle_at(2);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(elevator.emptyRunCount == 0);
}

/* 测试场景：空载调位前往接人层，以及“空载到达接人层的 tick 只上客、
 * 不再额外移动”的边界（规则 4.3 第 2–4 步与空驶计时口径）。
 *
 * 构造：电梯在 1 楼，任务 (3→1,2)，即需要先空载上到 3 楼接人。
 * 第 1 个 tick：任务变 RUNNING，因不在出发层转为 MOVING_EMPTY、occupancy=0、
 * 目标 3、方向 UP，并移动一层到 2 楼；尚未到达接人层，emptyRunCount=0。
 * 第 2 个 tick：移动到 3 楼到达接人层，此时才 emptyRunCount++ 变为 1，
 * 随即上客 occupancy=2、转 MOVING_LOADED、目标 1、方向 DOWN；
 * 本 tick 不再继续下行，仍停在 3 楼。
 * 第 3、4 个 tick：依次到 2 楼、1 楼，到达 1 楼后任务 DONE，电梯 IDLE、
 * occupancy=0，emptyRunCount 保持 1（只计一次完整的空载接人调位）。
 * 第 5 个 tick：没有新任务，电梯保持 DONE/IDLE 不动，也不增加空驶次数。
 * 验证：空驶只在“空载移动后到达接人层”时计 1 次；已到达后不再多走一层。 */
static void test_empty_run_then_loaded_trip(void)
{
    state_reset();
    CHECK(elevator_add_task(3, 1, 2) == 1);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator.emptyRunCount == 0);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 2);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_DOWN);
    CHECK(elevator.emptyRunCount == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    elevator_tick();
    CHECK(elevator.floor == 2);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.emptyRunCount == 1);
    elevator_tick();
    CHECK(elevator.floor == 1);
    check_idle_at(1);
    CHECK(elevator.emptyRunCount == 1);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    check_idle_at(1);
    CHECK(elevator.emptyRunCount == 1);
}

/* 测试场景：FIFO 取任务、满载 8 人的执行，以及“一次只执行一个任务、
 * 不中途停靠/不并客”的边界（规则 4.2、4.3；T20 满载）。
 *
 * 构造：先录入 task1=(1→5,8) 满载，再录入 task2=(1→3,2)；
 * 虽然 task2 的出发层也是电梯当前所在的 1 楼，仍必须等 task1 完成。
 * 第 1 个 tick：取最早（id 最小）的 task1，RUNNING；task2 保持 WAITING；
 * 立即上客 8 人、MOVING_LOADED、上行到 2 楼。
 * 第 2、3 个 tick：到 3、4 楼，task2 一直 WAITING（即使电梯经过其出发层，
 * 也不中途接第二个任务）。
 * 第 4 个 tick：到 5 楼，task1 DONE，电梯 IDLE、occupancy=0；
 * task2 本 tick 不被取走（取任务只发生在 tick 开始且状态为 IDLE 时）。
 * 第 5 个 tick：task2 RUNNING，从 5 楼空载下行去 1 楼：先下到 4 楼，
 * 目标 1、方向 DOWN，emptyRunCount=0。
 * 第 6–8 个 tick：下到 3、2、1 楼；到达 1 楼时 emptyRunCount++ 变为 1，
 * 上客 2 人、转 MOVING_LOADED、目标 3、方向 UP，本 tick 不再上行。
 * 第 9、10 个 tick：上行到 2 楼、3 楼；到 3 楼 task2 DONE，回到 IDLE，
 * 空驶计数保持 1。验证满载任务可正常执行且后续任务只在电梯空闲的下一 tick 才被取走。 */
static void test_fifo_full_capacity_and_single_task(void)
{
    state_reset();
    CHECK(elevator_add_task(1, 5, 8) == 1);
    CHECK(elevator_add_task(1, 3, 2) == 2);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 8);
    CHECK(elevator.floor == 2);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    elevator_tick();
    CHECK(elevator.floor == 4);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    elevator_tick();
    CHECK(elevator.floor == 5);
    CHECK(guideTasks[0].state == GUIDE_TASK_DONE);
    CHECK(guideTasks[1].state == GUIDE_TASK_WAITING);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator.occupancy == 0);
    elevator_tick();
    CHECK(guideTasks[1].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_EMPTY);
    CHECK(elevator.floor == 4);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_DOWN);
    CHECK(elevator.emptyRunCount == 0);
    elevator_tick();
    CHECK(elevator.floor == 3);
    elevator_tick();
    CHECK(elevator.floor == 2);
    elevator_tick();
    CHECK(elevator.floor == 1);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.occupancy == 2);
    CHECK(elevator.targetFloor == 3);
    CHECK(elevator.direction == ELEVATOR_DIR_UP);
    CHECK(elevator.emptyRunCount == 1);
    elevator_tick();
    CHECK(elevator.floor == 2);
    CHECK(guideTasks[1].state == GUIDE_TASK_RUNNING);
    elevator_tick();
    CHECK(elevator.floor == 3);
    CHECK(guideTasks[1].state == GUIDE_TASK_DONE);
    check_idle_at(3);
    CHECK(elevator.emptyRunCount == 1);
}

/* 测试场景：电梯检修的开始/结束条件、检修期间行为与录入校验顺序
 * （规则 4.4、4.2；T19 部分）。
 *
 * 第一段（纯检修状态迁移）：1 楼 IDLE 时可开始检修，状态变 MAINTENANCE，
 * 楼层/目标仍为 1、方向 IDLE、occupancy=0；检修中再次开始检修被拒绝；
 * 结束检修回到 IDLE；非检修状态结束检修被拒绝。
 * 第二段（有任务时不能检修，检修中拒绝新任务）：
 * - 录入任务 (1→3,2) 后，即使电梯状态仍为 IDLE，也因存在 WAITING 任务
 *   无法开始检修（返回 0 且状态不变）；任务开始办理（MOVING_LOADED）时同样拒绝；
 * - 任务办完回到 IDLE 后可以开始检修；此时电梯在 3 楼；
 * - 检修中录入 (1→2,1) 返回 GUIDE_ERR_MAINTENANCE，任务数不变；
 *   elevator_tick() 不移动（楼层仍为 3），状态仍 MAINTENANCE；
 * - 检修中再次开始检修被拒绝；录入 (1,2,9) 返回 GUIDE_ERR_OVERLOAD 且
 *   overloadCount=1（超载校验先于检修校验）；随后录入 (1,2,0) 返回
 *   GUIDE_ERR_INPUT 且超载计数不再增加（输入校验先于超载）；
 * - 结束检修回到 IDLE 后，录入 (1,2,1) 成功拿到 id 2，说明此前被拒的录入
 *   都没有消耗 id。
 * 第三段（结束检修不自动接任务）：手工构造“MAINTENANCE + 一条 WAITING 任务
 * (1→4,1)”，结束检修后状态 IDLE、任务仍 WAITING、楼层仍 1；
 * 等到下一个 elevator_tick() 才取任务（RUNNING）、在 1 楼直接上客并上行到 2 楼
 * （MOVING_LOADED）。验证规则 4.4“结束检修不自动接任务，下一次 tick 再取”。 */
static void test_maintenance_rules(void)
{
    int floorBefore;

    state_reset();
    CHECK(elevator_start_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_MAINTENANCE);
    CHECK(elevator.floor == 1);
    CHECK(elevator.targetFloor == 1);
    CHECK(elevator.direction == ELEVATOR_DIR_IDLE);
    CHECK(elevator.occupancy == 0);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator_end_maintenance() == 0);

    /* 第二段：存在待办/办理中任务时不能开始检修；检修中拒绝新任务且不移动。 */
    state_reset();
    CHECK(elevator_add_task(1, 3, 2) == 1);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator.status == ELEVATOR_IDLE);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    elevator_tick();
    check_idle_at(3);
    CHECK(elevator_start_maintenance() == 1);
    floorBefore = elevator.floor;
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_MAINTENANCE);
    CHECK(guideTaskCount == 1);
    elevator_tick();
    CHECK(elevator.floor == floorBefore);
    CHECK(elevator.status == ELEVATOR_MAINTENANCE);
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_add_task(1, 2, 9) == GUIDE_ERR_OVERLOAD);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_add_task(1, 2, 0) == GUIDE_ERR_INPUT);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(elevator_add_task(1, 2, 1) == 2);

    /* 结束检修只把状态改回 IDLE，不会静默接走已排队的任务；
     * 排队任务要到下一次 elevator_tick() 才开始。 */
    state_reset();
    elevator.status = ELEVATOR_MAINTENANCE;
    guideTaskCount = 1;
    nextGuideTaskId = 2;
    memset(&guideTasks[0], 0, sizeof(guideTasks[0]));
    guideTasks[0].id = 1;
    guideTasks[0].fromFloor = 1;
    guideTasks[0].toFloor = 4;
    guideTasks[0].count = 1;
    guideTasks[0].state = GUIDE_TASK_WAITING;
    CHECK(elevator_start_maintenance() == 0);
    CHECK(elevator_end_maintenance() == 1);
    CHECK(elevator.status == ELEVATOR_IDLE);
    CHECK(guideTasks[0].state == GUIDE_TASK_WAITING);
    CHECK(elevator.floor == 1);
    elevator_tick();
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 2);
}

/* 测试场景 T19 与 18:00 录入截止：新引导任务在 nowTick >= 7200 时一律拒绝，
 * 即使参数本身超载也不再计超载（规则 2、4.2 第 1 步）。
 *
 * 第一段（18:00 边界）：nowTick=7199 时任务 (1→2,1) 仍可录入成功（id 1）；
 * nowTick 到达 ENTRY_CLOSE_TICK=7200 后：录入 (1,2,9) 与 (1,2,1) 都返回
 * GUIDE_ERR_CLOSED（截止校验最先，超载不被记录），任务数、nextGuideTaskId
 * 不变，overloadCount=0。
 * 第二段（dayClosed 冻结）：手动置 dayClosed=1，无论 count=1 还是 count=9
 * 都直接返回 GUIDE_ERR_CLOSED，不建任务、不计超载。这里不推进真实收厅流程，
 * 只验证录入函数对标志位的检查。
 * 第三段（冻结后存量推进）：录入 (1→4,2) 并在 tick 中推进到 2 楼
 * （MOVING_LOADED）；置 dayClosed=1 后再调用 elevator_tick()，电梯停在 2 楼、
 * 任务仍 RUNNING，不推进也不改变任何字段；随后复位 dayClosed=0。
 * 验证：收厅标志优先于其他逻辑，elevator_tick() 在 dayClosed 时直接返回。 */
static void test_entry_cutoff_and_closed_guard(void)
{
    state_reset();
    nowTick = ENTRY_CLOSE_TICK - 1;
    CHECK(elevator_add_task(1, 2, 1) == 1);
    nowTick = ENTRY_CLOSE_TICK;
    CHECK(elevator_add_task(1, 2, 9) == GUIDE_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    CHECK(guideTaskCount == 1);
    CHECK(nextGuideTaskId == 2);
    CHECK(elevator.overloadCount == 0);

    /* 第二段：dayClosed=1 时，合法参数与超载参数都先被“已收厅”拒绝。 */
    state_reset();
    dayClosed = 1;
    CHECK(elevator_add_task(1, 2, 1) == GUIDE_ERR_CLOSED);
    CHECK(elevator_add_task(1, 2, 9) == GUIDE_ERR_CLOSED);
    CHECK(elevator.overloadCount == 0);
    CHECK(guideTaskCount == 0);
    /* 第三段：已进入 MOVING_LOADED 的存量任务在冻结标志下也不再推进。 */
    state_reset();
    CHECK(elevator_add_task(1, 4, 2) == 1);
    elevator_tick();
    CHECK(elevator.status == ELEVATOR_MOVING_LOADED);
    CHECK(elevator.floor == 2);
    dayClosed = 1;
    elevator_tick();
    CHECK(elevator.floor == 2);
    CHECK(guideTasks[0].state == GUIDE_TASK_RUNNING);
    dayClosed = 0;
}

/* 测试场景 T19：引导任务总记录上限 MAX_GUIDE_TASKS(500) 与校验顺序末端
 * （规则 4.2 第 4–6 步、第 8 节接口）。
 *
 * 第一段（表满边界）：手工把 guideTaskCount 置为 499、nextGuideTaskId 置为 500，
 * 录入 (1→5,8) 成功占用最后一个槽位，返回 id 500，字段正确、状态 WAITING，
 * nextGuideTaskId 递增为 501；此时再录入 (1,5,1) 返回 GUIDE_ERR_FULL，
 * 任务数保持 500、nextGuideTaskId 保持 501、overloadCount 保持 0（不消耗 id，
 * 也不重复计数）。
 * 第二段（顺序：超载 → 检修 → 满表）：先成功开始检修，再把任务表填满
 * （count=500、nextGuideTaskId=501）。此时录入 (1,5,9)：虽然也满表且检修，
 * 但超载校验最先，返回 GUIDE_ERR_OVERLOAD 且 overloadCount=1；
 * 再录入合法的 (1,5,1)：超载通过后先遇到检修校验，返回 GUIDE_ERR_MAINTENANCE
 * 而不是 GUIDE_ERR_FULL；任务数仍为 500。
 * 验证 4.2 的完整校验顺序：截止 → 输入 → 超载 → 检修 → 满表。 */
static void test_task_limits(void)
{
    state_reset();
    guideTaskCount = MAX_GUIDE_TASKS - 1;
    nextGuideTaskId = MAX_GUIDE_TASKS;
    CHECK(elevator_add_task(1, 5, 8) == MAX_GUIDE_TASKS);
    CHECK(guideTaskCount == MAX_GUIDE_TASKS);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].id == MAX_GUIDE_TASKS);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].fromFloor == 1);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].toFloor == 5);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].count == 8);
    CHECK(guideTasks[MAX_GUIDE_TASKS - 1].state == GUIDE_TASK_WAITING);
    CHECK(nextGuideTaskId == MAX_GUIDE_TASKS + 1);
    CHECK(elevator_add_task(1, 5, 1) == GUIDE_ERR_FULL);
    CHECK(guideTaskCount == MAX_GUIDE_TASKS);
    CHECK(nextGuideTaskId == MAX_GUIDE_TASKS + 1);
    CHECK(elevator.overloadCount == 0);

    /* 第二段：检修 + 满表状态，验证超载、检修、满表三种错误的先后顺序。 */
    state_reset();
    CHECK(elevator_start_maintenance() == 1);
    guideTaskCount = MAX_GUIDE_TASKS;
    nextGuideTaskId = MAX_GUIDE_TASKS + 1;
    CHECK(elevator_add_task(1, 5, 9) == GUIDE_ERR_OVERLOAD);
    CHECK(elevator.overloadCount == 1);
    CHECK(elevator_add_task(1, 5, 1) == GUIDE_ERR_MAINTENANCE);
    CHECK(guideTaskCount == MAX_GUIDE_TASKS);
}

/* 测试入口：依次执行 7 个测试场景，最后输出检查总数与失败数；
 * 返回 0 表示全部通过。 */
int main(void)
{
    test_initial_state_and_entry_validation();
    test_same_floor_boarding_and_up_trip();
    test_empty_run_then_loaded_trip();
    test_fifo_full_capacity_and_single_task();
    test_maintenance_rules();
    test_entry_cutoff_and_closed_guard();
    test_task_limits();
    return test_finish("Elevator tests");
}
