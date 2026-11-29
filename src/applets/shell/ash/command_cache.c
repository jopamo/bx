#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "applets/shell/ash/command_cache.h"

const char* ash_command_cache_find(const struct ash_command_cache* cache, const char* name) {
    for (; cache != NULL; cache = cache->next) {
        if (strcmp(cache->name, name) == 0)
            return cache->path;
    }
    return NULL;
}

bool ash_command_cache_store(struct ash_command_cache** cache, char* path) {
    const char* slash = strrchr(path, '/');
    assert(slash != NULL && slash[1] != '\0');
    const char* name = slash + 1;
    struct ash_command_cache* entry = *cache;
    while (entry != NULL && strcmp(entry->name, name) != 0)
        entry = entry->next;
    if (entry == NULL) {
        entry = malloc(sizeof(*entry));
        if (entry == NULL)
            return false;
        entry->next = *cache;
        *cache = entry;
    }
    else {
        free(entry->path);
    }
    entry->path = path;
    entry->name = name;
    return true;
}

void ash_command_cache_clear(struct ash_command_cache** cache) {
    while (*cache != NULL) {
        struct ash_command_cache* entry = *cache;
        *cache = entry->next;
        free(entry->path);
        free(entry);
    }
}
