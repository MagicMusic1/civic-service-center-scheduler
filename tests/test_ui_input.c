#include "bank.h"
#include <stdio.h>
#include <string.h>

/*
 * tests/test_ui_input.c
 * 控制台输入辅助函数（src/ui.c）的单元测试。
 *
 * 覆盖范围：
 *   - ui_input_line：读取并裁剪一行（去掉首尾空格/制表符/回车）、空行、
 *     无结尾换行符的末行、超长行的拒绝与后续输入恢复；
 *   - ui_input_int：合法整数、带首尾空白与正号的整数（+7）、溢出
 *     （2147483648）以及带尾随字符的输入（"12x"）和非法字符串；
 *   - ui_input_range：非法/越界输入的循环重试、超长行后的恢复、正常取值、EOF；
 *   - ui_input_time：HH:MM 解析与换算为 tick（08:00 = 0 tick，1 tick = 5 秒），
 *     包括 08:00 之前的时间（换算为负 tick）、非法分钟、EOF 返回 0。
 *   ui_format_clock 的显示格式在 test_framework.c 中单独验证，不在本文件。
 *
 * 测试方法：用 freopen() 把 stdin 重定向到当前工作目录下的临时文件
 * ui_input_test_tmp.txt，按场景逐个喂入预置输入行。因此必须从可写目录运行
 * 测试（CMake/ctest 在构建目录中运行）；临时文件由 main() 在结束时删除。
 * 本文件自带一份独立的断言实现，只链接 src/ui.c，不依赖其他模块或文件。
 *
 * 单独编译命令（在仓库根目录执行）：
 *   gcc -std=c99 -Wall -Wextra -pedantic-errors -Iinclude ^
 *       tests\test_ui_input.c src\ui.c -o test_ui_input.exe
 */

/* 测试用临时输入文件名：位于测试进程的当前工作目录，由 redirect_stdin()
 * 以写模式覆盖创建，再通过 freopen 作为 stdin 重新打开；main() 结束时删除。
 * 文件内容为 ASCII 测试输入，不属于工程文件，不应提交。 */
#define TEST_INPUT_FILE "ui_input_test_tmp.txt"

/* 本测试累计的断言总数与失败数；语义与 test_support.h 中的同名计数器一致，
 * 但本文件自带实现，保持 test_ui_input 只依赖 src/ui.c。 */
static int gChecks = 0;
static int gFailures = 0;

/*
 * 函数：check
 * 用途：记录一次布尔断言并打印失败位置（与 test_support.h 的 test_check 等价）。
 * 参数：
 *   condition  - 断言结果，非 0 表示成功；
 *   expression - 断言表达式文本（CHECK 用 #expr 生成）；
 *   line       - 调用处行号（CHECK 用 __LINE__ 传入）。
 * 返回值：无。
 * 副作用：gChecks 自增；失败时 gFailures 自增并打印 "\nFAIL line <行号>: <表达式>"
 *         （开头多一个换行，便于在输入提示后单独成行）。不中止程序，
 *         同一个场景中后面的断言仍会继续执行。
 */
static void check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("\nFAIL line %d: %s\n", line, expression);
    }
}

/* 布尔断言宏：expr 求值一次并判断是否非 0，同时记录表达式原文与行号；
 * 失败只计入 gFailures，不改变测试流程。 */
#define CHECK(expr) check((expr) != 0, #expr, __LINE__)

/*
 * 函数：redirect_stdin
 * 用途：把给定文本写入临时文件，并将 stdin 重定向到该文件，用来模拟
 *       控制台逐行输入。每次调用都以 "w" 覆盖重建临时文件，所以各测试
 *       场景互不影响。
 * 参数：text - 要喂给程序的完整输入文本（ASCII，通常以换行符分行；
 *             最后一行可以不带换行符，用于验证 EOF / 末行边界）。
 * 返回值：写入并 freopen 均成功返回 1；fopen 失败时打印
 *         "Cannot create test input file." 并返回 0；freopen 失败也返回 0。
 *         返回 0 时调用方的 if 不进入，即跳过该场景的断言。
 * 副作用：创建/截断 TEST_INPUT_FILE，修改 stdin 的文件绑定，失败时输出提示；
 *         不检查 fputs/fclose 的返回值。
 */
static int redirect_stdin(const char *text)
{
    FILE *file;

    file = fopen(TEST_INPUT_FILE, "w");
    if (file == NULL) {
        printf("\nCannot create test input file.\n");
        return 0;
    }
    fputs(text, file);
    fclose(file);
    return freopen(TEST_INPUT_FILE, "r", stdin) != NULL;
}

/*
 * 函数：make_overlong_input
 * 用途：构造“超长行 + 换行 + 后续正常行”的输入文本，用来验证超长行被
 *       拒绝后不会破坏下一次读取。
 * 参数：
 *   buffer   - 输出缓冲区，由调用方提供（测试中为 char[420]）；
 *   capacity - buffer 的字节容量（含结尾 '\0'）；
 *   tail     - 追加在换行之后的后续输入文本（如 "ok\n"、"4\n"、"08:15\n"）。
 * 返回值：无。
 * 实现说明：先最多写入 300 个 'a'（同时要求 i + 1 < capacity，为结尾 '\0' 留空），
 *   形成比 ui_input_line 内部缓冲区（256 字节）更长的行；然后补 '\0'，
 *   再用 strncat 依次追加换行符和 tail，每次按剩余容量限长。调用方须保证
 *   capacity 足够容纳至少一个字符与结尾符，本函数不做额外参数校验。
 */
static void make_overlong_input(char *buffer, size_t capacity,
                                const char *tail)
{
    size_t i;

    for (i = 0; i < 300 && i + 1 < capacity; ++i) {
        buffer[i] = 'a';
    }
    buffer[i] = '\0';
    strncat(buffer, "\n", capacity - strlen(buffer) - 1);
    strncat(buffer, tail, capacity - strlen(buffer) - 1);
}

/*
 * 测试场景：行裁剪与整数解析（ui_input_line / ui_input_int）。
 * 验证规则：
 *   1. buffer 为 NULL、size 为 0 等非法参数直接返回 0，不崩溃；
 *   2. 输入行首尾的空格/制表符/回车被去掉，纯空白行变成空字符串；
 *   3. 整数可带首尾空白和正号（"+7"），但整行必须是一个合法整数：
 *      溢出 int 范围（"2147483648"）或带尾随字符（"12x"）都返回 0；
 *   4. 读取整数的失败会消费掉当前整行，下一次读取从下一行开始；
 *   5. 最后一行即使没有结尾换行符也能读出；读到 EOF 时返回 0。
 */
static void test_line_trimming_and_integers(void)
{
    char buffer[32];
    int value;

    /* 参数防御：空缓冲区、零长度必须安全地返回 0。 */
    CHECK(ui_input_line(NULL, NULL, 0) == 0);
    /* 第一组输入：带首尾空白的 hello world、纯空白行、-42、非法整数
     * abcdef、以及末尾没有换行的 lastline。 */
    if (redirect_stdin("   hello world  \n   \n  -42  \nabcdef\nlastline")) {
        /* 两侧空白被裁剪，只保留 "hello world"。 */
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "hello world") == 0);
        /* 纯空白行裁剪后是空字符串（不是 EOF，也不是错误）。 */
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "") == 0);
        /* 下一行 "  -42  " 解析为 -42。 */
        CHECK(ui_input_int("", &value) == 1);
        CHECK(value == -42);
        /* "abcdef" 不是合法整数：返回 0，并消费整行。 */
        CHECK(ui_input_int("", &value) == 0);
        /* 失败后仍能按行读取：下一行是 "lastline"（无结尾换行）。 */
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "lastline") == 0);
        /* 已到 EOF：下一次读取失败返回 0。 */
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 0);
    }

    /* 第二组输入验证整数边界：INT_MAX+1 溢出、尾随字符非法、正号合法。
     * 每行只消费一次，所以三次调用依次返回 0、0、1。 */
    if (redirect_stdin("2147483648\n 12x \n+7\n")) {
        /* 2147483648 超出 int 上界，strtol 溢出检测触发，返回 0。 */
        CHECK(ui_input_int("", &value) == 0);
        /* 裁剪后为 "12x"，尾部还有非数字字符，不是完整整数，返回 0。 */
        CHECK(ui_input_int("", &value) == 0);
        /* "+7" 整行合法，返回 1 且得到 7。 */
        CHECK(ui_input_int("", &value) == 1);
        CHECK(value == 7);
    }
}

/*
 * 测试场景：超长行处理（ui_input_line）。
 * 输入为 300 个 'a' 加换行、再接 "ok\n"；调用方缓冲区只有 8 字节。
 * 预期：第一次读取因行放不下返回 0（实现会丢弃该行剩余字符并打印提示）；
 *       第二次读取必须得到完整的下一行 "ok"，证明超长行不会让后续输入错位。
 */
static void test_overlong_lines(void)
{
    char buffer[8];
    char longInput[420];

    make_overlong_input(longInput, sizeof(longInput), "ok\n");
    if (redirect_stdin(longInput)) {
        /* 缓冲区仅 8 字节，300 字节的长行放不下，返回 0。 */
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 0);
        /* 长行已被丢弃，下一次读取恰好拿到下一行的 "ok"。 */
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "ok") == 0);
    }
}

/*
 * 测试场景：范围输入 ui_input_range（本测试的合法区间为 1..5）。
 * 验证：
 *   1. 非整数 "abc" 与越界的 0、6 都被拒绝并重试，直到合法值 3 才返回 1；
 *   2. 输入流开头是超长行、随后是 "4\n" 时，超长行被跳过，最终返回 4；
 *   3. 输入一开始就是 EOF 时返回 0，不会无限循环等待。
 */
static void test_range(void)
{
    int value;
    char longInput[420];

    /* 依次为：非整数 abc、小于下界的 0、大于上界的 6、合法值 3。 */
    if (redirect_stdin("abc\n0\n6\n3\n")) {
        CHECK(ui_input_range("", 1, 5, &value) == 1);
        CHECK(value == 3);
    }

    /* 超长行由内部 ui_input_line 拒绝（可恢复），随后读到 4。 */
    make_overlong_input(longInput, sizeof(longInput), "4\n");
    if (redirect_stdin(longInput)) {
        CHECK(ui_input_range("", 1, 5, &value) == 1);
        CHECK(value == 4);
    }

    /* 空输入（立即 EOF）：返回 0，调用方据此退出。 */
    if (redirect_stdin("")) {
        CHECK(ui_input_range("", 1, 5, &value) == 0);
    }
}

/*
 * 测试场景：时间输入 ui_input_time。
 * 验证规则：只接受 HH:MM 且小时 0..23、分钟 0..59；合法输入换算为
 *   tick = ((hour - 8) * 60 + minute) * 12（1 分钟 = 12 tick，08:00 为 0）。
 *   08:00 之前的时间换算为负数 tick，本函数不拒绝，由业务层（如 req_add）
 *   再按 REQ_ERR_TIME 校验。
 * 具体场景：
 *   1. "+08:+00"、"8:0"、"8:30"、"08:0"、"x" 等非严格格式与 "24:00" 都被拒绝；"07:30" 合法 -> -360 tick；
 *   2. "08:60" 分钟越界被拒绝；"18:00" -> 7200 tick（录入截止边界）；
 *   3. "08:05" -> 60 tick；
 *   4. 超长行被跳过，后续 "08:15" -> 180 tick；
 *   5. 直接 EOF 返回 0。
 */
static void test_time(void)
{
    int tick;
    char longInput[420];

    /* 非严格 HH:MM 的 +08:+00、8:0、8:30、08:0，以及无法解析的 x、越界的
     * 24:00 都被拒绝；07:30 = ((7 - 8) * 60 + 30) * 12 = -360 tick。 */
    if (redirect_stdin("+08:+00\n8:0\n8:30\n08:0\nx\n24:00\n07:30\n")) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == -360);
    }
    /* 分钟 60 非法被拒绝；18:00 = 10 小时 * 12 tick/分钟 * 60 分钟 = 7200 tick，
     * 正好是当天停止录入的边界时刻。 */
    if (redirect_stdin("08:60\n18:00\n")) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == 7200);
    }
    /* 08:05 距 08:00 共 5 分钟，换算为 60 tick。 */
    if (redirect_stdin("08:05\n")) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == 60);
    }

    /* 300 字符的超长行使 ui_input_line 返回 0（可恢复），随后读取 08:15 -> 180 tick。 */
    make_overlong_input(longInput, sizeof(longInput), "08:15\n");
    if (redirect_stdin(longInput)) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == 180);
    }

    /* 空输入：立即 EOF，返回 0。 */
    if (redirect_stdin("")) {
        CHECK(ui_input_time("", &tick) == 0);
    }
}

/*
 * 函数：main
 * 用途：依次运行四个测试场景（顺序不影响结果），清理 stdin 与临时文件，
 *       打印汇总并按失败数返回退出码。
 * 返回值：0 全部断言通过；1 至少一个断言失败（CTest 据此判定失败）。
 * 副作用：测试过程写/删当前目录下的 TEST_INPUT_FILE，并关闭 stdin。
 */
int main(void)
{
    test_line_trimming_and_integers();
    test_overlong_lines();
    test_range();
    test_time();

    /* 关闭已被 freopen 接管的标准输入，并删除当前目录的临时输入文件；
     * remove 的返回值不参与断言，测试结果只由断言失败数决定。 */
    fclose(stdin);
    remove(TEST_INPUT_FILE);

    printf("\nUI input tests: %d checks, %d failure(s).\n",
           gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
