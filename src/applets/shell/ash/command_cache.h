#ifndef BX_APPLETS_SHELL_ASH_COMMAND_CACHE_H
#define BX_APPLETS_SHELL_ASH_COMMAND_CACHE_H

#include <stdbool.h>

struct ash_command_cache {
    char* path;
    const char* name; /* borrows the final component of path */
    struct ash_command_cache* next;
};

const char* ash_command_cache_find(const struct ash_command_cache* cache, const char* name);
/* Take the owned PATH search result on success only. */
bool ash_command_cache_store(struct ash_command_cache** cache, char* path);
void ash_command_cache_clear(struct ash_command_cache** cache);

#endif
