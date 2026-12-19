#ifndef BANK_H
#define BANK_H

/*
 * 市民服务中心多资源调度与运行审计模拟系统 —— 公共接口头文件（负责人：A）。
 *
 * 本文件是 A/B/C 三人共享的接口契约，只放常量、枚举、结构体、全局状态声明和
 * 函数原型，不在此处定义变量或函数，避免重复定义。注释中的业务口径以
 * 《规则冻结_v1.1.md》为准，代码实现必须与之一致。
 *
 * 时间基准（规则第 2 节）：
 *   - 1 tick = 5 秒，08:00 = tick 0，12 tick = 1 分钟，720 tick = 1 小时；
 *   - 所有时间字段统一存 tick，HH:MM / HH:MM:SS 只在输入、显示和日志时换算。
 *
 * 模块分工（保持接口约定）：
 *   - A：bank.h、state.c、request.c、ui.c、sim.c、main.c（共享状态、业务请求、
 *        控制台输入输出、时间推进、主菜单）；
 *   - B：window.c、schedule.c、audit.c（窗口状态机、调度、审计统计）；
 *   - C：elevator.c、storage.c（简化电梯、快照保存加载、运行日志）。
 *
 * 共享状态与副作用约定：
 *   - 全部共享全局变量在 src/state.c 中唯一定义，其他模块只通过本文件的
 *     extern 声明访问，不得另起副本；
 *   - 只有 sim.c 可以修改 nowTick；只有 schedule_dispatch() 可以分配窗口业务
 *     并让窗口开始办理；只有 req_timeout_waiting() 可以产生超时；
 *     只有 elevator_tick() 可以移动电梯；
 *   - 成功改变状态的命令由发起命令的菜单/调用方在完成全部步骤后调用一次
 *     storage_save()；内部 tick 步骤函数（window_account_tick、
 *     window_complete_services、req_release_due、req_timeout_waiting、
 *     schedule_dispatch、elevator_tick）只改内存并记日志，不保存快照；
 *   - 失败的命令不得改变任何状态、不得消耗 id、不得调度窗口；
 *   - 任何成功改变状态的操作（纯电梯操作和审计查看除外）之后都要立即调度窗口。
 */

/* ------------------------------------------------------------------ */
/* 时间基准、数据上限与不可变规则常量（不可在运行时修改）             */
/* ------------------------------------------------------------------ */
#define SECONDS_PER_TICK        5
#define TICKS_PER_MINUTE        12
#define TICKS_PER_HOUR          720
#define OPEN_TIME_TICK          0
#define OPEN_TIME_SECONDS       (8 * 60 * 60)
#define ENTRY_CLOSE_TICK        7200   /* 18:00 对应的 tick；达到该时刻起拒绝新的请求和引导任务录入 */
#define WAIT_TIMEOUT_TICKS      360    /* 等待超时阈值：30 分钟（360 tick），WAITING 请求等待满即转 TIMEOUT */
#define AGING_INTERVAL_TICKS    120    /* S1 等待老化步长：每等满 10 分钟（120 tick）有效紧急程度 +1 */
#define MAX_URGENCY             3      /* 紧急程度上限（3 = 绿色通道），老化后的有效等级同样封顶在此值 */

#define MAX_REQUESTS            500    /* 请求表总记录上限（含已完成、已超时）；满后拒绝新请求 */
#define MAX_GUIDE_TASKS         500    /* 引导任务总记录上限（含已完成，供上限判断与恢复） */
#define WINDOW_COUNT            4      /* 一楼服务窗口数：W1..W4，内部下标 0..3 */
#define FLOOR_COUNT             5      /* 楼层数：1..5，1 楼为办事大厅，2..5 楼为后台区域 */
#define ELEVATOR_CAPACITY       8      /* 客梯 E1 额定载客量；引导任务 count 超过 8 记为超载并拒绝 */

#define SERVICE_TICKS_SOCIAL    72     /* SOCIAL 社保业务办理时长：6 分钟 */
#define SERVICE_TICKS_MEDICAL   96     /* MEDICAL 医保业务办理时长：8 分钟 */
#define SERVICE_TICKS_HOUSEHOLD 144    /* HOUSEHOLD 户政业务办理时长：12 分钟 */
#define SERVICE_TICKS_ENTERPRISE 180   /* ENTERPRISE 企业服务/综合专窗办理时长：15 分钟 */

/* req_add() 的返回码：成功时返回新请求 id（> 0），失败时返回以下负值。       */
/* 校验顺序固定为：收厅/18:00 截止 → 字段合法性 → 到达时间范围 → 记录上限。 */
#define REQ_ERR_INPUT           (-1)   /* 业务类型、紧急程度不合法，或到达 tick 不是 12 的倍数 */
#define REQ_ERR_CLOSED          (-2)   /* 已收厅或 nowTick >= 18:00，不再接受新录入 */
#define REQ_ERR_TIME            (-3)   /* arrivalTick < nowTick（早于当前时间）或 > 18:00 截止 tick */
#define REQ_ERR_FULL            (-4)   /* 请求表已满（达到 MAX_REQUESTS） */

/* 引导任务录入结果：成功时返回新任务 id（> 0），失败时返回以下负值。       */
/* 校验顺序固定为：收厅/18:00 → 输入合法性 → 超载 → 检修中 → 记录上限。     */
#define GUIDE_ERR_CLOSED        (-1)   /* 已收厅或 nowTick >= 18:00 */
#define GUIDE_ERR_INPUT         (-2)   /* 楼层不在 1..5、出发层等于目标层，或 count < 1 */
#define GUIDE_ERR_OVERLOAD      (-3)   /* count > ELEVATOR_CAPACITY；此时 elevator.overloadCount 已 +1 并记日志 */
#define GUIDE_ERR_MAINTENANCE   (-4)   /* 电梯当前处于 MAINTENANCE，检修中不接受新任务 */
#define GUIDE_ERR_FULL          (-5)   /* 引导任务表已满（达到 MAX_GUIDE_TASKS） */

/* ------------------------------------------------------------------ */
/* 枚举：业务类型、请求状态、窗口状态、引导任务状态、电梯方向与状态       */
/* ------------------------------------------------------------------ */
/* 业务类型（规则第 3.1 节）。取值同时用作数组下标，顺序不可随意调整：
 *   0 = SOCIAL（社保，72 tick，可办理窗口 W1/W2）；
 *   1 = MEDICAL（医保，96 tick，可办理窗口 W1/W2/W3）；
 *   2 = HOUSEHOLD（户政，144 tick，可办理窗口 W2/W3）；
 *   3 = ENTERPRISE（企业服务/综合专窗，180 tick，仅 W4）；
 *   REQ_TYPE_COUNT = 4 仅用于计数/遍历，不是合法业务类型。 */
typedef enum {
    REQ_TYPE_SOCIAL = 0,
    REQ_TYPE_MEDICAL = 1,
    REQ_TYPE_HOUSEHOLD = 2,
    REQ_TYPE_ENTERPRISE = 3,
    REQ_TYPE_COUNT = 4
} RequestType;

/* 请求状态（规则第 3.2 节）。合法迁移：
 *   SCHEDULED → WAITING（到达时间到点由 req_release_due 释放）；
 *   WAITING → SERVING（被窗口取中开始办理）；
 *   SERVING → DONE（办理时长到点由 window_complete_services 完成）；
 *   WAITING → TIMEOUT（等待满 30 分钟由 req_timeout_waiting 判定）。
 * 除此之外没有回退路径；DONE 与 TIMEOUT 为终态，不再参与调度。 */
typedef enum {
    REQ_STATE_SCHEDULED = 0,
    REQ_STATE_WAITING = 1,
    REQ_STATE_SERVING = 2,
    REQ_STATE_DONE = 3,
    REQ_STATE_TIMEOUT = 4
} RequestState;

/* 窗口可用性状态（规则第 3.3 节）。只有 IDLE 与 SERVING 可作为新分配的
 * 候选（且 pausePending 必须为 0）；PAUSED、MAINTENANCE 不可接新分配。
 * pausePending 只在 SERVING 时可能为 1：表示已请求暂停，但等当前业务办完
 * 才真正转为 PAUSED；办理中再次执行“恢复”可取消该待生效暂停。 */
typedef enum {
    WINDOW_IDLE = 0,
    WINDOW_SERVING = 1,
    WINDOW_PAUSED = 2,
    WINDOW_MAINTENANCE = 3
} WindowStatus;

/* 引导任务状态（规则第 4.3、4.4 节）。
 *   WAITING：已录入、排队等待电梯取任务，位于队列尾；
 *   RUNNING：已被电梯取中、正在执行；同一时刻最多只有一个 RUNNING 任务；
 *   DONE：电梯载客到达目标层、下客完成后转入的终态（保留记录以便计数）。 */
typedef enum {
    GUIDE_TASK_WAITING = 0,
    GUIDE_TASK_RUNNING = 1,
    GUIDE_TASK_DONE = 2
} GuideTaskState;

/* 电梯运行方向：IDLE = 无方向/静止，UP = 上行，DOWN = 下行。
 * 电梯空闲时 direction 为 IDLE 且 targetFloor 等于当前楼层；
 * 移动中 direction 由当前楼层与 targetFloor 的高低关系决定。 */
typedef enum {
    ELEVATOR_DIR_IDLE = 0,
    ELEVATOR_DIR_UP = 1,
    ELEVATOR_DIR_DOWN = 2
} ElevatorDirection;

/* 电梯状态（规则第 4.1、4.3、4.4 节）。
 *   IDLE：空闲（occupancy 为 0，无 RUNNING 任务）；
 *   MOVING_EMPTY：空载前往接人层（occupancy 为 0，存在一个 RUNNING 任务）；
 *   MOVING_LOADED：载客前往目标层（occupancy 等于该任务人数，存在一个 RUNNING 任务）；
 *   MAINTENANCE：检修中（不得有 WAITING 或 RUNNING 任务，occupancy 为 0，tick 不移动）。 */
typedef enum {
    ELEVATOR_IDLE = 0,
    ELEVATOR_MOVING_EMPTY = 1,
    ELEVATOR_MOVING_LOADED = 2,
    ELEVATOR_MAINTENANCE = 3
} ElevatorStatus;

/* ------------------------------------------------------------------ */
/* 共享数据结构（字段与《规则冻结_v1.1.md》第 3、4 节一一对应）          */
/* ------------------------------------------------------------------ */
/* 顾客业务请求。请求只能新增，不能修改、撤销或插队；
 * 录入成功时才分配 id 并写入表尾，失败不占位。 */
typedef struct {
    int id;               /* 请求编号：从 nextRequestId 起单调递增，成功录入才分配，> 0 */
    int type;             /* 业务类型，取 RequestType（0..3，保存前必须合法） */
    int arrivalTick;      /* 到达时间（tick），必须是 12 的倍数且在 [0, ENTRY_CLOSE_TICK] */
    int urgency;          /* 原始紧急程度 1..3（1 普通/2 优先/3 绿色通道）；S1 老化不改写此字段 */
    int durationTick;     /* 办理时长（tick），由业务类型唯一决定，不随机波动 */
    int state;            /* 请求状态，取 RequestState */
    int windowId;         /* 已分配窗口下标 0..3（对应 W1..W4）；-1 表示尚未分配 */
    int serviceStartTick; /* 开始办理的 tick；未开始（含未分配指派前）为 -1 */
    int finishTick;       /* 预计/实际结束 tick = serviceStartTick + durationTick；未结束为 -1 */
} Request;

/* 服务窗口运行时状态与统计。四个窗口固定对应 W1..W4，
 * 技能固定为 W1={SOCIAL,MEDICAL}、W2={SOCIAL,MEDICAL,HOUSEHOLD}、
 * W3={MEDICAL,HOUSEHOLD}、W4={ENTERPRISE}，不可在运行时更改。 */
typedef struct {
    int status;           /* 窗口状态，取 WindowStatus */
    int pausePending;     /* 待生效暂停标志 0/1；仅在 SERVING 时有意义，业务办完后若为 1 则转 PAUSED 并清零 */
    int currentRequestId; /* 正在办理的请求 id；没有正在办理的请求时为 -1 */
    int completedCount;   /* 本窗口累计完成（DONE）的请求数，必须与请求表中该窗口的 DONE 数一致 */
    int busyTicks;        /* 计时累计：窗口处于 SERVING 的 tick 数（利用率分子） */
    int pausedTicks;      /* 计时累计：窗口处于 PAUSED 的 tick 数（从利用率分母扣除） */
    int maintTicks;       /* 计时累计：窗口处于 MAINTENANCE 的 tick 数（从利用率分母扣除） */
} ServiceWindow;

/* 电梯引导任务：记录一组人的出发层、目标层、人数和执行状态，
 * 不关联具体业务请求或人员身份，仅由电梯 E1 一次一单执行。 */
typedef struct {
    int id;               /* 任务编号：从 nextGuideTaskId 起单调递增，成功录入才分配 */
    int fromFloor;        /* 出发楼层 1..5 */
    int toFloor;          /* 目标楼层 1..5，且必须与 fromFloor 不同 */
    int count;            /* 人数 1..ELEVATOR_CAPACITY；录入时超过容量直接拒绝并计超载 */
    int state;            /* 任务状态，取 GuideTaskState */
} GuideTask;

/* 客梯 E1 的运行时状态。初始（新营业日）：floor=1、targetFloor=1、
 * direction=IDLE、occupancy=0、status=IDLE、capacity=ELEVATOR_CAPACITY、
 * emptyRunCount=0、overloadCount=0。 */
typedef struct {
    int floor;            /* 当前楼层 1..5 */
    int targetFloor;      /* 本次移动目标楼层 1..5；空闲/检修时等于 floor */
    int direction;        /* 运行方向，取 ElevatorDirection */
    int occupancy;        /* 当前载客人数 0..capacity；仅 MOVING_LOADED 时可能大于 0 */
    int status;           /* 电梯状态，取 ElevatorStatus */
    int capacity;         /* 额定容量，固定等于 ELEVATOR_CAPACITY，加载时校验 */
    int emptyRunCount;    /* 空驶次数：只统计“空载前往接人层”并到达的完整调位，每次 +1 */
    int overloadCount;    /* 超载拒绝次数：每次录入 count>8 的引导任务时 +1（不创建任务、不耗 id） */
} Elevator;

/* ------------------------------------------------------------------ */
/* 共享全局状态（唯一定义在 src/state.c，其余模块只用 extern 引用）      */
/* ------------------------------------------------------------------ */
extern int nowTick;                                    /* 当前虚拟时间（tick，08:00 = 0）；只有 sim.c 可修改 */
extern int dayClosed;                                  /* 是否已收厅：0 营业中，1 已收厅（此后只读） */
extern int nextRequestId;                              /* 下一个要分配的请求编号，成功录入后自增，不回收 */
extern int nextGuideTaskId;                            /* 下一个要分配的引导任务编号，成功录入后自增 */
extern int requestCount;                               /* 请求表当前有效记录数 0..MAX_REQUESTS */
extern Request requests[MAX_REQUESTS];                 /* 请求表，按录入顺序存放；id 单调递增 */
extern ServiceWindow windows[WINDOW_COUNT];            /* 四个服务窗口的运行时状态（下标 0..3 即 W1..W4） */
extern Elevator elevator;                              /* 唯一的客梯 E1 */
extern int guideTaskCount;                             /* 引导任务表当前有效记录数 0..MAX_GUIDE_TASKS */
extern GuideTask guideTasks[MAX_GUIDE_TASKS];          /* 引导任务表，按创建顺序存放；已完成记录保留 */

/* ------------------------------------------------------------------ */
/* A：状态管理（src/state.c）                                          */
/* ------------------------------------------------------------------ */
/* 把所有共享状态恢复为新营业日的默认值：nowTick=08:00（tick 0）、dayClosed=0、
 * nextRequestId=nextGuideTaskId=1、请求与引导任务表清空、四个窗口回到 IDLE 且
 * 各类计数清零、电梯 E1 回到 1 楼 IDLE。
 * 参数：无。返回值：无。
 * 副作用：只改内存，不保存快照；不触碰 data/run.log（日志归 C 的 storage.c 管）。 */
void state_reset(void);

/* ------------------------------------------------------------------ */
/* A：请求管理（src/request.c）                                        */
/* ------------------------------------------------------------------ */
/* 只读查询函数，供菜单和其他模块复用，均不修改状态、不调度、不保存。       */
/* 判断 type 是否为合法业务类型（REQ_TYPE_SOCIAL..REQ_TYPE_ENTERPRISE）。
 * 参数：type 任意整数。返回：1 合法，0 非法。 */
int req_type_valid(int type);
/* 查询业务类型的办理时长。参数：type 任意整数。
 * 返回：对应 SERVICE_TICKS_* 常量；类型非法时返回 0。 */
int req_service_ticks(int type);
/* 判断窗口是否具备办理该业务的技能（规则第 3.1 节固定技能表）。
 * 参数：type 业务类型；windowId 窗口下标 0..3。
 * 返回：1 可办理，0 不可办理或参数越界。 */
int req_window_can_serve(int type, int windowId);
/* 返回业务类型对应的英文显示名（SOCIAL/MEDICAL/HOUSEHOLD/ENTERPRISE），
 * 非法类型返回 UNKNOWN；返回值指向静态字符串，调用方不要修改。 */
const char *req_type_name(int type);
/* 返回请求状态对应的英文显示名（SCHEDULED/WAITING/SERVING/DONE/TIMEOUT），
 * 非法状态返回 UNKNOWN；返回值指向静态字符串，调用方不要修改。 */
const char *req_state_name(int state);

/* 计算请求的有效紧急程度（S1 等待老化，规则第 3.5 节）：
 *   有效值 = min(MAX_URGENCY, urgency + (nowTick - arrivalTick) / AGING_INTERVAL_TICKS)，
 * 即等待每满 10 分钟有效等级 +1，封顶 3；到达前的等待按 0 计。
 * 只读取当前 nowTick 与字段，不改写存储的原始 urgency；老化只用于同一窗口
 * 取请求的排序，不改变分配规则、不抢占办理中的请求、不影响超时判定。
 * 参数：id 请求编号。返回：有效紧急程度 1..3；请求不存在时返回 -1。 */
int req_effective_urgency(int id);

/* 比较同一窗口 WAITING 队列中的两个请求谁先被取中（规则第 3.5 节）：
 * 排序优先级为 有效紧急程度高 → arrivalTick 早 → id 小。
 * 参数：aId、bId 请求编号（可为任意整数）。
 * 返回：1 表示 a 排在 b 前面；0 表示不排在前面，包括 id 相同、
 * 任一请求不存在或任一请求当前不是 WAITING 的情况（此时视为不可比较）。
 * 只读，不修改 urgency、不修改顺序、不调度；调用时使用当前 nowTick 计算老化。 */
int req_precedes(int aId, int bId);

/* 校验并录入一条新的顾客业务请求，成功后追加到请求表尾。
 * 参数：
 *   type       业务类型，必须为 0..3；
 *   arrivalTick 到达时间（tick），必须是 12 的倍数（整分钟）且在
 *               [nowTick, ENTRY_CLOSE_TICK] 内；等于 nowTick 为现场取号，
 *               晚于 nowTick 为提前预约；
 *   urgency    原始紧急程度 1..3。
 * 校验顺序（任一项失败立即返回，不改变状态、不消耗 id）：
 *   1. dayClosed 或 nowTick >= ENTRY_CLOSE_TICK → REQ_ERR_CLOSED；
 *   2. 类型/紧急程度非法或 arrivalTick 不是 12 的倍数 → REQ_ERR_INPUT；
 *   3. arrivalTick < nowTick 或 arrivalTick > ENTRY_CLOSE_TICK → REQ_ERR_TIME；
 *   4. requestCount >= MAX_REQUESTS → REQ_ERR_FULL。
 * 失败时会记录 REQ_REJECT 日志并返回对应负值。
 * 成功：分配 id=nextRequestId 并自增，durationTick 由业务类型带出，windowId=-1、
 * serviceStartTick=-1、finishTick=-1；arrivalTick==nowTick 直接置 WAITING，
 * 晚于当前时间置 SCHEDULED；记录 REQ_ACCEPT 日志并返回新 id（> 0）。
 * 注意：本函数不调度、不保存快照；调用方成功必须随后调用 schedule_dispatch()
 * 和 storage_save()。 */
int req_add(int type, int arrivalTick, int urgency);

/* A 负责的 tick 步骤，由 sim.c 在每个 tick 固定顺序中调用一次。           */
/* tick 步骤 1（在 nowTick 自增之后调用）：把所有 arrivalTick == nowTick 的
 * SCHEDULED 请求改为 WAITING（windowId 置 -1）并记录 REQ_RELEASE 日志。
 * 已收厅直接返回。参数/返回值：无。只改内存、记日志，不调度、不保存。 */
void req_release_due(void);
/* tick 步骤 3（在结束办理之后、调度之前调用）：把所有 WAITING 且
 * nowTick - arrivalTick >= WAIT_TIMEOUT_TICKS 的请求改为 TIMEOUT、windowId=-1，
 * 记录 REQ_TIMEOUT 日志。已收厅直接返回。因为先于调度执行，恰好等满 30 分钟
 * 的请求不会在同一 tick 被拉去办理；SERVING 请求不受超时影响。
 * 参数/返回值：无。只改内存、记日志，不调度、不保存。 */
void req_timeout_waiting(void);

/* 控制台辅助：按 ASCII 表格打印当前全部请求（ID、类型、到达、紧急程度、
 * 分钟数、状态、窗口、开始/结束时刻），无请求时打印提示。只读，不保存。 */
void req_list(void);
/* 请求管理子菜单：添加请求（按 req_add → schedule_dispatch → 报告状态 →
 * storage_save 的命令流程）与列出请求。读输入遇 EOF 返回。只处理控制台输入输出，
 * 不直接改业务字段。 */
void req_menu(void);

/* ------------------------------------------------------------------ */
/* A：模拟时间推进与主菜单支持（src/sim.c）                             */
/* ------------------------------------------------------------------ */
/* 以整分钟为单位推进模拟时间，内部严格按规则第 5.1 节的 tick 顺序循环：
 *   0. window_account_tick（按推进前窗口状态结算刚过去的 5 秒）
 *   1. nowTick++ → req_release_due
 *   2. window_complete_services
 *   3. req_timeout_waiting
 *   4. schedule_dispatch
 *   5. elevator_tick
 *   6. 收厅判定：nowTick >= 18:00 且请求表无 SCHEDULED/WAITING/SERVING、
 *      引导任务表无 WAITING/RUNNING 时置 dayClosed=1 并立即停止循环。
 * 参数：minutes 要推进的分钟数。
 * 返回：实际推进的 tick 数（正常为 minutes*12；中途收厅则只算到收厅 tick）。
 *       当 minutes <= 0、已收厅，或 nowTick 不在整分钟边界（nowTick % 12 != 0）时，
 *       不推进并返回 0。
 * 副作用：修改 nowTick/dayClosed 并触发各 tick 步骤（窗口、请求、电梯状态变化和
 * 相应日志）；推进了至少 1 tick 时记录 TIME_ADVANCE 日志，收厅时记录 DAY_CLOSED 日志。
 * 本函数不保存快照；由 sim_menu() 在命令（或中途收厅）结束后保存一次。 */
int sim_advance_minutes(int minutes);
/* 时间推进子菜单：显示当前时间与状态；已收厅或不在整分钟边界时拒绝推进；
 * 读取分钟数（0 取消，负数重输），调用 sim_advance_minutes，打印实际推进 tick
 * 数和最新时间；若实际推进 > 0 由本菜单调用一次 storage_save()，失败时提示但
 * 不丢弃内存状态。读输入遇 EOF 返回。 */
void sim_menu(void);

/* ------------------------------------------------------------------ */
/* A：控制台输入输出辅助（src/ui.c)                                    */
/* ------------------------------------------------------------------ */
/* 打印提示（prompt 可为 NULL）并读取一行，去掉行首行尾的空格、制表符与 CR。
 * 参数：buffer 为接收缓冲区（不能为 NULL），size 为其容量（必须 > 0）。
 * 返回：1 成功（允许空行，buffer 为空串）；0 表示 buffer/size 非法、EOF、读错误，
 *       或整行超出缓冲区（此时会丢弃本行剩余字符并打印 Input is too long.）。
 * 不修改任何业务状态。 */
int ui_input_line(const char *prompt, char *buffer, int size);
/* 读取一整行并解析为一个十进制整数（必须整行都是合法整数，行内空白先被去掉，
 * 结果必须落在 int 范围内）。参数：value 不能为 NULL（实现在 ui.c 中名为 valueOut）。
 * 返回：1 成功；0 表示 EOF、缓冲区非法或输入非法（非法时打印 Invalid integer.）。 */
int ui_input_int(const char *prompt, int *value);
/* 循环读取整数，直到输入落在闭区间 [low, high] 内为止；越界或非法输入会提示后
 * 重输。参数：value 可为 NULL（实现在 ui.c 中名为 valueOut；为 NULL 时只校验不输出）。
 * 返回：1 成功；0 仅在 EOF/读错误时发生。 */
int ui_input_range(const char *prompt, int low, int high, int *value);
/* 循环读取合法的 HH:MM 时刻（00:00..23:59，必须恰好两个数字字段且无多余字符）。
 * 换算规则：tick = ((hour - 8) * 60 + minute) * TICKS_PER_MINUTE，即 08:00 = 0 tick；
 * 早于 08:00 的时刻会得到负 tick，本函数仍接受，留给业务校验（req_add）拒绝。
 * 参数：tickOut 可为 NULL（此时只校验）。返回：1 成功；0 仅在 EOF/读错误时发生。
 * 只解析输入，不修改任何业务状态。 */
int ui_input_time(const char *prompt, int *tickOut);
/* 把 tick 格式化为 HH:MM:SS 文本：以 08:00 为 0 tick、1 tick = 5 秒累加。
 * 参数：tick 任意整数，负值输出 "--:--:--"；buffer 不能为 NULL；size 为缓冲区容量。
 * 返回值：无。buffer 为 NULL 或 size <= 0 时不写入；结果超长时由 snprintf 截断。 */
void ui_format_clock(int tick, char *buffer, int size);

/* ------------------------------------------------------------------ */
/* B：窗口管理（window.c）、调度（schedule.c）、审计（audit.c）         */
/* 负责人：B                                                           */
/* ------------------------------------------------------------------ */
/* 由 sim.c 在每个 tick 的时间前进前调用（tick 步骤 0）：按当前窗口状态把刚过去
 * 的 5 秒计入 busyTicks（SERVING）、pausedTicks（PAUSED）或 maintTicks
 * （MAINTENANCE），IDLE 不计入以上任何一项；已收厅直接返回。
 * 不调度、不保存快照。参数/返回值：无。 */
void window_account_tick(void);
/* 由 sim.c 在 nowTick 自增后调用（tick 步骤 2）：把所有 SERVING 且
 * finishTick == nowTick 的请求改为 DONE，并更新对应窗口：当前请求清为 -1、
 * completedCount 加 1；若 pausePending=1 则窗口转 PAUSED 并清零（使暂停生效），
 * 否则若仍为 SERVING 则转 IDLE。已收厅直接返回。记录 REQ_DONE 等日志。
 * 不调度、不保存快照。参数/返回值：无。 */
void window_complete_services(void);
/* 交互式窗口管理菜单：查询状态、暂停/恢复（包括取消办理中窗口的待生效暂停）、
 * 开始/结束检修。合法命令会记日志并改变状态，需要时调用 schedule_dispatch()，
 * 菜单在命令成功后再调用一次 storage_save()；非法命令不改变状态、不调度、不保存。
 * 收厅后所有窗口命令均非法。读输入遇 EOF 返回。 */
void window_menu(void);
/* 调度入口：先为未分配的 WAITING 请求按 (工作量最小, 队列长度最小, 窗口编号最小)
 * 选择候选窗口（技能匹配、状态 IDLE/SERVING 且 pausePending=0）并写回 windowId；
 * 再让每个 IDLE 窗口按其 WAITING 队列的取请求顺序（有效紧急程度、到达、id）开始
 * 办理：置 SERVING、记录 serviceStartTick/finishTick 和窗口 currentRequestId。
 * 由 sim.c 每个 tick 调用，也由成功录入请求和成功的窗口命令在状态变化后调用。
 * 参数/返回值：无。会改变请求/窗口内存状态并记日志，但不保存快照。 */
void schedule_dispatch(void);

/* 命令级窗口动作，供 window_menu 与测试复用；每个动作遵循规则第 3.3 节的状态机。
 * 参数：windowId 窗口下标 0..3。
 * 返回：1 表示转移合法并已执行；0 表示拒绝（含参数越界），拒绝时不改状态、不调度、
 *       不保存（window_pause/window_resume 会自行记拒绝日志并打印原因）。
 * 成功副作用：记日志、按需解除本窗口的 WAITING 分配（windowId 改 -1 并记
 * REQ_REASSIGN）、调用 schedule_dispatch()；不保存快照。菜单在成功后统一调用一次
 * storage_save()。各动作的合法分支：
 *   window_pause：IDLE→PAUSED；SERVING→仍 SERVING 且 pausePending=1（当前业务
 *     不中断，本窗口暂停接新分配）；PAUSED 再暂停、MAINTENANCE 暂停、已 pending
 *     再暂停均拒绝。
 *   window_resume：PAUSED→IDLE；SERVING 且 pausePending=1→取消待生效暂停，
 *     保持 SERVING 并清零 pausePending（重新参与调度）；IDLE、无 pending 的
 *     SERVING、MAINTENANCE 均拒绝。
 *   window_start_maintenance：IDLE 或 PAUSED→MAINTENANCE（解除/确认本窗口无
 *     WAITING 分配并调度）；SERVING、已在 MAINTENANCE 拒绝。
 *   window_end_maintenance：MAINTENANCE→IDLE 并调度；其他状态拒绝。
 * 收厅后全部拒绝。 */
int window_pause(int windowId);
int window_resume(int windowId);
int window_start_maintenance(int windowId);
int window_end_maintenance(int windowId);
/* 只读审计报表：按规则第 6 节输出必需指标（平均/最长等待只取 DONE 样本、
 * 窗口利用率 busy/(nowTick-paused-maint)、总利用率、电梯空驶次数）、辅助统计，
 * 以及 S3 按四类业务分别输出 DONE 数、TIMEOUT 数和平均等待（仅 DONE 样本）。
 * 参数/返回值：无。不改变业务状态、不调度、不保存快照。 */
void audit_menu(void);

/* 审计汇总结果，只在 audit.c 中计算，报表和测试都使用同一套口径，避免各处另写公式。
 * 约定：负的 double 值表示该指标无有效样本——等待类指标没有 DONE 样本时为负，
 * 利用率类指标分母为 0 时为负，显示时应输出 N/A 或“—”；其余字段均为非负计数，
 * 利用率以百分数表示（0..100）。字段含义：
 *   requestDoneCount / requestTimeoutCount：DONE、TIMEOUT 请求数；
 *   requestUnfinishedCount：SCHEDULED+WAITING+SERVING 的请求数；
 *   requestWaitingCount：当前 WAITING 的请求数；
 *   averageWaitMinutes / longestWaitMinutes：DONE 样本的平均/最长等待分钟数
 *     （waitTicks = serviceStartTick - arrivalTick，再除以 12.0）；
 *   windowAvailableTicks[]：各窗口可用 tick 数 = nowTick - pausedTicks - maintTicks；
 *   windowUtilization[]：各窗口 busyTicks / availableTicks * 100；
 *   totalUtilization：ΣbusyTicks / ΣavailableTicks * 100；
 *   windowBusyTicks[] / windowPausedTicks[] / windowMaintTicks[]：各窗口累计计时；
 *   guideWaitingCount / guideRunningCount / guideDoneCount：三类引导任务数；
 *   elevatorEmptyRunCount / elevatorOverloadCount：电梯空驶与超载计数；
 *   typeDoneCount[] / typeTimeoutCount[] / typeAverageWaitMinutes[]：按 RequestType
 *     下标（0..3）分业务统计的 DONE 数、TIMEOUT 数与平均等待分钟（仅 DONE 样本）。 */
typedef struct {
    int requestDoneCount;
    int requestTimeoutCount;
    int requestUnfinishedCount;
    int requestWaitingCount;
    double averageWaitMinutes;
    double longestWaitMinutes;
    int windowAvailableTicks[WINDOW_COUNT];
    double windowUtilization[WINDOW_COUNT];
    double totalUtilization;
    int windowBusyTicks[WINDOW_COUNT];
    int windowPausedTicks[WINDOW_COUNT];
    int windowMaintTicks[WINDOW_COUNT];
    int guideWaitingCount;
    int guideRunningCount;
    int guideDoneCount;
    int elevatorEmptyRunCount;
    int elevatorOverloadCount;
    int typeDoneCount[REQ_TYPE_COUNT];
    int typeTimeoutCount[REQ_TYPE_COUNT];
    double typeAverageWaitMinutes[REQ_TYPE_COUNT];
} AuditSummary;
/* 计算审计汇总并写入 *out（调用方保证指针有效）。只读请求/窗口/电梯数据，
 * 不改变状态、不调度、不保存快照。 */
void audit_build_summary(AuditSummary *out);

/* ------------------------------------------------------------------ */
/* C：电梯引导（elevator.c）与持久化（storage.c）                       */
/* 负责人：C                                                           */
/* ------------------------------------------------------------------ */
/* 电梯推进一步（tick 步骤 5），每个 tick 至多移动一层（5 秒）：
 *   - 已收厅或检修中：不移动；
 *   - IDLE 且有 WAITING 任务：取 id 最小者置 RUNNING；若已在出发层则立即上客并
 *     置 MOVING_LOADED，否则置 MOVING_EMPTY 前往接人层，随后本 tick 仍执行移动一步；
 *   - MOVING_*：向 targetFloor 移动一层；移动后若到达 targetFloor：
 *       MOVING_EMPTY 到达接人层则 emptyRunCount++、上客并转 MOVING_LOADED，
 *       本 tick 不再移动；MOVING_LOADED 到达目标层则下客、转 IDLE 并把任务置 DONE，
 *       本 tick 不再移动。
 * 参数/返回值：无。会改变电梯/任务状态并记日志，但不保存快照、不调度窗口。 */
void elevator_tick(void);
/* 交互式电梯引导菜单：录入引导任务、查看电梯与任务状态、开始/结束检修。
 * 成功改变状态的命令由菜单在之后调用一次 storage_save()；失败不保存。
 * 读输入遇 EOF 返回。 */
void elevator_menu(void);

/* 命令级电梯动作，供 elevator_menu 与测试复用；均不调度窗口请求、不保存快照。
 * elevator_add_task(fromFloor, toFloor, count)：
 *   校验顺序固定（规则第 4.2 节）：收厅/18:00 → 楼层与人数输入合法性
 *   （from/to 不在 1..5、from==to、count<1，此时不记超载）→ count>8（此时
 *   overloadCount++ 并记超载日志）→ 检修中 → 任务表满；每次失败都记日志且
 *   不创建任务、不消耗 id。成功分配 id、状态 WAITING 并追加到队尾，记创建日志。
 *   返回：新任务 id（> 0），或 GUIDE_ERR_CLOSED / GUIDE_ERR_INPUT /
 *   GUIDE_ERR_OVERLOAD / GUIDE_ERR_MAINTENANCE / GUIDE_ERR_FULL。
 * elevator_start_maintenance()：仅当电梯 IDLE、occupancy==0 且不存在 WAITING 或
 *   RUNNING 任务时合法，转 MAINTENANCE 并记日志；否则拒绝、记日志、状态不变。
 *   返回：1 成功，0 拒绝。
 * elevator_end_maintenance()：仅当处于 MAINTENANCE 时合法，转 IDLE（当前楼层不变，
 *   不自动接任务，下一次 tick 才取任务）并记日志；否则拒绝。返回：1 成功，0 拒绝。
 * 收厅后开始/结束检修均被拒绝。 */
int elevator_add_task(int fromFloor, int toFloor, int count);
int elevator_start_maintenance(void);
int elevator_end_maintenance(void);

/* 可选提示：当当前工作目录不在工程树内时，用于定位工程根目录下的 data/。
 * main() 传入 argv[0]，storage.c 据此推测可执行文件位置与工程根。 */
void storage_set_program_path(const char *programPath);
/* 加载两个快照（data/requests.txt 与 data/resources.txt）。
 * 返回：0  = 两个快照都存在、格式/结束标记/字段范围/引用关系校验通过，已用
 *            加载结果一次性替换全部内存状态（原子替换）；
 *       1  = 两个快照都不存在，已调用 state_reset() 按新营业日开始并记录 NEW_DAY 日志
 *            （这是启动时的正常分支）；
 *       -1 = 只存在其中一个、文件损坏/格式或校验失败、或读取失败；除启动场景外
 *            不得把部分数据装入内存，返回时保持调用前的内存状态不变（main 在启动
 *            阶段遇 -1 直接报错退出）。
 * 说明：校验失败时不修改业务状态（按当前实现，加载是先在临时快照上解析和校验，
 * 全部通过后才提交）；加载成功后日志继续追加。 */
int storage_load(void);
/* 保存两个快照（data/requests.txt 与 data/resources.txt），字段顺序固定，
 * 不依赖对当前工作目录的猜测。
 * 参数：无。返回：0 成功；-1 失败（会向 stderr 报具体原因）。
 * 失败时调用方应明确提示，不得假装成功，也不丢弃内存状态；下一次成功的状态
 * 变更再尝试保存。成功时 nextRequestId/nextGuideTaskId 与已完成记录一并保留。 */
int storage_save(void);
/* 数据管理菜单：手动保存快照、从 data/ 重新加载、查看 run.log 最后若干行。
 * 重新加载失败时当前内存状态保持不变并提示；成功才整体替换；已收厅时不允许重新加载。
 * 读输入遇 EOF 返回。 */
void storage_menu(void);
/* 追加一条运行日志到 data/run.log：格式为 "[HH:MM:SS] <message>\n"，
 * 时间戳由 C 按当前 nowTick 换算（08:00 + nowTick*5 秒），fmt 及后续参数与
 * printf 族相同。写失败（目录/文件不可写等）必须向 stderr 明确报告，但不得崩溃，
 * 也不改变业务状态；所有模块在发生规则要求记录的业务事件时调用。
 * 参数：fmt 格式串，可为 NULL（此时直接返回）。返回值：无。 */
void log_event(const char *fmt, ...);

#endif /* BANK_H：头文件保护宏结束 */
