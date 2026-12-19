#include "bank.h"
#include <stdio.h>

/*
 * PLACEHOLDER FILE - OWNER: Member C.
 * These functions keep the framework linkable. There is no snapshot
 * or log file support yet; C replaces this file with the real
 * storage_load/storage_save/storage_menu/log_event implementation.
 */

void log_event(const char *fmt, ...)
{
    (void)fmt;
    /* TODO(C): append "[HH:MM:SS] message" to data/run.log. */
}

int storage_load(void)
{
    /* Framework placeholder: behave like a first start with no files.
     * The real loader must reject partial or corrupt snapshot pairs. */
    state_reset();
    return 1;
}

int storage_save(void)
{
    /* No snapshot writer exists in the placeholder. Returning -1 makes
     * callers report the failure instead of pretending a save worked. */
    return -1;
}

void storage_menu(void)
{
    printf("\n[MODULE C - PLACEHOLDER] Data management is not implemented yet.\n");
}
