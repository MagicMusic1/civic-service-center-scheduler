#include "bank.h"
#include <stdio.h>

/*
 * window.c - 服务窗口状态机与“窗口管理”菜单（成员 B；规则冻结书 v1.1 第 3.3、3.4、3.5 节与第 5 节）
 *
 * 【模块职责】
 * 本文件管理工作量之外的窗口资源：4 个服务窗口（数组下标 0..3 对应界面上的
 * W1..W4）的状态机、窗口状态查询，以及窗口管理交互菜单。窗口状态共 4 种：
 *   IDLE        空闲，可被分配等待中的业务请求；
 *   SERVING     办理中，正在办理 currentRequestId 指向的那条请求；
 *   PAUSED      暂停，不参与窗口分配；
 *   MAINTENANCE 检修，不参与窗口分配。
 * 另有 pausePending：只在 SERVING 时可能为 1，表示“暂停待生效”——当前业务
 * 继续办完，办完的那一刻窗口转为 PAUSED（见 window_complete_services）。
 *
 * 【合法状态迁移（规则 3.3 的冻结表，集中在下面 4 个命令函数中）】
 *   命令      当前状态                        结果
 *   暂停      IDLE                            PAUSED
 *   暂停      SERVING（pausePending=0）      仍为 SERVING，pausePending=1
 *   暂停      SERVING（pausePending=1）      非法（ALREADY_PENDING）
 *   暂停      PAUSED / MAINTENANCE           非法（ALREADY_PAUSED / MAINTENANCE）
 *   恢复      PAUSED                          IDLE
 *   恢复      SERVING（pausePending=1）      取消待生效暂停：仍为 SERVING，pausePending=0
 *   恢复      SERVING（pausePending=0）      非法（NOT_PENDING）
 *   恢复      IDLE / MAINTENANCE             非法（ALREADY_IDLE / MAINTENANCE）
 *   开始检修  IDLE / PAUSED                   MAINTENANCE
 *   开始检修  SERVING / MAINTENANCE           非法（SERVING / ALREADY_MAINTENANCE）
 *   结束检修  MAINTENANCE                     IDLE
 *   结束检修  其他状态                        非法（NOT_MAINTENANCE）
 *   办理结束  SERVING（由 tick 第 2 步触发）  pausePending=0 时转 IDLE；=1 时转 PAUSED 并清 pausePending
 * 其余情况（包括未知状态值）一律视为非法迁移：只打印原因并记 WINDOW_REJECT 日志，
 * 状态不变、不调度、不保存快照（规则 3.3 最后一行）。
 *
 * 【每条成功命令的统一动作顺序】
 *   1. 修改窗口状态（以及必要的 pausePending 清理）；
 *   2. 写事件日志；
 *   3. 调用 window_release_waiting() 解除本窗口名下 WAITING 请求的分配
 *      （PAUSED / MAINTENANCE / 待生效暂停的窗口不再是分配候选，规则 3.4）；
 *   4. 调用 schedule_dispatch() 立即重新调度（规则 3.3 与 5.2：成功的窗口命令
 *      必须立即调度，可能让其他空闲窗口接走刚释放的请求）；
 *   5. 打印提示并返回 1。
 * 命令函数自身绝不调用 storage_save()：保存快照统一由 window_menu() 在命令
 * 返回 1 之后执行一次（规则 3.3 与 7.3）。保存失败只提示警告，不回滚内存状态。
 *
 * 【两个 tick 步函数】
 * window_account_tick() 与 window_complete_services() 由 sim.c 在每个 5 秒 tick
 * 中按第 5.1 节的固定顺序调用，它们不调度、不保存、不推进 nowTick。
 *
 * 【关键不变量】
 *   - pausePending 仅在 status == SERVING 时有意义且可能为 1，其他状态应为 0；
 *   - 任何 PAUSED / MAINTENANCE 窗口（以及 pausePending=1 的 SERVING 窗口）名下
 *     不得残留 windowId 指向它的 WAITING 请求；
 *   - SERVING 的请求不会因为暂停、取消暂停或检修而被改派或中断；
 *   - currentRequestId == -1 表示当前没有正在办理的请求；
 *   - 收厅（dayClosed=1）后禁止一切窗口命令，时间也不再推进，命令直接拒绝。
 */

/* 窗口状态显示时格式化时钟文本的缓冲区大小。HH:MM:SS 共 8 个字符再加结尾的
 * 字符串终止符，取 16 是留出余量的固定上限，配合 ui_format_clock() 使用。 */
#define WINDOW_CLOCK_BUFFER 16

/* 把 WindowStatus 枚举值转换为界面与日志使用的英文短名。
 * 仅用于显示，不参与任何业务判断；传入非法值时返回 "UNKNOWN" 便于排查。
 * 参数 status：WINDOW_* 枚举值。返回值：静态字符串，调用方不得修改。 */
static const char *window_status_name(int status)
{
    switch (status) {
    case WINDOW_IDLE: return "IDLE";
    case WINDOW_SERVING: return "SERVING";
    case WINDOW_PAUSED: return "PAUSED";
    case WINDOW_MAINTENANCE: return "MAINTENANCE";
    default: return "UNKNOWN";
    }
}

/* window_reject - 统一处理被拒绝的窗口命令。
 * 参数：
 *   windowId  窗口下标 0..3（调用前已做越界检查，本函数不再重复校验）；
 *   action    英文动作名，写入日志与提示：PAUSE / RESUME / MAINT_START / MAINT_END；
 *   reason    机器可读的英文原因码，如 CLOSED / ALREADY_PAUSED / NOT_PENDING；
 *   message   面向用户的英文原因短语，只用于 printf 提示。
 * 返回值：恒为 0，代表命令被拒绝（调用方据此不保存快照）。
 * 副作用：仅向标准输出打印一行提示并写一条 WINDOW_REJECT 日志；
 *         不改变窗口状态、不调度、不保存快照、不推进时间。
 * 为什么失败时什么都不做：规则 3.3 要求“命令失败不产生状态变化”，
 * 连计时、分配和快照都不应受失败命令影响。 */
static int window_reject(int windowId, const char *action,
                         const char *reason, const char *message)
{
    printf("Window W%d %s rejected: %s.\n", windowId + 1, action, message);
    log_event("WINDOW_REJECT window=W%d action=%s reason=%s",
              windowId + 1, action, reason);
    return 0;
}

/* window_release_waiting - 把某个窗口名下的等待请求退回“未分配”池。
 * 参数：
 *   windowId  被置为不可用（暂停、暂停待生效或开始检修）的窗口下标 0..3；
 *   reason    写入 REQ_REASSIGN 日志的原因码：PAUSE / PAUSE_PENDING / MAINTENANCE。
 * 处理范围：仅 state == REQ_STATE_WAITING 且 windowId == windowId 的请求；
 *   - 正在办理（SERVING）的请求属于窗口的当前业务，绝不改派；
 *   - 已预分配给其他窗口的等待请求不受影响；
 *   - DONE / TIMEOUT / SCHEDULED 请求不参与。
 * 动作：把命中的请求 windowId 置为 -1（未分配），并逐条记 REQ_REASSIGN 日志。
 * 返回：无。
 * 为什么需要它：按规则 3.4，PAUSED / MAINTENANCE 以及 pausePending=1 的窗口
 * 都不能成为新分配的候选；若不解绑，这些请求会一直挂在已停用的窗口上，
 * 而该窗口又不能办理，等于被卡死。解除后下一次 schedule_dispatch() 会按
 * (工作量, 队列长度, 窗口编号) 重新为它们选择可用窗口，或保持 -1 等待重试。
 * 注意：本函数自身不调用 schedule_dispatch()，由调用者在解除动作之后统一调度。 */
static void window_release_waiting(int windowId, const char *reason)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];

        if (request->state == REQ_STATE_WAITING &&
            request->windowId == windowId) {
            request->windowId = -1;
            log_event("REQ_REASSIGN id=%d from=W%d reason=%s",
                      request->id, windowId + 1, reason);
        }
    }
}

/* window_account_tick - tick 第 0 步：结算刚刚过去的 5 秒（规则 5.1 与 5.2）。
 * 调用时机：sim.c 在 nowTick++ 之前调用，此时窗口状态还是这 5 秒内生效的状态。
 * 计数规则（每个窗口每 tick 至多加 1）：
 *   SERVING     -> busyTicks++      （正在办理）
 *   PAUSED      -> pausedTicks++    （暂停）
 *   MAINTENANCE -> maintTicks++     （检修）
 *   IDLE        -> 三项都不计       （空闲但可用：仍留在利用率的可用分母里）
 * 为什么在时间推进前结算：这样业务结束的那一 tick 仍被算作忙碌，而暂停/检修
 * 从状态改变后的下一 tick 才开始计时，使手算、代码与审计口径一致（规则 5.2）。
 * 收厅（dayClosed）后时间不再推进，直接返回，不增加任何计数。
 * 副作用：只累加 busyTicks / pausedTicks / maintTicks；不调度、不保存、不改 nowTick。 */
void window_account_tick(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < WINDOW_COUNT; ++i) {
        ServiceWindow *win = &windows[i];

        if (win->status == WINDOW_SERVING) {
            win->busyTicks++;
        } else if (win->status == WINDOW_PAUSED) {
            win->pausedTicks++;
        } else if (win->status == WINDOW_MAINTENANCE) {
            win->maintTicks++;
        }
    }
}

/* window_complete_services - tick 第 2 步：完成到点的业务并更新窗口（规则 5.1、3.3）。
 * 调用时机：sim.c 在 nowTick 推进并执行 req_release_due() 之后调用。
 * 处理条件：state == REQ_STATE_SERVING 且 finishTick == nowTick（严格相等）。
 *   finishTick 在开始办理时确定为当时 nowTick + durationTick，而 tick 每次只
 *   前进 1，因此到点的那一 tick 恰好命中；未到点或已不在 SERVING 的请求跳过。
 * 对每个命中的请求：
 *   1. 请求状态置 DONE（无论窗口记录是否一致，业务本身已完成）；
 *   2. 通过 request->windowId 找窗口；若窗口号非法（-1 或越界，属于数据不一致
 *      的防御分支），只记一条 window=NONE 的 REQ_DONE 日志后继续，不碰窗口；
 *   3. 仅当窗口的 currentRequestId 正是该请求时，才清理窗口：
 *        - currentRequestId 置 -1，completedCount 加 1；
 *        - 若 pausePending == 1，说明办理中申请过暂停，此刻兑现：状态改为
 *          PAUSED、pausePending 清 0，并记 WINDOW_PAUSE_EFFECTIVE；
 *        - 否则若状态仍为 SERVING，回到 IDLE（等待下一次调度）。
 * 为什么这里不调度：规则 5.1 把“调度”固定在第 4 步 schedule_dispatch()；本函数
 * 只完成与清理状态。窗口转为 IDLE 后，下一步调度才会让它开始办理下一条。
 * 收厅后直接返回（正常收厅时已无 SERVING 请求，这是防御性检查）。
 * 副作用：请求 state 改为 DONE；窗口 currentRequestId / completedCount / status /
 *         pausePending 可能变化；写 REQ_DONE（可能还有 WINDOW_PAUSE_EFFECTIVE）日志。
 *         不调度、不保存、不推进时间。 */
void window_complete_services(void)
{
    int i;

    if (dayClosed) {
        return;
    }
    for (i = 0; i < requestCount; ++i) {
        Request *request = &requests[i];
        int windowId;

        if (request->state != REQ_STATE_SERVING ||
            request->finishTick != nowTick) {
            continue;
        }

        request->state = REQ_STATE_DONE;
        windowId = request->windowId;
        if (windowId < 0 || windowId >= WINDOW_COUNT) {
            log_event("REQ_DONE id=%d window=NONE finishTick=%d",
                      request->id, request->finishTick);
            continue;
        }

        {
            ServiceWindow *win = &windows[windowId];

            if (win->currentRequestId == request->id) {
                win->currentRequestId = -1;
                win->completedCount++;
                if (win->pausePending) {
                    win->status = WINDOW_PAUSED;
                    win->pausePending = 0;
                    log_event("WINDOW_PAUSE_EFFECTIVE window=W%d state=PAUSED",
                              windowId + 1);
                } else if (win->status == WINDOW_SERVING) {
                    win->status = WINDOW_IDLE;
                }
            }
        }
        log_event("REQ_DONE id=%d window=W%d finishTick=%d",
                  request->id, windowId + 1, request->finishTick);
    }
}

/* window_pause - 执行“暂停窗口”命令（规则 3.3）。
 * 参数：windowId 窗口下标 0..3（W1..W4）；越界直接返回 0，不打印、不记日志。
 * 返回值：1 = 合法且已生效；0 = 被拒绝（状态不变）。
 * 合法分支：
 *   - IDLE -> PAUSED：记 WINDOW_PAUSE；解除该窗口名下的等待分配（正常应为空，
 *     仍调用以维持不变量）；立即调度；打印 “Window Wn paused.”。
 *   - SERVING 且 pausePending=0：状态保持 SERVING，只把 pausePending 置 1。
 *     当前业务不中断、finishTick 不变；记 WINDOW_PAUSE_PENDING；解除本窗口
 *     名下等待请求的分配（待生效暂停的窗口已不是分配候选，规则 3.4，这些
 *     请求需要改派），并立即调度；打印当前业务继续的提示。
 * 非法分支（统一交给 window_reject，只提示并记日志，不改变任何状态）：
 *   - 已收厅 -> CLOSED；
 *   - SERVING 且 pausePending 已为 1 -> ALREADY_PENDING（不能重复申请暂停）；
 *   - PAUSED -> ALREADY_PAUSED（对已暂停窗口再次暂停不合法）；
 *   - MAINTENANCE -> MAINTENANCE（检修中不能暂停）；
 *   - 其他未知状态 -> BAD_STATE（防御）。
 * 快照：成功路径不在这里保存，由 window_menu() 在返回 1 后统一保存一次。
 * 注意：窗口进入 PAUSED（包括 pausePending 兑现后）从下一 tick 起计入
 * pausedTicks，并且暂停期间不能成为新分配候选。 */
int window_pause(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "PAUSE", "CLOSED",
                             "the center is closed");
    }

    if (win->status == WINDOW_IDLE) {
        win->status = WINDOW_PAUSED;
        win->pausePending = 0;
        log_event("WINDOW_PAUSE window=W%d state=PAUSED", windowId + 1);
        window_release_waiting(windowId, "PAUSE");
        schedule_dispatch();
        printf("Window W%d paused.\n", windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_SERVING) {
        if (win->pausePending) {
            return window_reject(windowId, "PAUSE", "ALREADY_PENDING",
                                 "a pause is already pending");
        }
        win->pausePending = 1;
        log_event("WINDOW_PAUSE_PENDING window=W%d state=SERVING pausePending=1",
                  windowId + 1);
        window_release_waiting(windowId, "PAUSE_PENDING");
        schedule_dispatch();
        printf("Window W%d pause is pending; current service continues.\n",
               windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_PAUSED) {
        return window_reject(windowId, "PAUSE", "ALREADY_PAUSED",
                             "the window is already paused");
    }
    if (win->status == WINDOW_MAINTENANCE) {
        return window_reject(windowId, "PAUSE", "MAINTENANCE",
                             "the window is under maintenance");
    }
    return window_reject(windowId, "PAUSE", "BAD_STATE", "invalid window state");
}

/* window_resume - 执行“恢复窗口 / 取消待生效暂停”命令（规则 3.3）。
 * 参数：windowId 窗口下标 0..3；越界直接返回 0。
 * 返回值：1 = 合法且已生效；0 = 被拒绝（状态不变）。
 * 合法分支：
 *   - PAUSED -> IDLE：清 pausePending（正常为 0），记 WINDOW_RESUME；立即调度，
 *     让恢复后的窗口有机会按规则接走等待请求；打印 “Window Wn resumed.”。
 *   - SERVING 且 pausePending=1：取消待生效暂停（v1.0 新增的撤销路径）：
 *     pausePending 清 0，状态仍为 SERVING，当前业务继续；记 WINDOW_PENDING_CANCEL；
 *     立即调度（窗口重新成为分配候选，先前被解除分配的等待请求可能重新
 *     分配给本窗口或其他更合适的窗口）；打印已取消的提示。
 * 非法分支：
 *   - 已收厅 -> CLOSED；
 *   - SERVING 且 pausePending=0 -> NOT_PENDING（正常办理中的窗口没有可取消的暂停）；
 *   - IDLE -> ALREADY_IDLE；
 *   - MAINTENANCE -> MAINTENANCE（检修只能通过“结束检修”退出，不能用恢复）；
 *   - 其他未知状态 -> BAD_STATE。
 * 快照：成功路径不保存，由 window_menu() 统一保存一次。 */
int window_resume(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "RESUME", "CLOSED",
                             "the center is closed");
    }

    if (win->status == WINDOW_PAUSED) {
        win->status = WINDOW_IDLE;
        win->pausePending = 0;
        log_event("WINDOW_RESUME window=W%d state=IDLE", windowId + 1);
        schedule_dispatch();
        printf("Window W%d resumed.\n", windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_SERVING) {
        if (!win->pausePending) {
            return window_reject(windowId, "RESUME", "NOT_PENDING",
                                 "the window is serving without a pending pause");
        }
        win->pausePending = 0;
        log_event("WINDOW_PENDING_CANCEL window=W%d state=SERVING pausePending=0",
                  windowId + 1);
        schedule_dispatch();
        printf("Pending pause for W%d cancelled; the window accepts waiting work again.\n",
               windowId + 1);
        return 1;
    }
    if (win->status == WINDOW_IDLE) {
        return window_reject(windowId, "RESUME", "ALREADY_IDLE",
                             "the window is already idle");
    }
    if (win->status == WINDOW_MAINTENANCE) {
        return window_reject(windowId, "RESUME", "MAINTENANCE",
                             "the window is under maintenance");
    }
    return window_reject(windowId, "RESUME", "BAD_STATE", "invalid window state");
}

/* window_start_maintenance - 执行“开始检修”命令（规则 3.3）。
 * 参数：windowId 窗口下标 0..3；越界直接返回 0。
 * 返回值：1 = 已进入 MAINTENANCE；0 = 被拒绝（状态不变）。
 * 合法性：只有 IDLE 或 PAUSED 可以开始检修。
 *   - SERVING 被拒绝（reason=SERVING）：正在办理业务的窗口不能进入检修，
 *     规则 3.3 明确把“办理中开始检修”列为非法迁移；
 *   - MAINTENANCE 被拒绝（ALREADY_MAINTENANCE）：不能重复开始检修；
 *   - 其他未知状态 -> BAD_STATE（防御）。
 * 成功动作：status = MAINTENANCE；pausePending 清 0（进入检修后不再有“待生效
 *   暂停”，离开检修时统一回到 IDLE，不会恢复成 PAUSED）；记 WINDOW_MAINT_START；
 *   执行“解除/确认本窗口无 WAITING 分配”：调用 window_release_waiting() 把任何
 *   仍指向本窗口的 WAITING 请求退回未分配池（正常应为空，这是兜底保护不变量）；
 *   立即调度；打印提示。检修从下一 tick 起才计入 maintTicks（本 tick 已按旧状态
 *   在 window_account_tick 中结算过）。
 * 快照：成功路径不保存，由 window_menu() 统一保存一次。 */
int window_start_maintenance(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "MAINT_START", "CLOSED",
                             "the center is closed");
    }
    if (win->status != WINDOW_IDLE && win->status != WINDOW_PAUSED) {
        if (win->status == WINDOW_SERVING) {
            return window_reject(windowId, "MAINT_START", "SERVING",
                                 "a serving window cannot enter maintenance");
        }
        if (win->status == WINDOW_MAINTENANCE) {
            return window_reject(windowId, "MAINT_START", "ALREADY_MAINTENANCE",
                                 "the window is already under maintenance");
        }
        return window_reject(windowId, "MAINT_START", "BAD_STATE",
                             "invalid window state");
    }

    win->status = WINDOW_MAINTENANCE;
    win->pausePending = 0;
    log_event("WINDOW_MAINT_START window=W%d state=MAINTENANCE", windowId + 1);
    window_release_waiting(windowId, "MAINTENANCE");
    schedule_dispatch();
    printf("Window W%d maintenance started.\n", windowId + 1);
    return 1;
}

/* window_end_maintenance - 执行“结束检修”命令（规则 3.3）。
 * 参数：windowId 窗口下标 0..3；越界直接返回 0。
 * 返回值：1 = 已回到 IDLE；0 = 被拒绝。
 * 合法性：仅 MAINTENANCE 可以结束检修，其余状态一律 NOT_MAINTENANCE；
 *   收厅后一律 CLOSED。
 * 成功动作：status = IDLE；pausePending 清 0（应为 0）；记 WINDOW_MAINT_END；
 *   立即调度——如果已有等待请求且技能匹配，schedule_dispatch() 可在同一条命令
 *   中让该窗口开始办理；打印提示。
 * 快照：成功路径不保存，由 window_menu() 统一保存一次。 */
int window_end_maintenance(int windowId)
{
    ServiceWindow *win;

    if (windowId < 0 || windowId >= WINDOW_COUNT) {
        return 0;
    }
    win = &windows[windowId];
    if (dayClosed) {
        return window_reject(windowId, "MAINT_END", "CLOSED",
                             "the center is closed");
    }
    if (win->status != WINDOW_MAINTENANCE) {
        return window_reject(windowId, "MAINT_END", "NOT_MAINTENANCE",
                             "the window is not under maintenance");
    }

    win->status = WINDOW_IDLE;
    win->pausePending = 0;
    log_event("WINDOW_MAINT_END window=W%d state=IDLE", windowId + 1);
    schedule_dispatch();
    printf("Window W%d maintenance ended.\n", windowId + 1);
    return 1;
}

/* window_show - 只读打印当前时间与 4 个窗口的状态。
 * 每行依次显示：窗口号（W1..W4，即数组下标 + 1）、状态英文名、是否有待生效
 * 暂停（pending/no）、当前办理的请求编号（#id 或 -）、累计完成数，以及
 * busyTicks / pausedTicks / maintTicks 三项计时累计。
 * clockText 缓冲区为 WINDOW_CLOCK_BUFFER 字节，足以容纳 ui_format_clock 输出的
 * “HH:MM:SS”及结尾字符串终止符。
 * 不修改任何状态、不写日志、不调度、不保存快照。 */
static void window_show(void)
{
    char clockText[WINDOW_CLOCK_BUFFER];
    int i;

    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("\n--- Window status at %s (ticks %d, %s) ---\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("%-4s %-12s %-8s %-8s %-9s %-6s %-7s %-7s\n",
           "Win", "Status", "Paused?", "Current", "Completed", "Busy", "Paused", "Maint");
    for (i = 0; i < WINDOW_COUNT; ++i) {
        const ServiceWindow *win = &windows[i];
        char current[16];

        if (win->currentRequestId >= 0) {
            snprintf(current, sizeof(current), "#%d", win->currentRequestId);
        } else {
            snprintf(current, sizeof(current), "-");
        }
        printf("W%-3d %-12s %-8s %-8s %-9d %-6d %-7d %-7d\n",
               i + 1, window_status_name(win->status),
               win->pausePending ? "pending" : "no", current,
               win->completedCount, win->busyTicks, win->pausedTicks,
               win->maintTicks);
    }
}

/* window_menu - “窗口管理”交互菜单（规则 3.3、7.3）。
 * 菜单项：1 查看状态（不选窗口、不产生状态变化）；2 暂停；3 恢复 / 取消待生效
 * 暂停；4 开始检修；5 结束检修；0 返回。
 * 流程：读入 0..5；0 返回；1 只调用 window_show()；2..5 先读窗口号 1..4，再转成
 * 0 基下标交给对应的命令函数。
 * 快照保存：actionOk 记录命令返回值，只有成功（1）才在这里调用一次
 * storage_save()；命令失败（0，含非法迁移与已收厅）不保存、不做任何事，因为
 * 状态根本没有改变（规则 3.3：命令失败不产生状态变化）。保存失败仅打印警告，
 * 不回滚内存状态，下一次成功状态变更时会再次尝试保存（规则 7.3）。
 * 调度：4 个窗口命令函数成功时已各自调用过 schedule_dispatch()，菜单不重复。
 * 时间：窗口菜单不推进 nowTick；tick 只由 sim.c 推进。
 * 输入：ui_input_range 返回 0（EOF 或读入失败）时直接退出菜单。
 * 说明：switch 的 default 分支把 actionOk 置 0 是防御性写法（choice 已被限制在
 * 0..5 且 1 已提前 continue），正常不会命中。 */
void window_menu(void)
{
    int choice;

    for (;;) {
        int actionOk=0;
        int windowNumber;

        printf("\n--- Window management ---\n");
        printf("1. View window status\n");
        printf("2. Pause a window\n");
        printf("3. Resume a window / cancel pending pause\n");
        printf("4. Start maintenance\n");
        printf("5. End maintenance\n");
        printf("0. Back\n");
        if (!ui_input_range("Choose: ", 0, 5, &choice)) {
            return;
        }
        if (choice == 0) {
            return;
        }
        if (choice == 1) {
            window_show();
            continue;
        }
        if (!ui_input_range("Window (1-4): ", 1, WINDOW_COUNT, &windowNumber)) {
            return;
        }
        switch (choice) {
        case 2:
            actionOk = window_pause(windowNumber - 1);
            break;
        case 3:
            actionOk = window_resume(windowNumber - 1);
            break;
        case 4:
            actionOk = window_start_maintenance(windowNumber - 1);
            break;
        case 5:
            actionOk = window_end_maintenance(windowNumber - 1);
            break;
        default:
            actionOk = 0;
            break;
        }
        if (actionOk) {
            /* 只有状态确实发生变化才保存快照；失败仅告警，不回滚内存状态。 */
            if (storage_save() != 0) {
                printf("Warning: snapshot could not be saved; state remains in memory.\n");
            }
        }
    }
}
