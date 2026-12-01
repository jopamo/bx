#ifndef BX_APPLETS_SHELL_ASH_DIAGNOSTIC_H
#define BX_APPLETS_SHELL_ASH_DIAGNOSTIC_H

#include <stdbool.h>
#include <stddef.h>

#include "applets/shell/ash/syntax.h"

struct ash_shell;

/*
 * Runtime diagnostics derive context from the active execution location.
 * Parse callers must pass their error location before parser/input withdrawal.
 */
void ash_diag(const struct ash_shell* shell, const char* format, ...)
    __attribute__((format(printf, 2, 3)));
void ash_diag_expansion(const struct ash_shell* shell, const char* format, ...)
    __attribute__((format(printf, 2, 3)));
void ash_diag_unbound_parameter(const struct ash_shell* shell, const char* name, size_t length);
void ash_diag_parameter_error(const struct ash_shell* shell, const char* name, size_t length, const char* message);
void ash_diag_unmatched_backquote(const struct ash_shell* shell, const struct ash_word* word, size_t tail);
void ash_diag_parse(
    const struct ash_shell* shell,
    struct ash_source_location location,
    const char* format,
    ...
) __attribute__((format(printf, 3, 4)));
void ash_diag_unexpected_operator(const struct ash_shell* shell, struct ash_source_location location, const char* token, struct ash_source_location origin, const char* input, size_t length);
bool ash_diag_oom(const struct ash_shell* shell);
void ash_exec_error(
    const struct ash_shell* shell,
    const char* subject,
    int error
);
void ash_exec_not_found(const struct ash_shell* shell, const char* command, bool via_exec_builtin);

#endif /* BX_APPLETS_SHELL_ASH_DIAGNOSTIC_H */
