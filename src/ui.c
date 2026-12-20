#include "bank.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>

/*
 * ui.c —— 控制台输入/输出辅助函数（负责人：A）。
 *
 * 本模块只负责“读一行/读整数/读区间/读时刻/格式化时钟”这类界面层通用操作，
 * 不修改任何业务状态、不调度、不保存快照。约定：
 *   - 所有“读取”函数在遇到 EOF 或读错误时返回 0，由上层菜单据此优雅退出；
 *   - 非法格式/超长行属于可恢复错误：打印一条提示后返回 0，上层循环通常让用户重输；
 *   - 这些函数本身不打印菜单，只打印 prompt 与固定的英文错误提示。
 */

#define UI_LINE_SIZE 256   /* 内部读取一行的缓冲区长度（含结尾 '\0'） */

/* 丢弃当前输入行中剩余的字符，直到读到换行符或 EOF。
 * 用途：当用户输入的一行超过缓冲区容量时，ui_input_line 已读走前半段，
 * 用本函数把同一行后半段清掉，避免它被当成下一条输入。
 * 参数/返回值：无；只从 stdin 读取字符，不改变任何业务状态。 */
static void ui_clear_input_line(void)
{
    int ch;

    while ((ch = getchar()) != '\n' && ch != EOF) {
        /* 本循环体不做任何事：仅为逐个读走并丢弃超长行剩余字符。 */
    }
}

/* 判断字符是否为行首/行尾需要去掉的空白。
 * 只把空格、制表符和回车符视为可裁剪空白；回车符用于处理 Windows 的 CRLF 行尾
 * （fgets 只去掉换行符，留下 '\r'）。
 * 参数：ch 待判断字符。返回：1 需要裁剪，0 不需要。 */
static int ui_is_trim_char(char ch)
{
    return (ch == ' ' || ch == '\t' || ch == '\r') ? 1 : 0;
}

/* 打印提示并读取一行，去掉首尾空白后写入调用方缓冲区。
 * 参数：
 *   prompt 提示文本，可为 NULL（为 NULL 时只读不打印）；
 *   buffer 接收缓冲区，不能为 NULL；
 *   size   buffer 容量，必须大于 0（至少能放下一个字符和结尾 '\0'）。
 * 返回：1 成功（允许输入空行，此时 buffer 为空串）；0 表示 buffer/size 非法、
 *       遇到 EOF 或读错误；若整行放不下，则会丢弃该行剩余部分并打印
 *       Input is too long.，同样返回 0。
 * 细节：用 fgets 读入；行尾换行符会被去掉；若缓冲区没有读到换行符且 stdin 尚未
 * 到 EOF，就判定为超长行并清空剩余输入；再去掉行尾与行首的空格/制表符/回车，
 * 这样粘贴或误敲的前后空白不会让合法数字或菜单选项被误判为非法输入。
 * 副作用：只读 stdin、写 stdout，不修改任何业务状态、不保存快照。 */
int ui_input_line(const char *prompt, char *buffer, int size)
{
    size_t length;
    size_t start;

    if (buffer == NULL || size <= 0) {
        return 0;
    }
    if (prompt != NULL) {
        fputs(prompt, stdout);
        fflush(stdout);
    }
    if (fgets(buffer, size, stdin) == NULL) {
        return 0;
    }

    /* 第一步：处理行尾。读到 '\n' 就把它替换成 '\0'；没读到 '\n' 且不是 EOF，
     * 说明这一行比缓冲区长，必须清掉剩余字符并报错。 */
    length = strlen(buffer);
    if (length > 0 && buffer[length - 1] == '\n') {
        buffer[length - 1] = '\0';
    } else if (!feof(stdin)) {
        ui_clear_input_line();
        printf("Input is too long.\n");
        return 0;
    }

    /* 第二步：裁剪首尾空白。先删行尾，再从开头数出需要跳过的空白个数；
     * 若开头有空白，用 memmove 把剩余内容（连同结尾 '\0'）整体左移。 */
    length = strlen(buffer);
    while (length > 0 && ui_is_trim_char(buffer[length - 1])) {
        length--;
        buffer[length] = '\0';
    }
    start = 0;
    while (buffer[start] != '\0' && ui_is_trim_char(buffer[start])) {
        start++;
    }
    if (start > 0) {
        memmove(buffer, buffer + start, length - start + 1);
    }
    return 1;
}

/* 读取一整行并把它解析为一个完整的十进制整数。
 * 参数：prompt 提示文本（可含 NULL 语义同 ui_input_line）；
 *       valueOut 输出整数，不能为 NULL。
 * 返回：1 成功；0 表示参数非法、EOF/读错误（含超长行）、或这一行不是合法整数
 *       （残片、带多余字符、溢出 long 或 int 范围）；格式非法时会打印
 *       Invalid integer.，并返回 0。
 * 规则：先把 errno 清零再调用 strtol（base 10）；要求至少读到一个数字
 * （end != line）、整行在数字后立刻结束（*end == '\0'，不允许 12abc 这类输入）、
 * 未发生 ERANGE 溢出且结果落在 int 范围；全部满足才写回 *valueOut。
 * 只读输入并写输出参数，不修改业务状态。 */
int ui_input_int(const char *prompt, int *valueOut)
{
    char line[UI_LINE_SIZE];
    char *end;
    long value;

    if (valueOut == NULL) {
        return 0;
    }
    if (!ui_input_line(prompt, line, (int)sizeof(line))) {
        return 0;
    }

    errno = 0;
    end = NULL;
    value = strtol(line, &end, 10);
    if (end == line || *end != '\0' || errno == ERANGE ||
        value < INT_MIN || value > INT_MAX) {
        printf("Invalid integer.\n");
        return 0;
    }
    *valueOut = (int)value;
    return 1;
}

/* 反复读取整数，直到得到一个落在闭区间 [low, high] 内的值。
 * 参数：prompt 提示文本；low/high 合法范围（含端点）；valueOut 输出结果，可为 NULL
 *       （为 NULL 时只做校验、不输出）。
 * 返回：1 成功；0 仅在 stdin 遇到 EOF/读错误时（菜单据此退出）。
 * 细节：ui_input_int 因格式非法或超长行返回 0 时，只要不是 EOF/错误就打印提示并
 * 继续重试；整数越界时打印允许范围后重试。
 * 副作用：只读 stdin、写 stdout，不修改业务状态。 */
int ui_input_range(const char *prompt, int low, int high, int *valueOut)
{
    int value;

    for (;;) {
        if (!ui_input_int(prompt, &value)) {
            if (feof(stdin) || ferror(stdin)) {
                return 0;
            }
            continue;
        }
        if (value < low || value > high) {
            printf("Please enter a number from %d to %d.\n", low, high);
            continue;
        }
        if (valueOut != NULL) {
            *valueOut = value;
        }
        return 1;
    }
}

/* 反复读取 HH:MM 格式的时刻，并换算成 tick 写入输出参数。
 * 参数：prompt 提示文本；tickOut 输出换算后的 tick，可为 NULL（只校验不输出）。
 * 返回：1 成功；0 仅在 stdin 遇到 EOF/读错误时。
 * 细节：
 *   - 严格校验整行是 5 个字符的 HH:MM（两位数字 + 冒号 + 两位数字），
 *     不接受正负号、单数字、秒或尾随字符；否则提示 Invalid time. 并重输；
 *   - 小时限定 0..23、分钟限定 0..59，越界提示 00:00 到 23:59 后重输；
 *   - 换算公式：tick = ((hour - 8) * 60 + minute) * TICKS_PER_MINUTE，08:00 = 0；
 *     因此 08:00 之前的时刻会得到负 tick，本函数仍会接受，随后由业务校验
 *     （如 req_add 的到达时间检查）拒绝。
 *   - 超长行由 ui_input_line 返回 0 并提示，属于可恢复错误，继续循环重读。
 * 副作用：只读 stdin、写 stdout，不修改业务状态、不保存快照。 */
int ui_input_time(const char *prompt, int *tickOut)
{
    char line[UI_LINE_SIZE];
    int hour, minute;

    for (;;) {
        if (!ui_input_line(prompt, line, (int)sizeof(line))) {
            /* 超长行可恢复（继续重读）；EOF/读错误不可恢复（返回 0）。 */
            if (feof(stdin) || ferror(stdin)) {
                return 0;
            }
            continue;
        }
        if (strlen(line) != 5 || line[2] != ':' ||
            line[0] < '0' || line[0] > '9' || line[1] < '0' || line[1] > '9' ||
            line[3] < '0' || line[3] > '9' || line[4] < '0' || line[4] > '9') {
            printf("Invalid time. Use HH:MM.\n");
            continue;
        }
        hour = (line[0] - '0') * 10 + (line[1] - '0');
        minute = (line[3] - '0') * 10 + (line[4] - '0');
        if (hour > 23 || minute > 59) {
            printf("Invalid time. Use 00:00 to 23:59.\n");
            continue;
        }
        if (tickOut != NULL) {
            /* 把墙上时间换算成以 08:00 为 0 的 5 秒 tick；早于 08:00 的结果为负数。 */
            *tickOut = ((hour - 8) * 60 + minute) * TICKS_PER_MINUTE;
        }
        return 1;
    }
}

/* 把 tick 格式化为 HH:MM:SS 文本（08:00 = 0 tick，1 tick = 5 秒）。
 * 参数：tick 要格式化的时间；buffer 输出缓冲区（不能为 NULL）；size 缓冲区容量。
 * 返回：无。
 * 细节：buffer 为 NULL 或 size <= 0 时直接返回；tick < 0（如早于 08:00 的非法时间）
 * 输出 "--:--:--"；否则用 OPEN_TIME_SECONDS 加上 tick*5 秒换算成时、分、秒，
 * 以两位补零格式写入，结果超长时由 snprintf 安全截断。
 * 只写调用方缓冲区，不修改业务状态。 */
void ui_format_clock(int tick, char *buffer, int size)
{
    int totalSeconds;
    int hour;
    int minute;
    int second;

    if (buffer == NULL || size <= 0) {
        return;
    }
    if (tick < 0) {
        snprintf(buffer, (size_t)size, "--:--:--");
        return;
    }
    totalSeconds = OPEN_TIME_SECONDS + tick * SECONDS_PER_TICK;
    hour = totalSeconds / 3600;
    minute = (totalSeconds % 3600) / 60;
    second = totalSeconds % 60;
    snprintf(buffer, (size_t)size, "%02d:%02d:%02d", hour, minute, second);
}
