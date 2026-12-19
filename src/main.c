#include "bank.h"
#include <stdio.h>

/*
 * main.c —— 程序入口与主菜单（负责人：A）。
 *
 * 启动流程：
 *   1. 能拿到 argv[0] 时把它交给 storage_set_program_path()，供 storage.c 在
 *      当前工作目录不在工程树内时据此定位工程根目录和 data/ 快照；
 *   2. state_reset() 先把全部共享状态置为新营业日默认值，保证后续加载失败时
 *      内存里也不会残留未初始化的数据；
 *   3. storage_load() 读取并校验 data/requests.txt 与 data/resources.txt：
 *        - 返回 -1：只缺一个快照、文件损坏或校验失败，打印错误并以退出码 1 中止，
 *          绝不带着半份数据继续运行；
 *        - 返回 1：两个快照都不存在，按新营业日开始（storage.c 内部已调用
 *          state_reset() 并记录 NEW_DAY 日志）；
 *        - 返回 0：用快照完整恢复上次保存的营业状态（包括计时累计与电梯状态）。
 *   4. 进入主菜单循环，直到操作员选择 0 退出或标准输入结束（EOF）。
 *
 * 主菜单本身只负责显示和各模块子菜单的分派，不直接改业务字段；
 * 每个子菜单在成功的状态变更命令结束后各自调用 storage_save() 保存一次快照。
 */

#define MAIN_CLOCK_BUFFER 16   /* 时钟文本缓冲区大小，足以容纳 "HH:MM:SS" 与结尾 '\0' */

/* 打印启动横幅：系统名称与 A/B/C 三人的功能分工，仅在启动时显示一次。
 * 参数/返回值：无。只写标准输出，不改变任何业务状态。 */
static void main_print_header(void)
{
    printf("\n=== Civic Service Center Scheduler ===\n");
    printf("A: requests and time | B: windows and audit | C: elevator and data\n");
}

/* 打印主菜单：先显示当前虚拟时间、tick 数与营业状态（OPEN/CLOSED），
 * 再列出 1..6 六个功能入口和 0 退出。
 * 参数/返回值：无。只读 nowTick/dayClosed 并输出，不修改状态。 */
static void main_print_menu(void)
{
    char clockText[MAIN_CLOCK_BUFFER];

    /* 把 tick 换算成 HH:MM:SS；dayClosed=1 表示已收厅，只允许查看/审计/保存/退出。 */
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    printf("\n[Current time %s | ticks %d | %s]\n",
           clockText, nowTick, dayClosed ? "CLOSED" : "OPEN");
    printf("1. Request management (A)\n");
    printf("2. Advance time (A)\n");
    printf("3. Window management (B)\n");
    printf("4. Audit statistics (B)\n");
    printf("5. Elevator guidance (C)\n");
    printf("6. Data management (C)\n");
    printf("0. Exit\n");
}

/* 程序入口。
 * 参数：argc/argv 为标准命令行参数；argc > 0 且 argv[0] 可用时，argv[0] 被用作
 *       定位工程根目录的可选提示（不参与业务逻辑）。
 * 返回：0 正常退出（选择 0 或输入结束）；1 快照加载失败、启动中止。
 * 流程：设置程序路径提示 → 重置为默认状态 → 加载快照（失败即退出）→
 *       打印标题与新营业日/已加载提示 → 循环显示主菜单并按用户选择调用子菜单。
 * 主菜单的输入读取若遇到 EOF，会打印 Input closed. 后退出循环并返回 0。 */
int main(int argc, char *argv[])
{
    int choice;
    int loadResult;

    /* 先登记程序路径，storage.c 之后据它寻找 data/ 目录。 */
    if (argc > 0 && argv != 0 && argv[0] != 0) {
        storage_set_program_path(argv[0]);
    }
    /* 先置默认值再加载：加载失败时 main 直接退出，成功时由 storage_load 用快照
     * 覆盖（返回 1 时则保留新营业日默认值）。 */
    state_reset();
    loadResult = storage_load();
    if (loadResult < 0) {
        printf("Failed to load data snapshots. Startup aborted.\n");
        return 1;
    }

    main_print_header();
    if (loadResult == 1) {
        /* 两个快照都不存在：新营业日，state_reset 的默认值生效。 */
        printf("No snapshots found: a new business day has started.\n");
    } else {
        /* 返回值 0：两个快照均已通过校验并完整恢复。 */
        printf("Snapshots loaded.\n");
    }

    /* 主菜单循环。ui_input_range 只在 EOF 时返回 0，其余非法输入会提示后重输；
     * 输入范围限制在 0..6，因此 switch 的 default 实际不可达，仅作防御性分支。 */
    for (;;) {
        main_print_menu();
        if (!ui_input_range("Choose: ", 0, 6, &choice)) {
            printf("\nInput closed.\n");
            break;
        }
        switch (choice) {
        case 0:
            /* 退出：不额外保存快照，各命令在成功时已保存。 */
            return 0;
        case 1:
            req_menu();   /* A：请求录入与查询 */
            break;
        case 2:
            sim_menu();   /* A：整分钟推进时间 */
            break;
        case 3:
            window_menu();   /* B：窗口暂停/恢复/检修 */
            break;
        case 4:
            audit_menu();   /* B：只读审计报表 */
            break;
        case 5:
            elevator_menu();   /* C：引导任务、电梯检修 */
            break;
        case 6:
            storage_menu();   /* C：快照保存/重新加载/日志查看 */
            break;
        default:
            break;
        }
    }
    return 0;
}
