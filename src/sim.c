#include "bank.h"
#include <stdio.h>

/*
 * sim.c —— 时间推进与时间推进子菜单（负责人：A）。
 *
 * 本文件是整个模拟器里唯一可以修改 nowTick 的地方。sim_advance_minutes() 按
 * 《规则冻结_v1.1.md》第 5.1 节规定的固定 tick 顺序循环，每个 tick 依次执行：
 *   0. window_account_tick()      按推进前的窗口状态结算刚过去的 5 秒；
 *   1. nowTick++ → req_release_due()  到点预约请求转 WAITING；
 *   2. window_complete_services() 结束到点的办理，更新窗口；
 *   3. req_timeout_waiting()      等待满 30 分钟的请求转 TIMEOUT；
 *   4. schedule_dispatch()        分配窗口并按优先顺序开始办理；
 *   5. elevator_tick()            电梯最多移动一层；
 *   6. 收厅判定：nowTick >= 18:00 且请求表无 SCHEDULED/WAITING/SERVING、
 *      引导任务表无 WAITING/RUNNING 时置 dayClosed=1 并立即停止循环。
 * 顺序不可调换：例如超时判定在调度之前，保证等满 30 分钟的请求不会在同一 tick
 * 被拉去办理；计时在时间前进之前按旧状态结算，保证结束办理的那个 tick 仍算忙碌。
 * 本文件的推进循环不保存快照：由 sim_menu() 在整条命令（或中途收厅）结束后保存一次。
 */

#define SIM_CLOCK_BUFFER 16   /* 时钟文本缓冲区大小，足够容纳 "HH:MM:SS" 与结尾 '\0' */

/* 判断请求表中是否还有“未完成”的请求，供收厅判定使用。
 * 未完成指 SCHEDULED（未到点）、WAITING（等待中）或 SERVING（办理中）；
 * DONE 与 TIMEOUT 属于已结束，不计入。
 * 参数/返回值：无参数；返回 1 表示还有未完成请求，0 表示没有。只读。 */
static int sim_requests_unfinished(void)
{
    int i;

    for (i = 0; i < requestCount; ++i) {
        if (requests[i].state == REQ_STATE_SCHEDULED ||
            requests[i].state == REQ_STATE_WAITING ||
            requests[i].state == REQ_STATE_SERVING) {
            return 1;
        }
    }
    return 0;
}

/* 判断引导任务表中是否还有“未完成”的任务，供收厅判定使用。
 * 未完成指 WAITING（排队中）或 RUNNING（执行中）；DONE 不计入。
 * 参数/返回值：无参数；返回 1 表示还有未完成任务，0 表示没有。只读。 */
static int sim_guides_unfinished(void)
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

/* 按固定 tick 顺序推进整分钟数。
 * 参数：minutes 要推进的分钟数（正整数才有效；输入合法性由 sim_menu 先做范围检查，
 *       本函数对 minutes <= 0 直接返回 0）。
 * 返回：实际推进的 tick 数。正常推进为 minutes * TICKS_PER_MINUTE；若中途满足
 *       收厅条件，则只统计到收厅 tick 为止，并立即停止（不补走剩余分钟）。
 *       以下情况不推进并返回 0：minutes <= 0、dayClosed 已经为 1、或 nowTick 不在
 *       整分钟边界（nowTick % 12 != 0）。
 * 流程：外层每分钟、内层 12 个 tick；每个 tick 依次执行 tick 步骤 0..5，然后做
 *       收厅判定（步骤 6）。收厅判定只在 tick 末尾进行：nowTick >= 18:00 且两类
 *       任务均清空时置 dayClosed=1 并记录 DAY_CLOSED 日志；循环因此提前结束。
 * 副作用：修改 nowTick、dayClosed 及相关资源状态，调用各 tick 步骤函数和日志；
 *       当实际推进了至少 1 tick 时记录 TIME_ADVANCE（ticks、nowTick、dayClosed）。
 *       本函数不保存快照；由调用方（sim_menu）在命令结束后保存一次。 */
int sim_advance_minutes(int minutes)
{
    int minute;
    int step;
    int advanced;

    if (minutes <= 0 || dayClosed) {
        return 0;
    }
    /* 操作命令只发生在整分钟边界；不满足时说明内部状态异常，拒绝推进，
     * 避免把非整分钟的时间继续向外推进。 */
    if (nowTick % TICKS_PER_MINUTE != 0) {
        return 0;
    }

    advanced = 0;
    /* 外层按分钟循环；内层固定走 12 个 tick（12 × 5 秒 = 1 分钟）。
     * 每轮内层如果收厅，dayClosed 变 1 并 break，外层循环条件也随之结束。 */
    for (minute = 0; minute < minutes && !dayClosed; ++minute) {
        for (step = 0; step < TICKS_PER_MINUTE; ++step) {
            /* 0. 时间前进之前，按当前窗口状态结算刚过去的 5 秒：
             *    SERVING→busyTicks、PAUSED→pausedTicks、MAINTENANCE→maintTicks。 */
            window_account_tick();
            nowTick++;
            /* 1. 释放 arrivalTick == 新 nowTick 的 SCHEDULED 请求为 WAITING。 */
            req_release_due();
            /* 2. 结束 finishTick == nowTick 的办理并更新窗口（不调度）。 */
            window_complete_services();
            /* 3. 等待满 360 tick 的 WAITING 请求转 TIMEOUT（先于调度）。 */
            req_timeout_waiting();
            /* 4. 分配窗口并让 IDLE 窗口按优先级开始办理。 */
            schedule_dispatch();
            /* 5. 电梯推进一个 tick（最多一层）。 */
            elevator_tick();
            advanced++;

            /* 6. 只在 tick 末尾判定收厅：已到 18:00 或之后，且请求表与引导任务表
             *    都没有未完成项。满足时置 dayClosed=1、记录日志，并停止本 tick
             *    循环（不补走剩余分钟）。 */
            if (nowTick >= ENTRY_CLOSE_TICK &&
                !sim_requests_unfinished() &&
                !sim_guides_unfinished()) {
                dayClosed = 1;
                log_event("DAY_CLOSED nowTick=%d", nowTick);
                break;
            }
        }
    }

    /* 至少推进过 1 tick 才记录时间推进日志；被拒绝/未推进的调用不产生日志。 */
    if (advanced > 0) {
        log_event("TIME_ADVANCE ticks=%d nowTick=%d dayClosed=%d",
                  advanced, nowTick, dayClosed);
    }
    return advanced;
}

/* 时间推进子菜单（主菜单选项 2）。
 * 先显示当前虚拟时间和 tick 数，若已收厅则提示并返回；若 nowTick 不在整分钟
 * 边界（理论上只在异常状态出现）也提示并返回，避免继续推进破坏整分钟约束。
 * 随后循环读取要推进的分钟数：
 *   - 输入格式非法：ui_input_int 已提示，这里继续重读；EOF 时直接返回；
 *   - 输入 0：取消并返回；
 *   - 输入负数：提示 Minutes must be positive. 后重读；
 *   - 正整数：交给 sim_advance_minutes() 推进。
 * 推进后打印实际推进的 tick 数（中途收厅时可能少于输入分钟数）与最新时间；
 * 若实际推进 > 0，由本菜单调用一次 storage_save() 保存快照，失败时只打印警告，
 * 内存状态保持不变，留待下一次成功的状态变更再保存。
 * 参数/返回值：无。通过 sim_advance_minutes 改变时间与业务状态，通过 storage_save
 * 写入快照。 */
void sim_menu(void)
{
    int minutes;
    int actual;
    char clockText[SIM_CLOCK_BUFFER];

    printf("\n--- Time advancement ---\n");
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("Current time: %s (%d ticks)%s\n", clockText, nowTick,
           dayClosed ? " [CLOSED]" : "");
    if (dayClosed) {
        printf("The center is closed. Time cannot advance.\n");
        return;
    }
    if (nowTick % TICKS_PER_MINUTE != 0) {
        printf("Internal state is not on a whole-minute boundary; cannot advance.\n");
        return;
    }

    for (;;) {
        if (!ui_input_int("Minutes to advance (0 to cancel): ", &minutes)) {
            /* 读输入失败：若是 EOF 无法继续交互，返回上级；否则是格式错误，重读。 */
            if (feof(stdin)) {
                return;
            }
            continue;
        }
        if (minutes == 0) {
            return;
        }
        if (minutes < 0) {
            printf("Minutes must be positive.\n");
            continue;
        }
        break;
    }

    actual = sim_advance_minutes(minutes);
    printf("Advanced %d tick(s).\n", actual);
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("Current time: %s. %s\n", clockText,
           dayClosed ? "The center is now closed." : "");
    /* 整条时间推进命令（可能被收厅中断）结束后保存一次快照；未推进则不保存。 */
    if (actual > 0) {
        if (storage_save() != 0) {
            printf("Warning: snapshot could not be saved; state remains in memory.\n");
        }
    }
}
