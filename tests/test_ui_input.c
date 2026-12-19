#include "bank.h"
#include <stdio.h>
#include <string.h>

/*
 * Unit tests for the console input helpers in src/ui.c.
 *
 * The tests redirect stdin with freopen() to a temporary file created
 * in the current directory. Run this test from a writable directory:
 *
 *   gcc -std=c99 -Wall -Wextra -pedantic-errors -Iinclude ^
 *       tests\test_ui_input.c src\ui.c -o test_ui_input.exe
 */

#define TEST_INPUT_FILE "ui_input_test_tmp.txt"

static int gChecks = 0;
static int gFailures = 0;

static void check(int condition, const char *expression, int line)
{
    gChecks++;
    if (!condition) {
        gFailures++;
        printf("\nFAIL line %d: %s\n", line, expression);
    }
}

#define CHECK(expr) check((expr) != 0, #expr, __LINE__)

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

static void test_line_trimming_and_integers(void)
{
    char buffer[32];
    int value;

    CHECK(ui_input_line(NULL, NULL, 0) == 0);
    if (redirect_stdin("   hello world  \n   \n  -42  \nabcdef\nlastline")) {
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "hello world") == 0);
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "") == 0);
        CHECK(ui_input_int("", &value) == 1);
        CHECK(value == -42);
        CHECK(ui_input_int("", &value) == 0);
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "lastline") == 0);
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 0);
    }

    if (redirect_stdin("2147483648\n 12x \n+7\n")) {
        CHECK(ui_input_int("", &value) == 0);
        CHECK(ui_input_int("", &value) == 0);
        CHECK(ui_input_int("", &value) == 1);
        CHECK(value == 7);
    }
}

static void test_overlong_lines(void)
{
    char buffer[8];
    char longInput[420];

    make_overlong_input(longInput, sizeof(longInput), "ok\n");
    if (redirect_stdin(longInput)) {
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 0);
        CHECK(ui_input_line("", buffer, (int)sizeof(buffer)) == 1);
        CHECK(strcmp(buffer, "ok") == 0);
    }
}

static void test_range(void)
{
    int value;
    char longInput[420];

    if (redirect_stdin("abc\n0\n6\n3\n")) {
        CHECK(ui_input_range("", 1, 5, &value) == 1);
        CHECK(value == 3);
    }

    make_overlong_input(longInput, sizeof(longInput), "4\n");
    if (redirect_stdin(longInput)) {
        CHECK(ui_input_range("", 1, 5, &value) == 1);
        CHECK(value == 4);
    }

    if (redirect_stdin("")) {
        CHECK(ui_input_range("", 1, 5, &value) == 0);
    }
}

static void test_time(void)
{
    int tick;
    char longInput[420];

    if (redirect_stdin("x\n24:00\n07:30\n")) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == -360);
    }
    if (redirect_stdin("08:60\n18:00\n")) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == 7200);
    }
    if (redirect_stdin("08:05\n")) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == 60);
    }

    make_overlong_input(longInput, sizeof(longInput), "08:15\n");
    if (redirect_stdin(longInput)) {
        CHECK(ui_input_time("", &tick) == 1);
        CHECK(tick == 180);
    }

    if (redirect_stdin("")) {
        CHECK(ui_input_time("", &tick) == 0);
    }
}

int main(void)
{
    test_line_trimming_and_integers();
    test_overlong_lines();
    test_range();
    test_time();

    fclose(stdin);
    remove(TEST_INPUT_FILE);

    printf("\nUI input tests: %d checks, %d failure(s).\n",
           gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
