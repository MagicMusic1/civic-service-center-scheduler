#ifndef TEST_SUPPORT_H
#define TEST_SUPPORT_H

#include <stdio.h>

static int gChecks = 0;
static int gFailures = 0;

static inline void test_check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("FAIL line %d: %s\n", line, expression);
    }
}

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

#define CHECK(expr) test_check((expr) != 0, #expr, __LINE__)
#define CHECK_NEAR(actual, expected) \
    test_check_near((double)(actual), (double)(expected), \
                    #actual " ~= " #expected, __LINE__)

static inline int test_finish(const char *name)
{
    printf("%s: %d checks, %d failure(s).\n", name, gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}

#endif
