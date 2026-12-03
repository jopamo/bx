#ifndef BX_APPLETS_SHELL_ASH_RUNTIME_OPTIONS_H
#define BX_APPLETS_SHELL_ASH_RUNTIME_OPTIONS_H

#include "applets/shell/ash/shell_options.h"

struct ash_shell;

enum ash_shell_option_result ash_runtime_option_set(struct ash_shell* shell, const char* name, bool enabled);
bool ash_runtime_options_visit(const struct ash_shell* shell, bool (*visit)(const char*, bool, void*), void* context);

#endif /* BX_APPLETS_SHELL_ASH_RUNTIME_OPTIONS_H */
