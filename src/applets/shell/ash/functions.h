#ifndef BX_APPLETS_SHELL_ASH_FUNCTIONS_H
#define BX_APPLETS_SHELL_ASH_FUNCTIONS_H

#include <stdbool.h>

#include "applets/shell/ash/syntax.h"

struct ash_ast;
struct ash_shell;

struct ash_function_body;

struct ash_function {
    char* name;
    struct ash_function_body* body;
    struct ash_function* next;
};

/* Lookup borrows a table entry. Pin its definition before running shell code. */
struct ash_function_body* ash_function_body_retain(const struct ash_function* function);
const struct ash_ast* ash_function_body_ast(const struct ash_function_body* body);
struct ash_source_location ash_function_body_location(const struct ash_function_body* body);
void ash_function_body_release(struct ash_shell* shell, struct ash_function_body* body);

const struct ash_function* ash_function_find(
    const struct ash_shell* shell,
    const char* name
);
bool ash_function_define(
    struct ash_shell* shell,
    const char* name,
    const struct ash_ast* body,
    struct ash_source_location definition_location
);
bool ash_functions_invariants(const struct ash_shell* shell);
void ash_function_unset(struct ash_shell* shell, const char* name);
void ash_functions_destroy(struct ash_shell* shell);

#endif /* BX_APPLETS_SHELL_ASH_FUNCTIONS_H */
