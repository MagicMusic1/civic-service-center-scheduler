#ifndef TEST_SUPPORT_H
#define TEST_SUPPORT_H

/*
 * tests/test_support.h
 * 测试公共断言与计数工具（纯头文件，不单独编译）。
 *
 * 用途：
 *   - 为包含它的测试可执行文件（test_elevator.c、test_audit.c、
 *     test_window_schedule.c、test_storage.c、test_system.c）提供统一的
 *     CHECK / CHECK_NEAR 断言宏，以及打印汇总并给出退出码的 test_finish()。
 *   - 所有函数都是 static / static inline，因此每个包含本头文件的 .c 文件
 *     都会得到自己独立的计数器和函数副本，不会出现多重定义的链接错误；
 *     一个测试程序只包含本头文件一次。
 *   - 断言失败不会中止程序：只增加失败计数并打印 "FAIL line ..."，
 *     便于一次运行看到全部失败点；各测试的 main() 最后调用 test_finish()
 *     输出统计，并按失败数返回 0/1，供 CTest 判断通过与否。
 *
 * 注意："FAIL line %d: ..." 等输出文本属于测试约定，保持英文 ASCII；
 * 本文件只包含断言工具，不访问业务全局状态，也不读写任何数据文件。
 */

#include <stdio.h>

/* 当前测试程序累计执行的断言总数：每次 CHECK / CHECK_NEAR 调用都加 1，
 * 通过和失败都计入。由 test_finish() 打印，各测试用例之间不清零。 */
static int gChecks = 0;
/* 当前测试程序累计失败的断言数；只要大于 0，test_finish() 就返回 1。 */
static int gFailures = 0;

/*
 * 函数：test_check
 * 用途：记录一次布尔断言。表达式本身由宏 CHECK 求值，本函数只接收结果。
 * 参数：
 *   condition  - 断言结果，非 0 表示成功，0 表示失败；
 *   expression - 断言表达式的字符串形式（CHECK 通过 #expr 生成）；
 *   line       - 断言所在的源文件行号（CHECK 通过 __LINE__ 传入），用于定位失败点。
 * 返回值：无。
 * 副作用：gChecks 自增；condition 为 0 时 gFailures 自增，并在 stdout 打印
 *         "FAIL line <行号>: <表达式>"。失败后继续执行，不调用 abort/exit，
 *         因此同一个测试场景中后面的断言仍会运行。
 */
static inline void test_check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("FAIL line %d: %s\n", line, expression);
    }
}

/*
 * 函数：test_check_near
 * 用途：浮点近似断言，判断 |actual - expected| 是否不超过固定容差 0.0005。
 *       审计统计把分钟数保留两位小数，0.0005 的绝对容差既能吸收浮点
 *       除法/乘法带来的舍入误差，又能发现 0.01 量级的真实计算偏差，
 *       适合比较平均等待时间、利用率百分比等浮点结果。
 * 参数：
 *   actual     - 实测值（例如 audit_build_summary 算出的指标）；
 *   expected   - 期望值（可以是整数常量、浮点常量或参考公式）；
 *   expression - 断言文字描述（CHECK_NEAR 拼接为 "actual ~= expected"）；
 *   line       - 调用处行号。
 * 返回值：无。
 * 副作用：gChecks 自增；仅当差值绝对值大于 0.0005 时 gFailures 自增，并打印
 *         "FAIL line <行号>: <描述> (actual %.6f, expected %.6f)"。
 *         差值先取绝对值（diff < 0 时取反），所以 actual 与 expected 的
 *         大小次序不影响判定；相等时差值为 0，直接通过。
 */
static inline void test_check_near(double actual, double expected,
                                   const char *expression, int line)
{
    double diff = actual - expected;

    if (diff < 0.0) {
        diff = -diff;
    }
    gChecks++;
    if (diff > 0.0005) {
        gFailures++;
        printf("FAIL line %d: %s (actual %.6f, expected %.6f)\n",
               line, expression, actual, expected);
    }
}

/*
 * 宏：CHECK(expr)
 * 用途：布尔断言。把 expr 求值一次并判断是否非 0，把表达式原文记入失败信息，
 *       同时记录调用处的行号。
 * 参数：expr - 任意标量表达式（关系运算、函数调用、赋值比较等）；带副作用的
 *       表达式只会被求值一次。
 * 说明：展开为 test_check((expr) != 0, #expr, __LINE__)；断言失败只记录并
 *       继续执行，不改变测试流程。
 */
#define CHECK(expr) test_check((expr) != 0, #expr, __LINE__)
/*
 * 宏：CHECK_NEAR(actual, expected)
 * 用途：浮点近似比较，|actual - expected| <= 0.0005 视为通过。
 * 参数：actual、expected - 可转换为 double 的数值表达式（整数或浮点均可）。
 * 说明：先把两端显式转换为 double，避免整数除法截断；失败信息中的
 *       "actual ~= expected" 由字符串化拼接得到。两个实参各求值一次。
 *       用于审计统计等需要比较浮点结果的测试。
 */
#define CHECK_NEAR(actual, expected) \
    test_check_near((double)(actual), (double)(expected), \
                    #actual " ~= " #expected, __LINE__)

/*
 * 函数：test_finish
 * 用途：测试程序收尾。打印一行汇总，并把“是否有失败”转换成进程退出码。
 * 参数：name - 测试套件名称（英文 ASCII 字符串，如 "Audit tests"），
 *       仅用于汇总输出，不参与断言逻辑。
 * 返回值：gFailures == 0 时返回 0（全部通过）；否则返回 1（至少一个断言失败）。
 * 副作用：向 stdout 输出 "<name>: <断言数> checks, <失败数> failure(s)."；
 *         不重置 gChecks / gFailures，也不关闭文件或清理其它资源。
 */
static inline int test_finish(const char *name)
{
    printf("%s: %d checks, %d failure(s).\n", name, gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}

/* TEST_SUPPORT_H：与文件开头的 #ifndef 配套，结束头文件包含保护。 */
#endif
