#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "applets/shell/ash/command_cache.h"
#include "applets/shell/ash/control.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/input.h"
#include "applets/shell/ash/locale_state.h"
#include "applets/shell/ash/scope.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/variables.h"
#include "lib/child_runner.h"
#include "lib/path_ops.h"

extern char** environ;

static bool ash_vars_oom(const struct ash_shell* shell) {
    return ash_diag_oom(shell);
}

static void ash_vars_error(
    const struct ash_shell* shell,
    const char* subject,
    int error
) {
    ash_exec_error(shell, subject, error);
}

static char* ash_vars_duplicate(
    const struct ash_shell* shell,
    const char* text,
    size_t length
) {
    if (length == SIZE_MAX) {
        ash_vars_oom(shell);
        return NULL;
    }
    char* copy = malloc(length + 1u);
    if (copy == NULL) {
        ash_vars_oom(shell);
        return NULL;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

bool ash_is_valid_name_span(const char* text, size_t length) {
    if (length == 0u || !ash_is_name_start((unsigned char)text[0])) {
        return false;
    }
    for (size_t i = 1u; i < length; i++) {
        if (!ash_is_name_char((unsigned char)text[i])) {
            return false;
        }
    }
    return true;
}

bool ash_parse_assignment(
    const char* text,
    size_t* name_length,
    const char** value
) {
    const char* equals = strchr(text, '=');
    if (equals == NULL || equals == text) {
        return false;
    }
    size_t length = (size_t)(equals - text);
    if (!ash_is_valid_name_span(text, length)) {
        return false;
    }
    *name_length = length;
    *value = equals + 1;
    return true;
}

static struct ash_var* ash_var_find_len(
    struct ash_shell* shell,
    const char* name,
    size_t length,
    struct ash_scope** owner
) {
    return ash_scope_lookup_variable_mut(
            shell,
            name,
            length,
            ASH_SCOPE_LOOKUP_VISIBLE,
            owner
        );
}

struct ash_scope* ash_var_path_scope(struct ash_shell* shell) {
    struct ash_scope* owner;
    (void)ash_var_find_len(shell, "PATH", 4u, &owner);
    return owner;
}

static void ash_var_forget_paths(struct ash_scope* owner, const char* name, size_t length) {
    if (length == 4u && memcmp(name, "PATH", 4u) == 0)
        ash_command_cache_clear(&owner->command_cache);
}

static const struct ash_var* ash_var_find_len_const(
    const struct ash_shell* shell,
    const char* name,
    size_t length
) {
    struct ash_scope_binding binding;
    if (ash_scope_lookup(
            shell,
            name,
            length,
            ASH_SCOPE_LOOKUP_VISIBLE,
            false,
            &binding
        ) != ASH_SCOPE_LOOKUP_FOUND) {
        return NULL;
    }
    return binding.variable;
}

enum { ASH_PID_TEXT_SIZE = sizeof(pid_t) * CHAR_BIT + 1u };

static void ash_var_refresh_pid(const struct ash_var* var) {
    if (var->process_id)
        snprintf(var->value.data.scalar, ASH_PID_TEXT_SIZE, "%" PRIdMAX, (intmax_t)getpid());
}

const char* ash_var_stored_scalar(const struct ash_var* var) {
    const char* text = ash_value_get_scalar(&var->value);
    return var->process_id && text[0] == '\0' ? NULL : text;
}

const char* ash_var_get_len(
    const struct ash_shell* shell,
    const char* name,
    size_t length
) {
    return ash_var_get_indexed(shell, name, length, 0u);
}

const char* ash_var_get(const struct ash_shell* shell, const char* name) {
    return ash_var_get_len(shell, name, strlen(name));
}

const char* ash_var_get_indexed(const struct ash_shell* shell, const char* name,
                               size_t length, size_t index) {
    struct ash_scope_binding binding;
    if (ash_scope_lookup(shell, name, length, ASH_SCOPE_LOOKUP_VISIBLE, true, &binding) != ASH_SCOPE_LOOKUP_FOUND)
        return NULL;
    const struct ash_value* value = &binding.variable->value;
    if (value->kind == ASH_VALUE_INDEXED_ARRAY)
        return ash_value_indexed_get(value, index);
    if (index != 0u)
        return NULL;
    ash_var_refresh_pid(binding.variable);
    return ash_value_get_scalar(value);
}

bool ash_var_exists(const struct ash_shell* shell, const char* name) {
    return ash_var_find_len_const(shell, name, strlen(name)) != NULL;
}

bool ash_var_attributes_valid(uint32_t attributes) {
    return (attributes & ~ASH_VAR_ATTR_ALL) == 0u &&
        (attributes & (ASH_VAR_ATTR_UPPERCASE | ASH_VAR_ATTR_LOWERCASE)) !=
            (ASH_VAR_ATTR_UPPERCASE | ASH_VAR_ATTR_LOWERCASE);
}

bool ash_var_list_invariants(const struct ash_var* variables) {
    const struct ash_var* slow = variables;
    const struct ash_var* fast = variables;
    while (fast != NULL && fast->next != NULL) {
        slow = slow->next;
        fast = fast->next->next;
        if (slow == fast) {
            return false;
        }
    }

    for (const struct ash_var* variable = variables;
         variable != NULL;
         variable = variable->next) {
        if (variable->name == NULL || strlen(variable->name) != variable->name_length || !ash_is_valid_name_span(variable->name, variable->name_length) ||
            !ash_var_attributes_valid(variable->attributes) || (variable->process_id && (strcmp(variable->name, "BASHPID") != 0 || ash_value_get_scalar(&variable->value) == NULL)) ||
            (variable->option_offset != 0u && strcmp(variable->name, "OPTIND") != 0) || !ash_value_invariants(&variable->value)) {
            return false;
        }
    }
    for (const struct ash_var* variable = variables;
         variable != NULL;
         variable = variable->next) {
        for (const struct ash_var* duplicate = variable->next;
             duplicate != NULL;
             duplicate = duplicate->next) {
            if (variable->name_length == duplicate->name_length &&
                memcmp(
                    variable->name,
                    duplicate->name,
                    variable->name_length
                ) == 0) {
                return false;
            }
        }
    }
    return true;
}

bool ash_var_has_attribute(
    const struct ash_shell* shell,
    const char* name,
    enum ash_var_attribute attribute
) {
    return ash_var_has_attribute_len(shell, name, strlen(name), attribute);
}

bool ash_var_has_attribute_len(const struct ash_shell* shell, const char* name, size_t name_length, enum ash_var_attribute attribute) {
    const struct ash_var* var = ash_var_find_len_const(shell, name, name_length);
    return var != NULL && ((var->attributes & (uint32_t)attribute) != 0u);
}

static bool ash_vars_refresh_locale(struct ash_shell* shell) {
    int error = ash_locale_refresh(shell);
    if (error == 0) {
        return true;
    }
    ash_vars_error(shell, "locale", error);
    return false;
}

static bool ash_var_publish_environment(struct ash_shell* shell, const char* name, size_t name_length) {
    if (shell->locale_scope != NULL && ash_locale_variable(name, name_length)) {
        shell->locale_scope->dirty = true;
    }
    const struct ash_var* var = ash_var_find_len_const(
        shell,
        name,
        name_length
    );
    const char* scalar = var != NULL ? ash_var_stored_scalar(var) : NULL;
    if (var == NULL ||
        (var->attributes & ASH_VAR_ATTR_EXPORT) == 0u ||
        scalar == NULL) {
        /*
         * Setters may receive a name span from "name=value"; prefer the
         * frame-owned NUL-terminated name whenever a binding remains.
         */
        (void)unsetenv(var != NULL ? var->name : name);
        return true;
    }
    if (setenv(var->name, scalar, 1) != 0) {
        if (errno == ENOMEM) {
            return ash_vars_oom(shell);
        }
        ash_vars_error(shell, var->name, errno);
        return false;
    }
    return true;
}

bool ash_var_publish_visible(struct ash_shell* shell, const char* name, size_t name_length) {
    return ash_var_publish_environment(shell, name, name_length) && ash_vars_refresh_locale(shell);
}

void ash_var_defer_publication(struct ash_shell* shell, struct ash_var* variable) {
    assert(variable->next == NULL);
    for (const struct ash_var* pending = shell->pending_exports; pending != NULL; pending = pending->next) {
        if (pending->name_length == variable->name_length && memcmp(pending->name, variable->name, variable->name_length) == 0) {
            ash_var_list_destroy(&variable);
            return;
        }
    }
    ash_value_destroy(&variable->value);
    variable->process_id = false;
    variable->attributes = 0u;
    variable->next = shell->pending_exports;
    shell->pending_exports = variable;
    assert(ash_var_list_invariants(shell->pending_exports));
}

bool ash_vars_publish_pending(struct ash_shell* shell) {
    while (shell->pending_exports != NULL) {
        struct ash_var* pending = shell->pending_exports;
        if (!ash_var_publish_visible(shell, pending->name, pending->name_length)) {
            return false;
        }
        shell->pending_exports = pending->next;
        pending->next = NULL;
        ash_var_list_destroy(&pending);
    }
    return true;
}

static struct ash_var* ash_var_find_in_scope(
    struct ash_scope* scope,
    const char* name,
    size_t name_length
) {
    for (struct ash_var* var = scope != NULL ? scope->variables : NULL;
         var != NULL;
         var = var->next) {
        if (var->name_length == name_length &&
            memcmp(var->name, name, name_length) == 0) {
            return var;
        }
    }
    return NULL;
}

enum ash_var_write_kind { ASH_WRITE_BUILTIN, ASH_WRITE_ASSIGNMENT, ASH_WRITE_PARAMETER };

static bool ash_var_readonly_error(struct ash_shell* shell, const struct ash_var* var, enum ash_var_write_kind kind) {
    ash_diag(shell, "%s: readonly variable", var->name);
    errno = EPERM;
    if (kind != ASH_WRITE_BUILTIN) {
        if (shell->forked_execution || ash_shell_policy_noninteractive_posix(&shell->policy, false)) {
            shell->should_exit = true;
            bool usage = kind == ASH_WRITE_PARAMETER && shell->input_stack != NULL && shell->input_stack->subshell_body && ash_shell_policy_is_bash(&shell->policy) &&
                         !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX) && !ash_shell_diagnostic_errexit(shell);
            shell->requested_exit_status = usage ? 2 : 1;
        }
        else {
            ash_control_discard_unit(shell, 1);
        }
    }
    return false;
}

static bool ash_var_writable(struct ash_shell* shell, const struct ash_var* var, enum ash_var_write_kind kind) {
    return var == NULL || (var->attributes & ASH_VAR_ATTR_READONLY) == 0u || ash_var_readonly_error(shell, var, kind);
}

bool ash_var_assignment_allowed(struct ash_shell* shell, const char* name, size_t name_length) {
    return ash_var_writable(shell, ash_var_find_len_const(shell, name, name_length), ASH_WRITE_ASSIGNMENT);
}

bool ash_var_builtin_assignment_allowed(struct ash_shell* shell, const char* name, size_t name_length) {
    return ash_var_writable(shell, ash_var_find_len_const(shell, name, name_length), ASH_WRITE_BUILTIN);
}

static bool ash_var_create_in_scope(struct ash_shell* shell, struct ash_scope* scope, const char* name, size_t name_length, const char* value, uint32_t attributes) {
    if (scope == NULL) {
        errno = EINVAL;
        return false;
    }
    struct ash_var* var = malloc(sizeof(*var));
    if (var == NULL) {
        return ash_vars_oom(shell);
    }
    *var = (struct ash_var){0};
    var->name = ash_vars_duplicate(shell, name, name_length);
    var->name_length = name_length;
    if (var->name == NULL || !ash_value_init_scalar(&var->value, value)) {
        free(var->name);
        ash_value_destroy(&var->value);
        free(var);
        return ash_vars_oom(shell);
    }
    var->attributes = attributes;
    var->next = scope->variables;
    scope->variables = var;
    assert(ash_var_list_invariants(scope->variables));
    if (!ash_var_publish_environment(shell, name, name_length)) {
        scope->variables = var->next;
        free(var->name);
        ash_value_destroy(&var->value);
        free(var);
        return false;
    }
    return ash_vars_refresh_locale(shell);
}

static bool ash_var_change_attributes(struct ash_shell* shell, struct ash_var* var, uint32_t set, uint32_t clear);

static bool ash_var_store(struct ash_shell* shell,
                          struct ash_scope* scope,
                          struct ash_var* var,
                          enum ash_var_write_kind kind,
                          const char* name,
                          size_t name_length,
                          const char* value,
                          uint32_t attributes,
                          bool force_export) {
    if (scope == NULL) {
        errno = EINVAL;
        return false;
    }
    if (!ash_var_writable(shell, var, kind)) {
        return false;
    }
    /*
     * This is the sole assignment-to-export policy point. Once allexport is
     * active, every shell assignment acquires the persistent export
     * attribute; clearing allexport affects later assignments only.
     */
    if (force_export ||
        (shell->options & ASH_SHELL_OPTION_ALLEXPORT) != 0u) {
        attributes |= ASH_VAR_ATTR_EXPORT;
    }
    if (var == NULL) {
        return ash_var_create_in_scope(shell, scope, name, name_length, value, attributes);
    }
    if (var->process_id) {
        /* Assignment is a no-op on this binding, not on a prefix shadow
         * or a fresh scalar created after unset. Attribute writes still apply. */
        return attributes == 0u || ash_var_change_attributes(shell, var, attributes, 0u);
    }
    struct ash_value candidate;
    if (!ash_value_init_scalar(&candidate, value)) {
        return ash_vars_oom(shell);
    }
    struct ash_value previous = var->value;
    uint32_t previous_attributes = var->attributes;
    var->value = candidate;
    var->attributes |= attributes;
    if (!ash_var_publish_environment(shell, name, name_length)) {
        var->value = previous;
        var->attributes = previous_attributes;
        ash_value_destroy(&candidate);
        return false;
    }
    ash_value_destroy(&previous);
    ash_var_forget_paths(scope, var->name, var->name_length);
    var->option_offset = 0u;
    assert(ash_var_list_invariants(scope->variables));
    return ash_vars_refresh_locale(shell);
}

static bool ash_var_set_in_scope(struct ash_shell* shell, struct ash_scope* scope, const char* name, size_t name_length, const char* value, uint32_t attributes, bool force_export) {
    if (scope != NULL && !ash_var_assignment_allowed(shell, name, name_length))
        return false;
    return ash_var_store(shell, scope, ash_var_find_in_scope(scope, name, name_length), ASH_WRITE_ASSIGNMENT, name, name_length, value, attributes, force_export);
}

bool ash_var_take_rematch(struct ash_shell* shell, struct ash_value* captures) {
    static const char name[] = "BASH_REMATCH";
    const size_t length = sizeof(name) - 1u;
    struct ash_scope* global = ash_scope_global(shell);
    struct ash_var* var = ash_var_find_in_scope(global, name, length);
    if (!ash_var_writable(shell, var, ASH_WRITE_BUILTIN))
        return false;
    if (var == NULL) {
        if (!ash_var_create_in_scope(shell, global, name, length, NULL, 0u))
            return false;
        var = ash_var_find_in_scope(global, name, length);
    }
    struct ash_value previous = var->value;
    var->value = *captures;
    if (!ash_var_publish_environment(shell, name, length)) {
        var->value = previous;
        return false;
    }
    *captures = (struct ash_value){0};
    ash_value_destroy(&previous);
    return true;
}

static bool ash_var_assign_visible(struct ash_shell* shell, const char* name, size_t name_length, const char* value, bool force_export, enum ash_var_write_kind kind) {
    struct ash_scope* owner = NULL;
    struct ash_var* var = ash_var_find_len(shell, name, name_length, &owner);
    return ash_var_store(shell, owner != NULL ? owner : ash_scope_global(shell), var, kind, name, name_length, value, 0u, force_export);
}

bool ash_var_assign_parameter(struct ash_shell* shell, const char* name, size_t name_length, const char* value) {
    return ash_var_assign_visible(shell, name, name_length, value, false, ASH_WRITE_PARAMETER);
}

bool ash_var_set_with_export(
    struct ash_shell* shell,
    const char* name,
    size_t name_length,
    const char* value,
    bool force_export
) {
    return ash_var_assign_visible(shell, name, name_length, value, force_export, ASH_WRITE_ASSIGNMENT);
}

bool ash_var_set(
    struct ash_shell* shell,
    const char* name,
    const char* value,
    bool force_export
) {
    return ash_var_set_with_export(
        shell,
        name,
        strlen(name),
        value,
        force_export
    );
}

/* An omitted initializer is not an empty-string assignment: keep an
 * existing binding, or shadow the outer value with an unset scalar. */
bool ash_var_declare_scalar(struct ash_shell* shell, const char* name, size_t length, const char* value, uint32_t attributes) {
    struct ash_scope* owner = NULL;
    struct ash_var* visible = ash_var_find_len(shell, name, length, &owner);
    struct ash_scope* target = ash_scope_current_function(shell);
    if (target == NULL)
        target = owner != NULL ? owner : ash_scope_global(shell);
    else {
        attributes |= ASH_VAR_ATTR_LOCAL;
        if (owner != NULL && owner->kind == ASH_SCOPE_GLOBAL && !ash_var_writable(shell, visible, ASH_WRITE_BUILTIN))
            return false;
        if (visible != NULL) {
            attributes |= visible->attributes & ASH_VAR_ATTR_EXPORT;
            if (owner->kind == ASH_SCOPE_TEMPORARY_ASSIGNMENT && value == NULL)
                value = ash_var_stored_scalar(visible);
        }
    }
    struct ash_var* binding = ash_var_find_in_scope(target, name, length);
    if (value != NULL || (binding == NULL && target->kind == ASH_SCOPE_GLOBAL))
        return ash_var_store(shell, target, binding, ASH_WRITE_BUILTIN, name, length, value, attributes, false);
    if (binding == NULL)
        return ash_var_create_in_scope(shell, target, name, length, NULL, attributes);
    return (attributes & ~binding->attributes) == 0u || ash_var_change_attributes(shell, binding, attributes, 0u);
}

bool ash_var_set_local(
    struct ash_shell* shell,
    const char* name,
    const char* value,
    bool force_export
) {
    return ash_var_set_in_scope(
        shell,
        ash_scope_current_function(shell),
        name,
        strlen(name),
        value,
        ASH_VAR_ATTR_LOCAL,
        force_export
    );
}

static bool ash_var_set_caller_with_offset(struct ash_shell* shell, const char* name, size_t name_length, const char* value, bool force_export, size_t offset, enum ash_var_write_kind kind) {
    struct ash_scope* current = ash_scope_current(shell);
    bool temporary = current != NULL && current->kind == ASH_SCOPE_TEMPORARY_ASSIGNMENT;
    struct ash_scope* owner = NULL;
    struct ash_var* var = ash_scope_lookup_variable_mut(shell, name, name_length, temporary ? ASH_SCOPE_LOOKUP_OUTER : ASH_SCOPE_LOOKUP_VISIBLE, &owner);
    if (owner == NULL) {
        owner = ash_scope_global(shell);
    }
    struct ash_var* prefix = temporary ? ash_var_find_in_scope(current, name, name_length) : NULL;
    if (!ash_var_writable(shell, prefix, kind) || !ash_var_store(shell, owner, var, kind, name, name_length, value, 0u, force_export)) {
        return false;
    }
    if (offset != 0u)
        ash_var_find_in_scope(owner, name, name_length)->option_offset = offset;
    if (prefix == NULL)
        return true;
    if (!ash_var_store(shell, current, prefix, kind, name, name_length, value, 0u, force_export))
        return false;
    prefix->option_offset = offset;
    return true;
}

bool ash_var_assign_builtin(struct ash_shell* shell, const char* name, size_t length, const char* value) {
    return ash_var_set_caller_with_offset(shell, name, length, value, false, 0u, ASH_WRITE_BUILTIN);
}

bool ash_var_set_caller(struct ash_shell* shell, const char* name, const char* value, bool force_export) {
    return ash_var_set_caller_with_offset(shell, name, strlen(name), value, force_export, 0u, ASH_WRITE_ASSIGNMENT);
}

size_t ash_var_optind_offset(const struct ash_shell* shell) {
    const struct ash_var* var = ash_var_find_len_const(shell, "OPTIND", 6u);
    return var != NULL ? var->option_offset : 0u;
}

bool ash_var_set_optind(struct ash_shell* shell, const char* value, size_t offset) {
    return ash_var_set_caller_with_offset(shell, "OPTIND", 6u, value, false, offset, ASH_WRITE_ASSIGNMENT);
}

bool ash_var_set_temporary(
    struct ash_shell* shell,
    const char* name,
    size_t name_length,
    const char* value,
    bool force_export
) {
    struct ash_scope* scope = ash_scope_current(shell);
    if (scope == NULL || scope->kind != ASH_SCOPE_TEMPORARY_ASSIGNMENT) {
        errno = EINVAL;
        return false;
    }
    return ash_var_set_in_scope(
        shell,
        scope,
        name,
        name_length,
        value,
        0u,
        force_export
    );
}

bool ash_var_export(struct ash_shell* shell, const char* name, size_t length) {
    struct ash_scope* owner = NULL;
    struct ash_var* var = ash_var_find_len(shell, name, length, &owner);
    if (var == NULL) {
        return ash_var_set_with_export(shell, name, length, NULL, true);
    }
    if (owner == ash_scope_current(shell) && owner->kind == ASH_SCOPE_TEMPORARY_ASSIGNMENT) {
        return ash_var_set_caller(shell, var->name, ash_value_get_scalar(&var->value), true);
    }
    return ash_var_update_attributes(shell, var->name, ASH_VAR_ATTR_EXPORT, 0u);
}

bool ash_var_readonly(struct ash_shell* shell, const char* name, size_t length) {
    struct ash_var* var = ash_var_find_len(shell, name, length, NULL);
    if (var != NULL) {
        return ash_var_update_attributes(shell, var->name, ASH_VAR_ATTR_READONLY, 0u);
    }
    return ash_var_create_in_scope(shell, ash_scope_global(shell), name, length, NULL, ASH_VAR_ATTR_READONLY);
}

static bool ash_var_change_attributes(struct ash_shell* shell, struct ash_var* var, uint32_t set, uint32_t clear) {
    if (var == NULL || (set & clear) != 0u || ((set | clear) & ~ASH_VAR_ATTR_ALL) != 0u) {
        errno = EINVAL;
        return false;
    }
    if ((var->attributes & clear & ASH_VAR_ATTR_READONLY) != 0u)
        return ash_var_readonly_error(shell, var, ASH_WRITE_BUILTIN);
    uint32_t candidate = (var->attributes | set) & ~clear;
    if (!ash_var_attributes_valid(candidate)) {
        errno = EINVAL;
        return false;
    }
    uint32_t previous = var->attributes;
    ash_var_refresh_pid(var);
    var->attributes = candidate;
    if (!ash_var_publish_environment(shell, var->name, var->name_length)) {
        var->attributes = previous;
        assert(ash_scope_stack_invariants(shell));
        return false;
    }
    assert(ash_scope_stack_invariants(shell));
    return ash_vars_refresh_locale(shell);
}

bool ash_var_update_attributes(struct ash_shell* shell, const char* name, uint32_t set, uint32_t clear) {
    return ash_var_change_attributes(shell, ash_var_find_len(shell, name, strlen(name), NULL), set, clear);
}

void ash_vars_visit_visible(
    const struct ash_shell* shell,
    ash_var_visitor_fn visitor,
    void* user_data
) {
    if (shell == NULL || visitor == NULL) {
        return;
    }
    for (const struct ash_scope* scope = shell->scopes;
         scope != NULL;
         scope = scope->parent) {
        for (const struct ash_var* var = scope->variables;
             var != NULL;
             var = var->next) {
            struct ash_scope_binding binding;
            if (ash_scope_lookup(
                    shell,
                    var->name,
                    var->name_length,
                    ASH_SCOPE_LOOKUP_VISIBLE,
                    false,
                    &binding
                ) == ASH_SCOPE_LOOKUP_FOUND &&
                binding.variable == var) {
                visitor(var, user_data);
            }
        }
    }
}

bool ash_var_unset(struct ash_shell* shell, const char* name) {
    size_t name_length = strlen(name);
    struct ash_scope* owner = NULL;
    struct ash_var* var = ash_var_find_len(shell, name, name_length, &owner);
    if (var == NULL || owner == NULL) {
        return true;
    }
    if ((var->attributes & ASH_VAR_ATTR_READONLY) != 0u) {
        return ash_var_readonly_error(shell, var, ASH_WRITE_BUILTIN);
    }
    /* Unsetting our own local must not expose the caller to subsequent
     * assignments. The function frame retains an unset scalar until pop. */
    if ((var->attributes & ASH_VAR_ATTR_LOCAL) != 0u && owner == ash_scope_current_function(shell)) {
        ash_var_forget_paths(owner, name, name_length);
        ash_value_destroy(&var->value);
        var->attributes = ASH_VAR_ATTR_LOCAL;
        var->option_offset = 0u;
        return ash_var_publish_visible(shell, name, name_length);
    }
    struct ash_var** link = &owner->variables;
    while (*link != NULL) {
        struct ash_var* current = *link;
        if (current->name_length == name_length &&
            memcmp(current->name, name, name_length) == 0) {
            ash_var_forget_paths(owner, name, name_length);
            *link = current->next;
            bool published = ash_var_publish_visible(shell, name, name_length);
            current->next = NULL;
            if (published) {
                ash_var_list_destroy(&current);
            }
            else {
                ash_var_defer_publication(shell, current);
            }
            assert(ash_var_list_invariants(owner->variables));
            return published;
        }
        link = &current->next;
    }
    return true;
}

void ash_var_list_destroy(struct ash_var** variables) {
    if (variables == NULL) {
        return;
    }
    while (*variables != NULL) {
        struct ash_var* var = *variables;
        *variables = var->next;
        free(var->name);
        ash_value_destroy(&var->value);
        free(var);
    }
    assert(ash_var_list_invariants(*variables));
}

static bool ash_pwd_inherited_spelling_valid(const char* path) {
    if (strnlen(path, PATH_MAX) == PATH_MAX) {
        return false;
    }
    while (*path != '\0') {
        path += strspn(path, "/");
        size_t length = strcspn(path, "/");
        if ((length == 1u && path[0] == '.') || (length == 2u && path[0] == '.' && path[1] == '.')) {
            return false;
        }
        path += length;
    }
    return true;
}

static bool ash_default_user_id(struct ash_shell* shell, const char* name, uid_t id) {
    /* Bash keeps an imported variable, including its attributes. These are
     * shell defaults after credential setup, not inputs to privilege policy. */
    if (ash_var_exists(shell, name))
        return true;
    char value[sizeof(uid_t) * CHAR_BIT + 1u];
    snprintf(value, sizeof(value), "%" PRIuMAX, (uintmax_t)id);
    return ash_var_set_in_scope(shell, ash_scope_global(shell), name, strlen(name), value, ASH_VAR_ATTR_READONLY | ASH_VAR_ATTR_INTEGER, false);
}

static bool ash_init_bash_pid(struct ash_shell* shell) {
    struct ash_scope* global = ash_scope_global(shell);
    struct ash_var* var = ash_var_find_in_scope(global, "BASHPID", 7u);
    if (var != NULL && var->process_id)
        return true;
    if (!ash_var_set_in_scope(shell, global, "BASHPID", 7u, NULL, ASH_VAR_ATTR_INTEGER, false))
        return false;
    var = ash_var_find_in_scope(global, "BASHPID", 7u);
    /* Allocate once. Lookups, including in forked shells, never allocate. */
    char* text = calloc(ASH_PID_TEXT_SIZE, 1u);
    if (text == NULL)
        return ash_vars_oom(shell);
    var->value.data.scalar = text;
    var->process_id = true;
    return true;
}

bool ash_import_environment(struct ash_shell* shell) {
    for (char** envp = environ; envp != NULL && *envp != NULL; envp++) {
        const char* entry = *envp;
        const char* equals = strchr(entry, '=');
        if (equals == NULL || equals == entry) {
            continue;
        }
        size_t name_length = (size_t)(equals - entry);
        if (!ash_is_valid_name_span(entry, name_length) ||
            (name_length == 3u && memcmp(entry, "IFS", 3u) == 0)) {
            continue;
        }
        if (!ash_var_set_with_export(
                shell,
                entry,
                name_length,
                equals + 1,
                true
            )) {
            return false;
        }
    }

    if (unsetenv("IFS") != 0 ||
        !ash_var_set(shell, "IFS", " \t\n", false) ||
        !ash_var_set(shell, "OPTIND", "1", false) ||
        (ash_shell_policy_is_bash(&shell->policy) && !ash_var_set(shell, "OPTERR", "1", false))) {
        return false;
    }

    if (ash_shell_policy_is_bash(&shell->policy) && (!ash_default_user_id(shell, "UID", getuid()) || !ash_default_user_id(shell, "EUID", geteuid()) || !ash_init_bash_pid(shell))) {
        return false;
    }
    char parent[32];
    snprintf(parent, sizeof(parent), "%" PRIdMAX, (intmax_t)getppid());
    if (!ash_var_set(shell, "PPID", parent, false) ||
        (ash_shell_policy_is_bash(&shell->policy) &&
         !ash_var_readonly(shell, "PPID", 4u))) {
        return false;
    }

    char* cwd = getcwd(NULL, 0);
    if (cwd != NULL) {
        bool posix = ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX);
        const char* inherited_pwd = ash_var_get(shell, "PWD");
        struct stat cwd_stat;
        struct stat pwd_stat;
        bool valid_pwd = inherited_pwd != NULL && inherited_pwd[0] == '/' && (!posix || ash_pwd_inherited_spelling_valid(inherited_pwd)) && stat(".", &cwd_stat) == 0 &&
                         stat(inherited_pwd, &pwd_stat) == 0 && cwd_stat.st_dev == pwd_stat.st_dev && cwd_stat.st_ino == pwd_stat.st_ino;
        char* normalized_pwd = valid_pwd ? bx_path_normalize_directory_dup(inherited_pwd) : NULL;
        if (valid_pwd && normalized_pwd == NULL && errno == ENOMEM) {
            ash_vars_oom(shell);
            free(cwd);
            return false;
        }
        const char* logical = normalized_pwd != NULL ? normalized_pwd : cwd;

        shell->cwd.physical = ash_vars_duplicate(shell, cwd, strlen(cwd));
        shell->cwd.logical = ash_vars_duplicate(
            shell,
            logical,
            strlen(logical)
        );
        const char* inherited_oldpwd = ash_var_get(shell, "OLDPWD");
        if (inherited_oldpwd != NULL) {
            shell->cwd.old_logical = ash_vars_duplicate(
                shell,
                inherited_oldpwd,
                strlen(inherited_oldpwd)
            );
        }
        if (shell->cwd.physical == NULL || shell->cwd.logical == NULL ||
            (inherited_oldpwd != NULL && shell->cwd.old_logical == NULL)) {
            free(normalized_pwd);
            free(cwd);
            return false;
        }
        /* Retain the imported spelling; the directory tracker can normalize it. */
        if (!valid_pwd && !ash_var_set(shell, "PWD", cwd, true)) {
            free(normalized_pwd);
            free(cwd);
            return false;
        }
        free(normalized_pwd);
        free(cwd);
    }

    if (!ash_var_exists(shell, "PATH") && !ash_var_set(shell, "PATH", BX_CHILD_DEFAULT_PATH, true)) {
        return false;
    }
    return true;
}
