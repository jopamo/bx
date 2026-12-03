#ifndef BX_APPLETS_SHELL_ASH_SHOPT_H
#define BX_APPLETS_SHELL_ASH_SHOPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "applets/shell/ash/shell_policy.h"

enum ash_shopt_option {
    ASH_SHOPT_EXTGLOB = 1u << 0,
    ASH_SHOPT_INHERIT_ERREXIT = 1u << 1,
    ASH_SHOPT_EXPAND_ALIASES = 1u << 2,
    ASH_SHOPT_DOTGLOB = 1u << 3,
    ASH_SHOPT_GLOBSKIPDOTS = 1u << 4,
    ASH_SHOPT_NULLGLOB = 1u << 5,
    ASH_SHOPT_NOCASEGLOB = 1u << 6,
    ASH_SHOPT_FAILGLOB = 1u << 7,
    ASH_SHOPT_EXECFAIL = 1u << 8,
    ASH_SHOPT_ALL = ASH_SHOPT_EXTGLOB | ASH_SHOPT_INHERIT_ERREXIT | ASH_SHOPT_EXPAND_ALIASES | ASH_SHOPT_DOTGLOB | ASH_SHOPT_GLOBSKIPDOTS | ASH_SHOPT_NULLGLOB | ASH_SHOPT_NOCASEGLOB |
        ASH_SHOPT_FAILGLOB | ASH_SHOPT_EXECFAIL,
};

enum ash_shopt_result {
    ASH_SHOPT_UNKNOWN = 0,
    ASH_SHOPT_UNAVAILABLE,
    ASH_SHOPT_APPLIED,
};

struct ash_shopt_state {
    uint32_t enabled;
};

bool ash_shopt_state_valid(const struct ash_shopt_state* state);
bool ash_shopt_state_valid_for_personality(
    const struct ash_shopt_state* state,
    enum ash_shell_personality personality
);
enum ash_shopt_option ash_shopt_resolve(const char* name);
enum ash_shopt_option ash_shopt_implemented_at(size_t index);
const char* ash_shopt_name(enum ash_shopt_option option);
enum ash_shopt_result ash_shopt_apply(
    struct ash_shopt_state* state,
    enum ash_shopt_option option,
    bool enabled,
    enum ash_shell_personality personality
);
bool ash_shopt_enabled(
    const struct ash_shopt_state* state,
    enum ash_shopt_option option
);

#endif /* BX_APPLETS_SHELL_ASH_SHOPT_H */
