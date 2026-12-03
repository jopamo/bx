#include <string.h>

#include "applets/shell/ash/runtime_options.h"
#include "applets/shell/ash/shell_context.h"

/* Both set -o and shopt -o operate on the live shell. POSIX mode is a
 * policy transition, not a second copy of the flag in shell->options. */
enum ash_shell_option_result ash_runtime_option_set(struct ash_shell* shell, const char* name, bool enabled) {
    if (!ash_shell_policy_is_bash(&shell->policy) || strcmp(name, "posix") != 0)
        return ash_shell_option_apply_name(&shell->options, name, enabled, shell->policy.personality, ASH_SHELL_OPTION_USE_SET_NAME);
    if (enabled == ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX))
        return ASH_SHELL_OPTION_APPLIED;

    if (enabled) {
        shell->policy.flags |= ASH_SHELL_POLICY_POSIX;
        shell->shopt.enabled |= ASH_SHOPT_EXPAND_ALIASES | ASH_SHOPT_INHERIT_ERREXIT;
    }
    else {
        shell->policy.flags &= ~ASH_SHELL_POLICY_POSIX;
        /* Bash resets alias expansion to its interactive default, but
         * leaves inherit_errexit at its current setting. */
        if (ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_INTERACTIVE))
            shell->shopt.enabled |= ASH_SHOPT_EXPAND_ALIASES;
        else
            shell->shopt.enabled &= ~ASH_SHOPT_EXPAND_ALIASES;
    }
    return ASH_SHELL_OPTION_APPLIED;
}

bool ash_runtime_options_visit(const struct ash_shell* shell, bool (*visit)(const char*, bool, void*), void* context) {
    return ash_shell_options_visit_set_names(shell->options, shell->policy.personality, visit, context) &&
           (!ash_shell_policy_is_bash(&shell->policy) || visit("posix", ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX), context));
}
