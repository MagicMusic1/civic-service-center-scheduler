#include "bank.h"
#include <stdio.h>

/*
 * PLACEHOLDER FILE - OWNER: Member B.
 * These three functions only keep the framework linkable until B
 * implements window state handling. They contain no business logic
 * and must not be treated as a completed window module.
 */

void window_account_tick(void)
{
    /* TODO(B): account busy/paused/maint ticks from current window states. */
}

void window_complete_services(void)
{
    /* TODO(B): finish SERVING requests whose finishTick == nowTick. */
}

void window_menu(void)
{
    printf("\n[MODULE B - PLACEHOLDER] Window management is not implemented yet.\n");
}
