#include "bank.h"
#include <stdio.h>

#define MAIN_CLOCK_BUFFER 16

static void main_print_header(void)
{
    printf("\n=== Civic Service Center Scheduler ===\n");
    printf("A: requests and time | B: windows and audit | C: elevator and data\n");
}

static void main_print_menu(void)
{
    char clockText[MAIN_CLOCK_BUFFER];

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

int main(int argc, char *argv[])
{
    int choice;
    int loadResult;

    if (argc > 0 && argv != 0 && argv[0] != 0) {
        storage_set_program_path(argv[0]);
    }
    state_reset();
    loadResult = storage_load();
    if (loadResult < 0) {
        printf("Failed to load data snapshots. Startup aborted.\n");
        return 1;
    }

    main_print_header();
    if (loadResult == 1) {
        printf("No snapshots found: a new business day has started.\n");
    } else {
        printf("Snapshots loaded.\n");
    }

    for (;;) {
        main_print_menu();
        if (!ui_input_range("Choose: ", 0, 6, &choice)) {
            printf("\nInput closed.\n");
            break;
        }
        switch (choice) {
        case 0:
            return 0;
        case 1:
            req_menu();
            break;
        case 2:
            sim_menu();
            break;
        case 3:
            window_menu();
            break;
        case 4:
            audit_menu();
            break;
        case 5:
            elevator_menu();
            break;
        case 6:
            storage_menu();
            break;
        default:
            break;
        }
    }
    return 0;
}
