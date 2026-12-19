#include "bank.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>

#define UI_LINE_SIZE 256

static void ui_clear_input_line(void)
{
    int ch;

    while ((ch = getchar()) != '\n' && ch != EOF) {
        /* discard the rest of an overlong line */
    }
}

static int ui_is_trim_char(char ch)
{
    return (ch == ' ' || ch == '\t' || ch == '\r') ? 1 : 0;
}

/* Print a prompt and read one trimmed line from standard input.
 * Return 1 on success; return 0 on EOF/read error or when the line
 * does not fit into the caller's buffer (the rest is discarded). */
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

    length = strlen(buffer);
    if (length > 0 && buffer[length - 1] == '\n') {
        buffer[length - 1] = '\0';
    } else if (!feof(stdin)) {
        ui_clear_input_line();
        printf("Input is too long.\n");
        return 0;
    }

    /* Trim surrounding blanks so that pasted/typed spaces do not turn a
     * valid number or menu choice into a rejected line. */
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

/* Read one whole integer from the current line.
 * Return 1 on success; return 0 on EOF or malformed input (one message
 * is printed for malformed input). */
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

/* Keep asking until an integer in [low, high] is read.
 * Return 1 on success; return 0 only on EOF. */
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

/* Keep asking until a legal HH:MM (00:00..23:59) is read.
 * Convert it to a tick with 08:00 = 0; earlier times become negative
 * ticks and are rejected later by the business validation.
 * Return 1 on success; return 0 only on EOF. */
int ui_input_time(const char *prompt, int *tickOut)
{
    char line[UI_LINE_SIZE];
    char tail[2];
    int hour;
    int minute;
    int fields;

    for (;;) {
        if (!ui_input_line(prompt, line, (int)sizeof(line))) {
            /* An overlong line is recoverable; EOF/read errors are not. */
            if (feof(stdin) || ferror(stdin)) {
                return 0;
            }
            continue;
        }
        fields = sscanf(line, "%d:%d%1s", &hour, &minute, tail);
        if (fields != 2) {
            printf("Invalid time. Use HH:MM.\n");
            continue;
        }
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
            printf("Invalid time. Use 00:00 to 23:59.\n");
            continue;
        }
        if (tickOut != NULL) {
            /* Convert wall-clock time to 5-second ticks (08:00 = 0). */
            *tickOut = ((hour - 8) * 60 + minute) * TICKS_PER_MINUTE;
        }
        return 1;
    }
}

/* Format a tick as HH:MM:SS where 08:00 = 0 tick and 1 tick = 5 s. */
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
