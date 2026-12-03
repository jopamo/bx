#ifndef BX_APPLETS_SHELL_ASH_VARIABLES_H
#define BX_APPLETS_SHELL_ASH_VARIABLES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "applets/shell/ash/variable_value.h"
#include "applets/shell/ash/syntax.h"

struct ash_shell;

enum ash_var_attribute {
    ASH_VAR_ATTR_INTEGER = 1u << 0,
    ASH_VAR_ATTR_READONLY = 1u << 1,
    ASH_VAR_ATTR_EXPORT = 1u << 2,
    ASH_VAR_ATTR_NAMEREF = 1u << 3,
    ASH_VAR_ATTR_LOCAL = 1u << 4,
    ASH_VAR_ATTR_TRACE = 1u << 5,
    ASH_VAR_ATTR_UPPERCASE = 1u << 6,
    ASH_VAR_ATTR_LOWERCASE = 1u << 7,
    ASH_VAR_ATTR_ALL = (1u << 8) - 1u,
};

struct ash_var {
    /* The containing scope owns names, values, and nodes. */
    char* name;
    size_t name_length;
    struct ash_value value;
    /* Metadata is orthogonal to the tagged value and composes as flags. */
    uint32_t attributes;
    /* Only the initial Bash BASHPID binding owns a fixed-size PID buffer. */
    bool process_id;
    /* Only OPTIND uses this byte offset into the current option word. */
    size_t option_offset;
    struct ash_var* next;
};

typedef void (*ash_var_visitor_fn)(const struct ash_var* variable, void* user_data);

bool ash_is_valid_name_span(const char* text, size_t length);
bool ash_parse_assignment(const char* text, size_t* name_length, const char** value);

const char* ash_var_get_len(
    const struct ash_shell* shell,
    const char* name,
    size_t length
);
/* Cache owner for the visible PATH, or NULL if there is no binding. */
struct ash_scope* ash_var_path_scope(struct ash_shell* shell);
/* Returned values are borrowed until the next mutation of that variable. */
const char* ash_var_get(const struct ash_shell* shell, const char* name);
const char* ash_var_get_indexed(const struct ash_shell* shell, const char* name,
                               size_t name_length, size_t index);
/* Consume captures on successful publication. */
bool ash_var_take_rematch(struct ash_shell* shell, struct ash_value* captures);
/* Binding existence includes declarations whose scalar value remains unset. */
bool ash_var_exists(const struct ash_shell* shell, const char* name);
/* Inspect the stored scalar for listings, without evaluating a dynamic name. */
const char* ash_var_stored_scalar(const struct ash_var* variable);
bool ash_var_attributes_valid(uint32_t attributes);
bool ash_var_list_invariants(const struct ash_var* variables);
bool ash_var_has_attribute(
    const struct ash_shell* shell,
    const char* name,
    enum ash_var_attribute attribute
);
bool ash_var_has_attribute_len(const struct ash_shell* shell, const char* name, size_t name_length, enum ash_var_attribute attribute);
/* Commit attributes with environment publication, before locale activation. */
bool ash_var_update_attributes(
    struct ash_shell* shell,
    const char* name,
    uint32_t set,
    uint32_t clear
);
bool ash_var_assignment_allowed(struct ash_shell* shell, const char* name, size_t name_length);
/* Diagnose a utility operand error without a language-assignment outcome. */
bool ash_var_builtin_assignment_allowed(struct ash_shell* shell, const char* name, size_t name_length);
/*
 * force_export adds the export attribute independently of shell options.
 * Every assignment setter also honors the canonical allexport option.
 * Failed environment publication retains the old binding and attributes.
 * Locale activation follows that commit and can leave a dirty locale request.
 */
bool ash_var_assign_parameter(struct ash_shell* shell, const char* name, size_t name_length, const char* value);
bool ash_var_set_with_export(
    struct ash_shell* shell,
    const char* name,
    size_t name_length,
    const char* value,
    bool force_export
);
bool ash_var_set(
    struct ash_shell* shell,
    const char* name,
    const char* value,
    bool force_export
);
/*
 * Builtin side-effect writes update the caller beneath a command-prefix
 * frame, plus the visible temporary binding when one exists.
 */
bool ash_var_assign_builtin(struct ash_shell* shell, const char* name, size_t length, const char* value);
bool ash_var_set_caller(
    struct ash_shell* shell,
    const char* name,
    const char* value,
    bool force_export
);
size_t ash_var_optind_offset(const struct ash_shell* shell);
bool ash_var_set_optind(struct ash_shell* shell, const char* value, size_t offset);
bool ash_var_declare_scalar(struct ash_shell* shell, const char* name, size_t length, const char* value, uint32_t attributes);
bool ash_var_set_local(
    struct ash_shell* shell,
    const char* name,
    const char* value,
    bool force_export
);
bool ash_var_set_temporary(
    struct ash_shell* shell,
    const char* name,
    size_t name_length,
    const char* value,
    bool force_export
);
/* Explicit export promotes a current command-prefix binding to its caller. */
bool ash_var_export(
    struct ash_shell* shell,
    const char* name,
    size_t name_length
);
bool ash_var_readonly(struct ash_shell* shell, const char* name, size_t name_length);
void ash_vars_visit_visible(
    const struct ash_shell* shell,
    ash_var_visitor_fn visitor,
    void* user_data
);
bool ash_var_publish_visible(
    struct ash_shell* shell,
    const char* name,
    size_t name_length
);
/* Take a detached binding; retain only its name until publication succeeds. */
void ash_var_defer_publication(struct ash_shell* shell, struct ash_var* variable);
bool ash_vars_publish_pending(struct ash_shell* shell);
bool ash_var_unset(struct ash_shell* shell, const char* name);
void ash_var_list_destroy(struct ash_var** variables);
bool ash_import_environment(struct ash_shell* shell);

#endif /* BX_APPLETS_SHELL_ASH_VARIABLES_H */
