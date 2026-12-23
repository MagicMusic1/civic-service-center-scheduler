#include "bank.h"
#include <stdio.h>
#include <string.h>

/*
 * audit.c - 只读审计统计（成员 D；规则冻结书 v1.1 第 6 节）
 *
 * 【职责】把全局状态汇总成 AuditSummary，并打印 “Audit statistics” 报表。菜单
 * audit_menu() 与测试都调用 audit_build_summary()，全项目只有这一份计算口径
 * （规则 6 最后一条：A/B/C/D 不得各自另写一套）。本文件所有函数都不修改全局状态、
 * 不推进时间、不记日志、不保存快照。
 *
 * 【口径一：等待时间只取 DONE 样本】
 *   平均等待时间 = 所有 state==DONE 请求的 (serviceStartTick - arrivalTick) 之和
 *                  / DONE 样本数 / 12.0（分钟），显示保留 2 位小数；
 *   最长等待时间 = 同一批 DONE 样本中最大的 (serviceStartTick - arrivalTick)
 *                  / 12.0（分钟），保留 2 位小数；
 *   没有 DONE 样本时输出负数哨兵，打印为 N/A。
 *   TIMEOUT 请求没有 serviceStartTick（为 -1）、SCHEDULED/WAITING/SERVING 的等待
 *   尚未结束，都不进入等待统计，只计入各自的数量或未完成计数（规则 6：中途查看
 *   报表时未完成样本不计入等待统计）。等待老化只影响取请求顺序，不改 arrivalTick，
 *   等待时间始终是“开始办理 tick - 到达 tick”。
 *
 * 【口径二：窗口利用率的分母要扣除暂停与检修】
 *   availableTicks = nowTick - pausedTicks - maintTicks；
 *   窗口利用率 = busyTicks / availableTicks，以百分比（0..100）保存；
 *   分母 <= 0（例如刚开门 nowTick==0，或整段时间都在暂停/检修）时无意义，
 *   输出负数哨兵，打印为 N/A。
 *   空闲但可用的 tick 仍留在分母中（它是“可用时间”的一部分，只是没在办理）；
 *   暂停与检修的 tick 从分母扣除，并在报表中单独显示分钟数供解释。
 *   总利用率 = 全部窗口 busyTicks 之和 / 全部窗口 availableTicks 之和（先分别
 *   求和再相除，不是各窗口利用率的算术平均）；分母为 0 时同样为 N/A。某窗口
 *   可用 tick 为 0 时它自己的利用率显示 N/A，但其 busyTicks 仍照常计入总分子
 *   （与规则公式 ΣbusyTicks / ΣavailableTicks 一致）。
 *
 * 【辅助统计】请求 DONE / TIMEOUT 数、当前未完成数（SCHEDULED+WAITING+SERVING）、
 * 当前待办理数（WAITING）；各窗口 busy / paused / maint / available tick 与利用率；
 * 引导任务 WAITING / RUNNING / DONE 数；电梯空驶次数与超载拒绝次数；S3 分业务
 * 类型（SOCIAL/MEDICAL/HOUSEHOLD/ENTERPRISE）的 DONE 数、TIMEOUT 数、平均等待
 * （仅该类型的 DONE 样本，样本口径与总平均完全一致；无样本显示 N/A）。
 *
 * 【负数哨兵约定】AuditSummary 中 double 类型的等待/利用率字段若为负数，表示
 * “无样本”或“分母为 0 无法计算”，由 audit_print_double() 打印为 N/A；合法的
 * 等待分钟数与利用率百分比都 >= 0。
 */

/* audit_menu() 中保存 ui_format_clock() 输出的“HH:MM:SS”时钟文本的缓冲区大小。
 * 8 个可见字符加结尾终止符，取 16 留有余量。 */
#define AUDIT_CLOCK_BUFFER 16

/* audit_build_summary - 根据当前全局状态计算完整的审计汇总（规则第 6 节）。
 * 参数：out 指向调用方提供的 AuditSummary；为 0（空指针）时直接返回，不做任何事。
 * 返回值：无。成功时 out 的每个字段都会被重新填写：先 memset 清零，再把
 *   averageWaitMinutes、longestWaitMinutes、totalUtilization 与各窗口/各类型的
 *   无样本项预置为 -1.0，因此调用方无需预先清零。
 * 局部变量：
 *   doneWaitSamples / doneWaitTicks   全部 DONE 有效样本的个数与等待 tick 总和；
 *   longestWaitTicks                  全部 DONE 有效样本中的最大等待 tick；
 *   typeWaitTicks[] / typeWaitSamples[]  按业务类型分开累计的等待 tick 与样本数；
 *   totalBusy / totalAvailable        所有窗口 busyTicks、availableTicks 的总和
 *                                     （用 long long 防止累加溢出）。
 * 处理顺序：先遍历请求表，再遍历窗口，最后统计引导任务并复制电梯计数器。
 * 只读：不修改 requests / windows / guideTasks / elevator，也不写日志、不保存快照。 */
void audit_build_summary(AuditSummary *out)
{
    int i;
    int doneWaitSamples = 0;
    long long doneWaitTicks = 0;
    int longestWaitTicks = 0;
    long long typeWaitTicks[REQ_TYPE_COUNT];
    int typeWaitSamples[REQ_TYPE_COUNT];
    long long totalBusy = 0;
    long long totalAvailable = 0;

    if (out == 0) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->averageWaitMinutes = -1.0;
    out->longestWaitMinutes = -1.0;
    out->totalUtilization = -1.0;
    for (i = 0; i < WINDOW_COUNT; ++i) {
        out->windowUtilization[i] = -1.0;
    }
    for (i = 0; i < REQ_TYPE_COUNT; ++i) {
        out->typeAverageWaitMinutes[i] = -1.0;
        typeWaitTicks[i] = 0;
        typeWaitSamples[i] = 0;
    }

    /* 遍历全部请求：计数、累计仅 DONE 的等待样本，并按业务类型分开统计。 */
    for (i = 0; i < requestCount; ++i) {
        const Request *request = &requests[i];

        if (request->state == REQ_STATE_DONE) {
            /* DONE：计入完成数；只有 serviceStartTick >= arrivalTick 的才算有效
             * 等待样本（防御不一致数据）。TIMEOUT/未完成请求不会进入这几个分支。 */
            out->requestDoneCount++;
            if (request->type >= 0 && request->type < REQ_TYPE_COUNT) {
                out->typeDoneCount[request->type]++;
            }
            if (request->serviceStartTick >= request->arrivalTick) {
                int waitTicks = request->serviceStartTick - request->arrivalTick;

                doneWaitTicks += (long long)waitTicks;
                doneWaitSamples++;
                if (waitTicks > longestWaitTicks) {
                    longestWaitTicks = waitTicks;
                }
                if (request->type >= 0 && request->type < REQ_TYPE_COUNT) {
                    typeWaitTicks[request->type] += (long long)waitTicks;
                    typeWaitSamples[request->type]++;
                }
            }
        } else if (request->state == REQ_STATE_TIMEOUT) {
            /* 超时请求：计 TIMEOUT 数（含分业务），没有 serviceStartTick，不进等待样本。 */
            out->requestTimeoutCount++;
            if (request->type >= 0 && request->type < REQ_TYPE_COUNT) {
                out->typeTimeoutCount[request->type]++;
            }
        } else if (request->state == REQ_STATE_WAITING) {
            /* 等待中：属于未完成，同时计入“当前待办理数”。 */
            out->requestUnfinishedCount++;
            out->requestWaitingCount++;
        } else if (request->state == REQ_STATE_SCHEDULED ||
                   request->state == REQ_STATE_SERVING) {
            /* 已预约未到点、正在办理：只计入未完成，不算待办理。 */
            out->requestUnfinishedCount++;
        }
    }
    if (doneWaitSamples > 0) {
        /* 平均 = 等待 tick 总和 / 样本数 / 12（tick 换算成分钟）；有样本才计算，
         * 否则保持 -1.0 哨兵。 */
        out->averageWaitMinutes =
            (double)doneWaitTicks / (double)doneWaitSamples / (double)TICKS_PER_MINUTE;
        out->longestWaitMinutes =
            (double)longestWaitTicks / (double)TICKS_PER_MINUTE;
    }
    for (i = 0; i < REQ_TYPE_COUNT; ++i) {
        /* S3 分业务平均：仅该类型自己的 DONE 样本；无样本保持 -1.0。 */
        if (typeWaitSamples[i] > 0) {
            out->typeAverageWaitMinutes[i] =
                (double)typeWaitTicks[i] / (double)typeWaitSamples[i] /
                (double)TICKS_PER_MINUTE;
        }
    }

    /* 各窗口计时与利用率，以及所有窗口的汇总（总利用率用）。 */
    for (i = 0; i < WINDOW_COUNT; ++i) {
        const ServiceWindow *win = &windows[i];
        /* 可用 tick = 已过去的总 tick - 暂停 tick - 检修 tick；
         * 空闲但可用的 tick 仍留在分母中。 */
        int available = nowTick - win->pausedTicks - win->maintTicks;

        out->windowBusyTicks[i] = win->busyTicks;
        out->windowPausedTicks[i] = win->pausedTicks;
        out->windowMaintTicks[i] = win->maintTicks;
        out->windowAvailableTicks[i] = available;
        if (available > 0) {
            /* 乘 100.0 再除：用浮点除法得到百分比，避免整数除法截断。 */
            out->windowUtilization[i] =
                (double)win->busyTicks * 100.0 / (double)available;
        }
        totalBusy += (long long)win->busyTicks;
        totalAvailable += (long long)available;
    }
    if (totalAvailable > 0) {
        /* 总利用率 = ΣbusyTicks / ΣavailableTicks；分母为 0 时保持 -1.0。 */
        out->totalUtilization =
            (double)totalBusy * 100.0 / (double)totalAvailable;
    }

    /* 引导任务三态计数与电梯累计计数器（直接复制，不做换算）。 */
    for (i = 0; i < guideTaskCount; ++i) {
        if (guideTasks[i].state == GUIDE_TASK_WAITING) {
            out->guideWaitingCount++;
        } else if (guideTasks[i].state == GUIDE_TASK_RUNNING) {
            out->guideRunningCount++;
        } else if (guideTasks[i].state == GUIDE_TASK_DONE) {
            out->guideDoneCount++;
        }
    }
    out->elevatorEmptyRunCount = elevator.emptyRunCount;
    out->elevatorOverloadCount = elevator.overloadCount;
}

/* audit_print_double - 按列宽 width 打印审计数值；负数哨兵打印不带单位的 N/A。
 * 保留两位小数时按 round-half-to-even 舍入，避免不同 C 运行库 printf 的平局差异；
 * decimals 为 0 时按整数打印；suffix 为数值后的单位/换行，值无效时只保留换行。 */
static void audit_print_double(double value, int width, int decimals, const char *suffix)
{
    char number[32];
    double scaled, fraction;
    long whole, hundredths;

    if (value < 0.0) {
        printf("%*s", width, "N/A");
        if (suffix[0] != '\0' && suffix[strlen(suffix) - 1] == '\n') putchar('\n');
        return;
    }
    if (decimals == 0) {
        snprintf(number, sizeof(number), "%.0f", value);
    } else {
        scaled = value * 100.0;
        whole = (long)scaled;
        fraction = scaled - (double)whole;
        hundredths = whole + ((fraction > 0.5 || (fraction == 0.5 && (whole % 2) != 0)) ? 1 : 0);
        snprintf(number, sizeof(number), "%ld.%02ld", hundredths / 100, hundredths % 100);
    }
    printf("%*s%s", width, number, suffix);
}

/* audit_menu - 打印只读审计报表（规则第 6 节；界面文本为固定英文 ASCII）。
 * 依次输出：
 *   1. 当前虚拟时间（HH:MM:SS）、nowTick 与 OPEN/CLOSED；
 *   2. 请求计数：DONE / TIMEOUT / 未完成（SCHEDULED+WAITING+SERVING）/ 待办理（WAITING）；
 *   3. 平均与最长等待时间（仅 DONE 样本；无样本显示 N/A）；
 *   4. 每窗口 busyTicks / pausedTicks / maintTicks / availableTicks / Busy% 表，
 *      以及总利用率（Σbusy / Σavailable；available = nowTick - paused - maint）；
 *   5. 引导任务三态计数、电梯空驶次数与超载拒绝次数；
 *   6. 按业务类型（SOCIAL/MEDICAL/HOUSEHOLD/ENTERPRISE）的 DONE / TIMEOUT / 平均等待。
 * clockText 使用 AUDIT_CLOCK_BUFFER 字节缓冲接收 ui_format_clock() 的结果。
 * 不修改状态、不调度、不写日志、不保存快照；所有数字都来自 audit_build_summary()。 */
void audit_menu(void)
{
    AuditSummary summary;
    char clockText[AUDIT_CLOCK_BUFFER];
    int i;

    audit_build_summary(&summary);
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));

    printf("\n=== Audit statistics ===\n");
    printf("Current time: %s (ticks %d, %s)\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("Requests: DONE=%d  TIMEOUT=%d  unfinished=%d  waiting=%d\n",
           summary.requestDoneCount, summary.requestTimeoutCount,
           summary.requestUnfinishedCount, summary.requestWaitingCount);
    printf("Average waiting time (DONE only): ");
    audit_print_double(summary.averageWaitMinutes, 0, 2, " min\n");
    printf("Longest waiting time (DONE only): ");
    audit_print_double(summary.longestWaitMinutes, 0, 2, " min\n");

    printf("\nWindow utilization (ticks / available ticks):\n");
    printf("%-4s %-7s %-8s %-8s %-9s %-9s %-8s\n",
           "Win", "Busy", "Paused", "Maint", "Available", "Busy%", "");
    for (i = 0; i < WINDOW_COUNT; ++i) {
        printf("W%-3d %-7d %-8d %-8d %-9d ",
               i + 1, summary.windowBusyTicks[i],
               summary.windowPausedTicks[i], summary.windowMaintTicks[i],
               summary.windowAvailableTicks[i]);
        audit_print_double(summary.windowUtilization[i], 7, 2, "%\n");
    }
    printf("Total utilization: ");
    audit_print_double(summary.totalUtilization, 0, 2, "%\n");

    printf("\nGuide tasks: WAITING=%d  RUNNING=%d  DONE=%d\n",
           summary.guideWaitingCount, summary.guideRunningCount,
           summary.guideDoneCount);
    printf("Elevator: empty runs=%d  overload rejections=%d\n",
           summary.elevatorEmptyRunCount, summary.elevatorOverloadCount);

    printf("\nBy business type (waiting averages use DONE samples only):\n");
    printf("%-14s %-6s %-8s %-10s\n", "Type", "DONE", "TIMEOUT", "AvgWait");
    for (i = 0; i < REQ_TYPE_COUNT; ++i) {
        printf("%-14s %-6d %-8d ",
               req_type_name(i), summary.typeDoneCount[i],
               summary.typeTimeoutCount[i]);
        audit_print_double(summary.typeAverageWaitMinutes[i], 0, 2, " min\n");
    }
}
