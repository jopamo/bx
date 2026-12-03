#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <regex.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <sys/types.h>
#include <unistd.h>

#include "applets.h"
#include "applets/shell/ash/applet_command.h"
#include "applets/shell/ash/alias_builtins.h"
#include "applets/shell/ash/arithmetic.h"
#include "applets/shell/ash/aliases.h"
#include "applets/shell/ash/command.h"
#include "applets/shell/ash/command_cache.h"
#include "applets/shell/ash/command_resolution.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/executor.h"
#include "applets/shell/ash/expansion.h"
#include "applets/shell/ash/external_command.h"
#include "applets/shell/ash/functions.h"
#include "applets/shell/ash/here_document.h"
#include "applets/shell/ash/input.h"
#include "applets/shell/ash/input_builtins.h"
#include "applets/shell/ash/input_execution.h"
#include "applets/shell/ash/interactive.h"
#include "applets/shell/ash/invocation.h"
#include "applets/shell/ash/kill_builtin.h"
#include "applets/shell/ash/lexer.h"
#include "applets/shell/ash/locale_state.h"
#include "applets/shell/ash/parser.h"
#include "applets/shell/ash/process.h"
#include "applets/shell/ash/privilege.h"
#include "applets/shell/ash/read_builtin.h"
#include "applets/shell/ash/redirection.h"
#include "applets/shell/ash/runtime_options.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/shopt_builtin.h"
#include "applets/shell/ash/startup.h"
#include "applets/shell/ash/syntax.h"
#include "applets/shell/ash/trap_builtin.h"
#include "applets/shell/ash/traps.h"
#include "applets/shell/ash/variables.h"
#include "bx/self_exec.h"
#include "lib/fd_ops.h"
#include "lib/output_quote.h"
#include "lib/path_ops.h"
#include "lib/same_file.h"
#include "lib/text_buffer.h"

static int ash_finish_execution(struct ash_shell* shell, int status) {
    if (shell->should_exit) {
        status = shell->requested_exit_status;
    }
    if (shell->exit_trap_defer_depth != 0u) {
        return status;
    }
    char* action = NULL;
    if (!ash_trap_exit_prepare(shell, &action)) {
        ash_diag_oom(shell);
        status = 1;
    }
    else if (action != NULL) {
        struct ash_control_state control = shell->control;
        bool suppressed = shell->errexit_suppressed;
        bool diagnostics_suppressed = shell->errexit_diagnostics_suppressed;
        shell->control.pending = ASH_CONTROL_NONE;
        shell->control.remaining_levels = 0u;
        shell->control.status = 0;
        shell->should_exit = false;
        shell->requested_exit_status = 0;
        shell->last_status = status;
        shell->errexit_suppressed = false;
        shell->errexit_diagnostics_suppressed = false;
        (void)ash_input_execute_string(shell, ASH_INPUT_TRAP, NULL, action, strlen(action));
        free(action);
        bool override = ash_trap_exit_finish(shell);
        if (override && shell->should_exit) {
            status = shell->requested_exit_status;
        }
        else if (shell->control.pending == ASH_CONTROL_RETURN) {
            status = shell->control.status;
        }
        shell->control = control;
        shell->errexit_suppressed = suppressed;
        shell->errexit_diagnostics_suppressed = diagnostics_suppressed;
        shell->last_status = status;
    }
    shell->should_exit = true;
    shell->requested_exit_status = status;
    return status;
}

static int ash_dispatch_signal_traps(struct ash_shell* shell, int status) {
    if (shell->should_exit || ash_control_pending(shell))
        return status;
    for (;;) {
        char* action = NULL;
        if (!ash_trap_signal_prepare(shell, &action, false)) {
            if (errno == ENOMEM)
                ash_diag_oom(shell);
            else
                ash_exec_error(shell, "trap dispatch", errno);
            shell->should_exit = true;
            shell->requested_exit_status = 1;
            return ash_finish_execution(shell, 1);
        }
        if (action == NULL)
            return status;
        bool suppressed = shell->errexit_suppressed;
        bool diagnostics_suppressed = shell->errexit_diagnostics_suppressed;
        shell->last_status = status;
        shell->errexit_suppressed = false;
        shell->errexit_diagnostics_suppressed = false;
        shell->exit_trap_defer_depth++;
        (void)ash_input_execute_string(shell, ASH_INPUT_TRAP, NULL, action, strlen(action));
        shell->exit_trap_defer_depth--;
        free(action);
        ash_trap_signal_finish(shell);
        shell->errexit_suppressed = suppressed;
        shell->errexit_diagnostics_suppressed = diagnostics_suppressed;
        shell->last_status = status;
        if (shell->should_exit)
            return ash_finish_execution(shell, shell->requested_exit_status);
        if (ash_control_pending(shell))
            return shell->control.status;
    }
}

static void ash_print_exported_variable(
    const struct ash_var* var,
    void* user_data
) {
    (void)user_data;
    if ((var->attributes & ASH_VAR_ATTR_EXPORT) != 0u) {
        const char* value = ash_var_stored_scalar(var);
        if (value != NULL) {
            printf("%s=%s\n", var->name, value);
        }
    }
}

static void* ash_malloc_bytes(const struct ash_shell* shell, size_t size) {
    void* out = malloc(size);
    if (out == NULL && size != 0u) {
        ash_diag_oom(shell);
        return NULL;
    }
    return out;
}

static bool ash_allocation_size(const struct ash_shell* shell, size_t count, size_t size, size_t* bytes_out) {
    if (size != 0u && count > SIZE_MAX / size) {
        ash_diag_oom(shell);
        return false;
    }

    *bytes_out = count * size;
    return true;
}

static void* ash_realloc_array(const struct ash_shell* shell, void* ptr, size_t count, size_t size) {
    size_t bytes = 0u;
    if (!ash_allocation_size(shell, count, size, &bytes)) {
        return NULL;
    }

    void* out = realloc(ptr, bytes);
    if (out == NULL && bytes != 0u) {
        ash_diag_oom(shell);
        return NULL;
    }
    return out;
}

static char* ash_slice_dup(const struct ash_shell* shell, const char* text, size_t len) {
    if (len == SIZE_MAX) {
        ash_diag_oom(shell);
        return NULL;
    }

    char* out = ash_malloc_bytes(shell, len + 1u);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, text, len);
    out[len] = '\0';
    return out;
}

static char* ash_strdup_text(const struct ash_shell* shell, const char* text) {
    return ash_slice_dup(shell, text, strlen(text));
}

static void ash_command_init(struct ash_command* command) {
    *command = (struct ash_command){0};
}

/* On success the command owns the word; failure leaves its owner unchanged. */
static bool ash_command_take_word(const struct ash_shell* shell, struct ash_command* command, char** word) {
    if (command->word_count == command->word_cap) {
        size_t new_cap = (command->word_cap == 0) ? 8u : command->word_cap * 2u;
        if (command->word_cap != 0u && command->word_cap > SIZE_MAX / 2u) {
            return ash_diag_oom(shell);
        }
        if (new_cap == SIZE_MAX) {
            return ash_diag_oom(shell);
        }
        char** grown = ash_realloc_array(shell, command->words, new_cap + 1u, sizeof(*command->words));
        if (grown == NULL) {
            return false;
        }
        command->words = grown;
        command->word_cap = new_cap;
    }

    command->words[command->word_count++] = *word;
    *word = NULL;
    command->words[command->word_count] = NULL;
    return true;
}

static bool ash_command_push_assignment(const struct ash_shell* shell, struct ash_command* command, const struct ash_word* word) {
    if (command->assignment_count == command->assignment_cap) {
        size_t new_cap = (command->assignment_cap == 0) ? 4u : command->assignment_cap * 2u;
        if (command->assignment_cap != 0u && command->assignment_cap > SIZE_MAX / 2u) {
            return ash_diag_oom(shell);
        }
        const struct ash_word** grown = ash_realloc_array(shell, command->assignments, new_cap, sizeof(*command->assignments));
        if (grown == NULL) {
            return false;
        }
        command->assignments = grown;
        command->assignment_cap = new_cap;
    }

    command->assignments[command->assignment_count++] = word;
    return true;
}

static bool ash_command_push_redir(struct ash_shell* shell, struct ash_command* command, int fd, enum ash_redir_kind kind, const char* target, size_t target_length) {
    if (target_length == SIZE_MAX) {
        return ash_diag_oom(shell);
    }
    if (command->redir_count == command->redir_cap) {
        size_t new_cap = (command->redir_cap == 0) ? 4u : command->redir_cap * 2u;
        if (command->redir_cap != 0u && command->redir_cap > SIZE_MAX / 2u) {
            return ash_diag_oom(shell);
        }
        struct ash_redir* grown = ash_realloc_array(shell, command->redirs, new_cap, sizeof(*command->redirs));
        if (grown == NULL) {
            return false;
        }
        command->redirs = grown;
        command->redir_cap = new_cap;
    }

    struct ash_redir* redir = &command->redirs[command->redir_count++];
    *redir = (struct ash_redir){.fd = fd, .kind = kind, .target_length = target_length};
    redir->target = malloc(target_length + 1u);
    if (redir->target == NULL) {
        command->redir_count--;
        return ash_diag_oom(shell);
    }
    memcpy(redir->target, target, target_length);
    redir->target[target_length] = '\0';
    return true;
}

static void ash_command_destroy(struct ash_command* command) {
    for (size_t i = 0; i < command->word_count; i++) {
        free(command->words[i]);
    }
    free(command->words);

    free(command->assignments);

    for (size_t i = 0; i < command->redir_count; i++) {
        free(command->redirs[i].target);
    }
    free(command->redirs);

    ash_command_init(command);
}

static int ash_parse_status_code(const char* text, int* out_status) {
    char* endptr = NULL;
    errno = 0;
    long long value = strtoll(text, &endptr, 10);
    if (errno != 0 || endptr == text || *endptr != '\0') {
        return 1;
    }

    *out_status = (int)(value & 0xff);
    return 0;
}

static int ash_parse_umask_value(const char* text, mode_t* out_mode) {
    char* endptr = NULL;
    errno = 0;
    unsigned long value = strtoul(text, &endptr, 8);
    if (errno != 0 || endptr == text || *endptr != '\0' || value > 0777u) {
        return 1;
    }

    *out_mode = (mode_t)value;
    return 0;
}

static char* ash_getcwd_dup(void) {
    size_t size = 128u;

    while (true) {
        char* buffer = malloc(size);
        if (buffer == NULL) {
            errno = ENOMEM;
            return NULL;
        }
        if (getcwd(buffer, size) != NULL) {
            return buffer;
        }

        int err = errno;
        free(buffer);

        if (err != ERANGE) {
            errno = err;
            return NULL;
        }

        if (size > (SIZE_MAX / 2u)) {
            errno = ENOMEM;
            return NULL;
        }
        size *= 2u;
    }
}

static char* ash_physical_directory_dup(const char* path) {
    char* physical = bx_path_realpath_dup(path);
    if (physical == NULL || physical[0] != '/' || physical[1] == '/' || path[0] != '/' || path[1] != '/' || path[2] == '/') {
        return physical;
    }
    struct bx_text_buffer doubled;
    bx_text_buffer_init(&doubled);
    if (!bx_text_buffer_append_char(&doubled, '/') || !bx_text_buffer_append_text(&doubled, physical)) {
        int error = errno;
        bx_text_buffer_destroy(&doubled);
        free(physical);
        errno = error;
        return NULL;
    }
    free(physical);
    return bx_text_buffer_take(&doubled);
}

static bool ash_trace_words(struct ash_shell* shell, char* const* words, size_t count) {
    if (!(shell->options & ASH_SHELL_OPTION_XTRACE) || !count)
        return true;
    const char* prefix = ash_var_get(shell, "PS4");
    char* expanded = NULL;
    if (prefix != NULL && !ash_expand_prompt(shell, "PS4", prefix, ASH_EXPANSION_TRACE, &expanded)) {
        return false;
    }
    fputs(expanded != NULL ? expanded : prefix != NULL ? prefix : "+ ", stderr);
    free(expanded);
    for (size_t i = 0; i < count; i++) {
        if (i)
            fputc(' ', stderr);
        fputs(words[i], stderr);
    }
    fputc('\n', stderr);
    return true;
}

static bool ash_trace_prepared_command(struct ash_shell* shell, const struct ash_command* command) {
    const struct ash_command* original = command->trace_source;
    return ash_trace_words(shell, original->words, original->word_count);
}

static int ash_apply_command_assignments_shell(struct ash_shell* shell, const struct ash_command* command, bool force_export, int* substitution_status) {
    for (size_t i = 0; i < command->assignment_count; i++) {
        char* text = NULL;
        if (!ash_expand(shell, command->assignments[i], ASH_EXPANSION_ASSIGNMENT, &text, substitution_status)) {
            return 1;
        }
        size_t name_len = 0;
        const char* value = NULL;
        if (!ash_parse_assignment(text, &name_len, &value)) {
            ash_diag(shell, "invalid assignment '%s'", text);
            free(text);
            return 1;
        }

        bool assigned = ash_trace_words(shell, &text, 1) && ash_var_set_with_export(shell, text, name_len, value, force_export);
        free(text);
        if (!assigned) {
            return 1;
        }
    }

    return 0;
}

static void ash_assignment_values_destroy(char** values, size_t count) {
    for (size_t i = 0u; i < count; i++) {
        free(values[i]);
    }
    free(values);
}

static bool ash_expand_command_assignments(struct ash_shell* shell, const struct ash_command* command, int* substitution_status, char*** values_out) {
    *values_out = NULL;
    if (command->assignment_count == 0u) {
        return true;
    }
    char** values = ash_realloc_array(shell, NULL, command->assignment_count, sizeof(*values));
    if (values == NULL) {
        return false;
    }
    size_t count = 0u;
    for (; count < command->assignment_count; count++) {
        char* text = NULL;
        if (!ash_expand(shell, command->assignments[count], ASH_EXPANSION_ASSIGNMENT, &text, substitution_status)) {
            ash_assignment_values_destroy(values, count);
            return false;
        }
        size_t name_length;
        const char* value;
        if (!ash_parse_assignment(text, &name_length, &value) || !ash_var_assignment_allowed(shell, text, name_length)) {
            free(text);
            ash_assignment_values_destroy(values, count);
            return false;
        }
        if (!ash_trace_words(shell, &text, 1)) {
            free(text);
            ash_assignment_values_destroy(values, count);
            return false;
        }
        values[count] = text;
    }
    *values_out = values;
    return true;
}

static bool ash_prepare_scoped_command(struct ash_shell* shell, const struct ash_command* command, bool sequential) {
    if (command->assignment_count == 0u) {
        return ash_trace_prepared_command(shell, command);
    }
    char** values = NULL;
    size_t value_count = sequential ? 0u : command->assignment_count;
    int substitution_status = command->substitution_status;
    if (!sequential && !ash_expand_command_assignments(shell, command, &substitution_status, &values)) {
        return false;
    }
    if (!ash_scope_push_temporary(shell)) {
        ash_assignment_values_destroy(values, value_count);
        return ash_diag_oom(shell);
    }
    for (size_t i = 0u; i < command->assignment_count; i++) {
        char* text = sequential ? NULL : values[i];
        if (sequential && !ash_expand(shell, command->assignments[i], ASH_EXPANSION_ASSIGNMENT, &text, &substitution_status)) {
            (void)ash_scope_pop(shell, ASH_SCOPE_TEMPORARY_ASSIGNMENT);
            return false;
        }
        size_t name_length = 0u;
        const char* value = NULL;
        bool assigned = (!sequential || ash_trace_words(shell, &text, 1)) && ash_parse_assignment(text, &name_length, &value) &&
                        ash_var_set_temporary(shell, text, name_length, value, true);
        if (sequential) {
            free(text);
        }
        if (!assigned) {
            (void)ash_scope_pop(shell, ASH_SCOPE_TEMPORARY_ASSIGNMENT);
            ash_assignment_values_destroy(values, value_count);
            return false;
        }
    }
    ash_assignment_values_destroy(values, value_count);
    if (!ash_trace_prepared_command(shell, command)) {
        (void)ash_scope_pop(shell, ASH_SCOPE_TEMPORARY_ASSIGNMENT);
        return false;
    }
    return true;
}

static int ash_apply_command_assignments_env(struct ash_shell* shell, const struct ash_command* command, char* const* assignments) {
    for (size_t i = 0; i < command->assignment_count; i++) {
        size_t name_len = 0;
        const char* value = NULL;
        if (!ash_parse_assignment(assignments[i], &name_len, &value) || !ash_var_assignment_allowed(shell, assignments[i], name_len)) {
            return 1;
        }

        char* name = ash_slice_dup(shell, assignments[i], name_len);
        if (name == NULL) {
            return 1;
        }
        if (setenv(name, value, 1) != 0) {
            int err = errno;
            free(name);
            if (err == ENOMEM) {
                ash_diag_oom(shell);
            }
            else {
                ash_exec_error(shell, "setenv", err);
            }
            return 1;
        }
        /* These child-only prefixes bypass shell variable publication. */
        if (strcmp(name, "PATH") == 0) {
            struct ash_scope* owner = ash_var_path_scope(shell);
            if (owner != NULL)
                ash_command_cache_clear(&owner->command_cache);
        }
        free(name);
    }

    return 0;
}

static int ash_builtin_cd(struct ash_shell* shell, const struct ash_command* command) {
    bool physical_mode = (shell->options & ASH_SHELL_OPTION_PHYSICAL) != 0u;
    bool fail_getcwd = false;
    size_t operand = 1u;
    for (; operand < command->word_count; operand++) {
        const char* argument = command->words[operand];
        if (strcmp(argument, "--") == 0) {
            operand++;
            break;
        }
        if (argument[0] != '-' || argument[1] == '\0') {
            break;
        }
        for (size_t j = 1u; argument[j] != '\0'; j++) {
            if (argument[j] == 'P') {
                physical_mode = true;
            }
            else if (argument[j] == 'L') {
                physical_mode = false;
            }
            else if (argument[j] == 'e') {
                fail_getcwd = true;
            }
            else {
                ash_diag(shell, "cd: -%c: invalid option", argument[j]);
                fprintf(stderr, "cd: usage: cd [-L|[-P [-e]]] [-@] [dir]\n");
                return 2;
            }
        }
    }
    if (command->word_count - operand > 1u) {
        ash_diag(shell, "cd: too many arguments");
        return 2;
    }

    const char* target = NULL;
    bool print_new_dir = false;

    if (operand == command->word_count) {
        target = ash_var_get(shell, "HOME");
        if (target == NULL) {
            ash_diag(shell, "cd: HOME not set");
            return 1;
        }
    }
    else {
        target = command->words[operand];
        if (strcmp(target, "-") == 0) {
            target = ash_var_get(shell, "OLDPWD");
            if (target == NULL) {
                ash_diag(shell, "cd: OLDPWD not set");
                return 1;
            }
            print_new_dir = true;
        }
        else if (target[0] == '\0') {
            ash_diag(shell, "cd: null directory");
            return 1;
        }
    }

    if (!ash_var_assignment_allowed(shell, "PWD", 3u) || !ash_var_assignment_allowed(shell, "OLDPWD", 6u)) {
        return 1;
    }
    const char* visible_pwd = ash_var_get(shell, "PWD");
    char* oldpwd = visible_pwd != NULL ? ash_strdup_text(shell, visible_pwd) : NULL;
    if (visible_pwd != NULL && oldpwd == NULL) {
        return 1;
    }
    char* oldcwd = shell->cwd.logical == NULL ? ash_getcwd_dup() : NULL;
    const char* base = shell->cwd.logical != NULL ? shell->cwd.logical : oldcwd;
    char* old_logical = base != NULL ? ash_strdup_text(shell, base) : NULL;
    char* logical = NULL;
    struct bx_text_buffer absolute;
    bx_text_buffer_init(&absolute);
    int status = 1;
    if (base != NULL && old_logical == NULL) {
        goto done;
    }
    if (target[0] == '/' || base != NULL) {
        if ((target[0] != '/' && (!bx_text_buffer_append_text(&absolute, base) || !bx_text_buffer_append_char(&absolute, '/'))) || !bx_text_buffer_append_text(&absolute, target)) {
            ash_diag_oom(shell);
            goto done;
        }
        logical = physical_mode ? ash_physical_directory_dup(absolute.data) : bx_path_normalize_directory_dup(absolute.data);
        if (logical == NULL) {
            if (errno == ENOMEM) {
                ash_diag_oom(shell);
                goto done;
            }
            if (!physical_mode && ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX)) {
                ash_exec_error(shell, target, errno);
                goto done;
            }
        }
    }

    if (chdir(!physical_mode && logical != NULL ? logical : target) != 0) {
        int error = errno;
        if (physical_mode || logical == NULL || ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX) || chdir(target) != 0) {
            ash_exec_error(shell, target, error);
            goto done;
        }
        free(logical);
        logical = NULL;
    }

    status = 0;
    char* physical = NULL;
    if (logical == NULL) {
        physical = ash_getcwd_dup();
        if (physical != NULL) {
            logical = ash_strdup_text(shell, physical);
            if (logical == NULL) {
                status = 1;
            }
        }
        else if (errno == ENOMEM) {
            ash_diag_oom(shell);
            status = 1;
        }
        else {
            fprintf(stderr, "cd: error retrieving current directory: getcwd: cannot access parent directories: %s\n", strerror(errno));
            if (absolute.data != NULL) {
                logical = bx_text_buffer_take(&absolute);
            }
            if (physical_mode && fail_getcwd) {
                status = 1;
            }
        }
    }
    free(shell->cwd.physical);
    free(shell->cwd.logical);
    free(shell->cwd.old_logical);
    shell->cwd.physical = physical;
    shell->cwd.logical = logical;
    shell->cwd.old_logical = old_logical;
    logical = NULL;
    old_logical = NULL;

    if (print_new_dir && (printf("%s\n", target) < 0 || fflush(stdout) != 0)) {
        ash_diag(shell, "cd: write error: %s", strerror(errno));
        clearerr(stdout);
        status = 1;
    }
    if ((shell->cwd.logical != NULL && !ash_var_set_caller(shell, "PWD", shell->cwd.logical, false)) || !ash_var_set_caller(shell, "OLDPWD", oldpwd, false)) {
        status = 1;
    }

done:
    bx_text_buffer_destroy(&absolute);
    free(logical);
    free(old_logical);
    free(oldpwd);
    free(oldcwd);
    return status;
}

static int ash_builtin_exit(struct ash_shell* shell, const struct ash_command* command) {
    if (command->word_count > 2u) {
        ash_diag(shell, "exit: too many arguments");
        return 1;
    }

    int status = shell->last_status;
    bool valid = true;
    if (command->word_count == 2u) {
        if (ash_parse_status_code(command->words[1], &status) != 0) {
            ash_diag(shell, "exit: numeric argument required");
            status = 2;
            valid = false;
        }
    }

    if (!valid && command->regular_builtin_semantics) {
        return status;
    }
    shell->should_exit = true;
    shell->requested_exit_status = status;
    if (valid || ash_shell_policy_noninteractive_posix(&shell->policy, false)) {
        ash_trap_exit_override_status(shell);
    }
    return ash_finish_execution(shell, status);
}

static int ash_builtin_declare(struct ash_shell* shell, const struct ash_command* command, bool local_only) {
    const char* builtin = command->words[0];
    if (local_only && ash_scope_current_function(shell) == NULL) {
        ash_diag(shell, "%s: can only be used in a function", builtin);
        return 1;
    }
    size_t i = 1u;
    uint32_t attributes = 0u;
    for (; i < command->word_count && (command->words[i][0] == '-' || command->words[i][0] == '+'); i++) {
        const char* option = command->words[i];
        if (strcmp(option, "--") == 0) {
            i++;
            break;
        }
        if (option[0] == '+' || option[1] == '\0') {
            ash_diag(shell, "%s: unsupported option: %s", builtin, option);
            return 2;
        }
        for (const char* flag = option + 1; *flag != '\0'; flag++) {
            if (*flag == 'x')
                attributes |= ASH_VAR_ATTR_EXPORT;
            else if (*flag == 'r')
                attributes |= ASH_VAR_ATTR_READONLY;
            else {
                ash_diag(shell, "%s: unsupported option: -%c", builtin, *flag);
                return 2;
            }
        }
    }
    if (i == command->word_count) {
        ash_diag(shell, "%s: expected a scalar name or assignment", builtin);
        return 2;
    }
    int status = 0;
    for (; i < command->word_count; i++) {
        const char* operand = command->words[i];
        size_t length;
        const char* value = NULL;
        if (!ash_parse_assignment(operand, &length, &value)) {
            length = strlen(operand);
            if (!ash_is_valid_name_span(operand, length)) {
                ash_diag(shell, "%s: invalid name '%s'", builtin, operand);
                status = 1;
                continue;
            }
        }
        if (!ash_var_declare_scalar(shell, operand, length, value, attributes))
            status = 1;
    }
    return status;
}

static int ash_builtin_export(struct ash_shell* shell, const struct ash_command* command) {
    if (command->word_count == 1u) {
        ash_vars_visit_visible(shell, ash_print_exported_variable, NULL);
        return 0;
    }

    int status = 0;

    for (size_t i = 1; i < command->word_count; i++) {
        const char* arg = command->words[i];
        size_t name_len = 0;
        const char* value = NULL;

        if (ash_parse_assignment(arg, &name_len, &value)) {
            if ((command->regular_builtin_semantics && !ash_var_builtin_assignment_allowed(shell, arg, name_len)) || !ash_var_set_with_export(shell, arg, name_len, value, true) ||
                !ash_var_export(shell, arg, name_len)) {
                status = 1;
            }
            continue;
        }

        size_t len = strlen(arg);
        if (!ash_is_valid_name_span(arg, len)) {
            ash_diag(shell, "export: invalid name '%s'", arg);
            status = 1;
            continue;
        }

        if (!ash_var_export(shell, arg, len)) {
            status = 1;
        }
    }

    return status;
}

static void ash_print_readonly_variable(const struct ash_var* var, void* user_data) {
    bool* success = user_data;
    if (!*success || (var->attributes & ASH_VAR_ATTR_READONLY) == 0u) {
        return;
    }
    const char* value = ash_var_stored_scalar(var);
    *success = fputs("readonly ", stdout) != EOF && fputs(var->name, stdout) != EOF && (value == NULL || (fputc('=', stdout) != EOF && bx_output_quote_write_single(stdout, value))) &&
               fputc('\n', stdout) != EOF;
}

static int ash_special_builtin_error_status(struct ash_shell* shell, const struct ash_command* command, int status) {
    if (!command->regular_builtin_semantics && (shell->forked_execution || ash_shell_policy_noninteractive_posix(&shell->policy, false))) {
        shell->should_exit = true;
        shell->requested_exit_status = status;
    }
    return status;
}

static int ash_builtin_readonly(struct ash_shell* shell, const struct ash_command* command) {
    size_t operand = 1u;
    bool print = false;
    while (operand < command->word_count && command->words[operand][0] == '-' && command->words[operand][1] != '\0') {
        const char* option = command->words[operand++];
        if (strcmp(option, "--") == 0) {
            break;
        }
        for (size_t i = 1u; option[i] != '\0'; i++) {
            if (option[i] != 'p') {
                ash_diag(shell, "readonly: -%c: invalid option", option[i]);
                return ash_special_builtin_error_status(shell, command, 2);
            }
            print = true;
        }
    }
    if (print && operand != command->word_count) {
        ash_diag(shell, "readonly: -p does not accept operands");
        return ash_special_builtin_error_status(shell, command, 2);
    }
    if (print || operand == command->word_count) {
        bool success = true;
        ash_vars_visit_visible(shell, ash_print_readonly_variable, &success);
        if (!success || fflush(stdout) == EOF) {
            ash_exec_error(shell, "readonly", errno != 0 ? errno : EIO);
            clearerr(stdout);
            return ash_special_builtin_error_status(shell, command, 1);
        }
        return 0;
    }
    for (; operand < command->word_count; operand++) {
        const char* argument = command->words[operand];
        size_t length;
        const char* value;
        if (ash_parse_assignment(argument, &length, &value)) {
            if ((command->regular_builtin_semantics && !ash_var_builtin_assignment_allowed(shell, argument, length)) || !ash_var_set_with_export(shell, argument, length, value, false)) {
                return ash_special_builtin_error_status(shell, command, 1);
            }
        }
        else {
            length = strlen(argument);
            if (!ash_is_valid_name_span(argument, length)) {
                ash_diag(shell, "readonly: invalid name '%s'", argument);
                return ash_special_builtin_error_status(shell, command, 1);
            }
        }
        if (!ash_var_readonly(shell, argument, length)) {
            return ash_special_builtin_error_status(shell, command, 1);
        }
    }
    return 0;
}

static int ash_builtin_unset(struct ash_shell* shell, const struct ash_command* command) {
    int status = 0;
    bool unset_functions = false;
    size_t first_name = 1u;

    if (command->word_count > 1u) {
        if (strcmp(command->words[1], "-f") == 0) {
            unset_functions = true;
            first_name = 2u;
        }
        else if (strcmp(command->words[1], "-v") == 0) {
            first_name = 2u;
        }
        else if (strcmp(command->words[1], "--") == 0) {
            first_name = 2u;
        }
        else if (command->words[1][0] == '-' &&
                 command->words[1][1] != '\0') {
            ash_diag(
                shell,
                "unset: invalid option '%s'",
                command->words[1]
            );
            return 2;
        }
    }

    for (size_t i = first_name; i < command->word_count; i++) {
        const char* name = command->words[i];
        size_t len = strlen(name);
        if (!ash_is_valid_name_span(name, len)) {
            ash_diag(shell, "unset: invalid name '%s'", name);
            status = 1;
            continue;
        }
        if (unset_functions) {
            ash_function_unset(shell, name);
        }
        else {
            if (!ash_var_unset(shell, name)) {
                status = 1;
                if (!command->regular_builtin_semantics && ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution)) {
                    shell->should_exit = true;
                    shell->requested_exit_status = 1;
                }
            }
        }
    }

    return status;
}

static int ash_builtin_times(struct ash_shell* shell, const struct ash_command* command) {
    if (command->word_count != 1u && !(command->word_count == 2u && strcmp(command->words[1], "--") == 0)) {
        ash_diag(shell, "usage: times");
        return ash_special_builtin_error_status(shell, command, 2);
    }
    struct tms usage;
    errno = 0;
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0 || times(&usage) == (clock_t)-1) {
        ash_exec_error(shell, "times", errno != 0 ? errno : EIO);
        return ash_special_builtin_error_status(shell, command, 1);
    }
    const clock_t ticks[] = {usage.tms_utime, usage.tms_stime, usage.tms_cutime, usage.tms_cstime};
    for (size_t i = 0; i < sizeof(ticks) / sizeof(ticks[0]); ++i) {
        intmax_t seconds = ticks[i] / hz;
        if (printf("%jdm%fs%c", seconds / 60, (double)(seconds % 60) + (double)(ticks[i] % hz) / (double)hz, i % 2u == 0u ? ' ' : '\n') < 0)
            break;
    }
    if (fflush(stdout) == EOF || ferror(stdout)) {
        ash_diag(shell, "times: write error: %s", strerror(errno));
        clearerr(stdout);
        return ash_special_builtin_error_status(shell, command, 1);
    }
    return 0;
}

static int ash_builtin_umask(struct ash_shell* shell, const struct ash_command* command) {
    if (command->word_count == 1u) {
        mode_t mask = umask(0);
        umask(mask);
        printf("%04o\n", (unsigned)(mask & 0777u));
        return 0;
    }

    if (command->word_count != 2u) {
        ash_diag(shell, "umask: expected zero or one operand");
        return 1;
    }

    mode_t new_mask = 0;
    if (ash_parse_umask_value(command->words[1], &new_mask) != 0) {
        ash_diag(shell, "umask: invalid mode '%s'", command->words[1]);
        return 1;
    }

    umask(new_mask);
    return 0;
}

static int ash_builtin_pwd(struct ash_shell* shell, const struct ash_command* command) {
    bool physical = (shell->options & ASH_SHELL_OPTION_PHYSICAL) != 0u;
    bool publish_pwd = false;
    for (size_t i = 1u; i < command->word_count; i++) {
        const char* argument = command->words[i];
        if (strcmp(argument, "--") == 0) {
            break;
        }
        if (argument[0] != '-' || argument[1] == '\0') {
            break;
        }
        for (size_t j = 1u; argument[j] != '\0'; j++) {
            if (argument[j] == 'P') {
                physical = true;
                publish_pwd = true;
            }
            else if (argument[j] == 'L') {
                physical = false;
            }
            else {
                ash_diag(shell, "pwd: -%c: invalid option", argument[j]);
                fprintf(stderr, "pwd: usage: pwd [-LP]\n");
                return 2;
            }
        }
    }

    bool posix = ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX);
    bool stale = shell->cwd.logical == NULL;
    if (!stale && posix) {
        struct stat current;
        struct stat logical;
        stale = stat(".", &current) != 0 || stat(shell->cwd.logical, &logical) != 0 || current.st_dev != logical.st_dev || current.st_ino != logical.st_ino;
    }

    char* cwd = NULL;
    const char* directory = shell->cwd.logical;
    if (physical && !stale) {
        cwd = ash_physical_directory_dup(shell->cwd.logical);
        if (cwd == NULL && errno == ENOMEM) {
            ash_diag_oom(shell);
            return 1;
        }
        stale = cwd == NULL;
    }
    if (physical || stale) {
        if (stale) {
            free(shell->cwd.physical);
            free(shell->cwd.logical);
            shell->cwd.physical = NULL;
            shell->cwd.logical = NULL;
            cwd = ash_getcwd_dup();
        }
        if (cwd == NULL) {
            fprintf(stderr, "pwd: error retrieving current directory: getcwd: cannot access parent directories: %s\n", strerror(errno));
            return 1;
        }
        directory = cwd;
        if (stale) {
            char* new_physical = ash_strdup_text(shell, cwd);
            char* new_logical = ash_strdup_text(shell, cwd);
            if (new_physical == NULL || new_logical == NULL) {
                free(new_physical);
                free(new_logical);
                free(cwd);
                return 1;
            }
            shell->cwd.physical = new_physical;
            shell->cwd.logical = new_logical;
        }
    }

    int status = 0;
    if (posix && publish_pwd && !ash_var_set_caller(shell, "PWD", directory, false)) {
        status = 1;
    }
    if (printf("%s\n", directory) < 0 || fflush(stdout) != 0) {
        ash_diag(shell, "pwd: write error: %s", strerror(errno));
        clearerr(stdout);
        status = 1;
    }
    free(cwd);
    return status;
}

static int ash_builtin_exec(struct ash_shell* shell, const struct ash_command* command) {
    if (command->word_count == 1u) {
        return 0;
    }

    char** argv = &command->words[1];
    struct ash_command_resolution resolution =
        ash_command_resolve_external(argv[0]);
    int status = ash_external_command_exec(shell, argv, &resolution, true);
    bool exit_on_failure = !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_INTERACTIVE) && !ash_shopt_enabled(&shell->shopt, ASH_SHOPT_EXECFAIL);
    if (!command->regular_builtin_semantics && (shell->forked_execution || exit_on_failure)) {
        if (resolution.kind == ASH_COMMAND_EXPLICIT_PATH)
            ash_trap_exit_deactivate_for_exec(shell);
        ash_trap_exit_override_status(shell);
        shell->should_exit = true;
        shell->requested_exit_status = status;
    }
    return status;
}

struct ash_option_output {
    bool reinput;
    int error;
};

static bool ash_write_assignment_value(const char* value) {
    if (strcmp(value, "'") == 0)
        return fputs("\\'", stdout) != EOF;
    for (const char* p = value; *p != '\0'; p++) {
        if (ash_is_name_char((unsigned char)*p) || strchr("%+,-./:=@", *p) != NULL)
            continue;
        if (p != value && (*p == '#' || (*p == '~' && p[-1] != ':')))
            continue;
        return bx_output_quote_write_single(stdout, value);
    }
    return fputs(value, stdout) != EOF;
}

static void ash_print_scalar_variable(const struct ash_var* var, void* context) {
    int* error = context;
    const char* value = ash_var_stored_scalar(var);
    if (*error == 0 && value != NULL && (fprintf(stdout, "%s=", var->name) < 0 || !ash_write_assignment_value(value) || fputc('\n', stdout) == EOF)) {
        *error = errno != 0 ? errno : EIO;
    }
}

static bool ash_print_shell_option(const char* name, bool enabled, void* context) {
    struct ash_option_output* output = context;
    errno = 0;
    int written = output->reinput ? printf("set %co %s\n", enabled ? '-' : '+', name) : printf("%s\t%s\n", name, enabled ? "on" : "off");
    if (written < 0) {
        output->error = errno != 0 ? errno : EIO;
        return false;
    }
    return true;
}

static int ash_builtin_set(struct ash_shell* shell, const struct ash_command* command) {
    if (command->word_count == 1u) {
        int error = 0;
        ash_vars_visit_visible(shell, ash_print_scalar_variable, &error);
        if (fflush(stdout) == EOF && error == 0)
            error = errno != 0 ? errno : EIO;
        if (error != 0) {
            ash_exec_error(shell, "set: variable output", error);
            clearerr(stdout);
            return ash_special_builtin_error_status(shell, command, 1);
        }
        return 0;
    }

    int status = 0;
    size_t i = 1u;
    bool replace_positionals = false;
    bool list_options = false;
    bool reinput_options = false;

    for (; i < command->word_count; i++) {
        const char* arg = command->words[i];
        if (strcmp(arg, "--") == 0) {
            i++;
            replace_positionals = true;
            break;
        }
        if ((arg[0] == '-' || arg[0] == '+') && arg[1] != '\0') {
            bool enabled = arg[0] == '-';
            for (const char* option = arg + 1;
                 *option != '\0';
                 option++) {
                enum ash_shell_option_result result;
                if (*option == 'o') {
                    if (i + 1u == command->word_count) {
                        list_options = true;
                        reinput_options = !enabled;
                        continue;
                    }
                    const char* option_name = command->words[++i];
                    result = ash_runtime_option_set(shell, option_name, enabled);
                    if (result != ASH_SHELL_OPTION_APPLIED) {
                        ash_diag(
                            shell,
                            "set: %s: invalid option name",
                            option_name
                        );
                        return ash_special_builtin_error_status(shell, command, 2);
                    }
                    continue;
                }
                result = ash_shell_option_apply_letter(
                    &shell->options,
                    *option,
                    enabled,
                    shell->policy.personality,
                    ASH_SHELL_OPTION_USE_SET_SHORT
                );
                if (result != ASH_SHELL_OPTION_APPLIED) {
                    ash_diag(shell, "set: unsupported operand '%s'", arg);
                    return ash_special_builtin_error_status(shell, command, 1);
                }
            }
            continue;
        }

        replace_positionals = true;
        break;
    }
    if (status == 0 && replace_positionals && !ash_scope_set_positionals(shell, command->words + i, command->word_count - i)) {
        ash_diag_oom(shell);
        status = 1;
    }
    if (status == 0 && list_options) {
        struct ash_option_output output = {.reinput = reinput_options, .error = EIO};
        bool printed = ash_runtime_options_visit(shell, ash_print_shell_option, &output);
        if (fflush(stdout) == EOF) {
            if (printed) {
                output.error = errno != 0 ? errno : EIO;
            }
            printed = false;
        }
        if (!printed) {
            ash_exec_error(shell, "set: option output", output.error);
            clearerr(stdout);
            status = ash_special_builtin_error_status(shell, command, 1);
        }
    }

    return status;
}

static int ash_builtin_loop_control(
    struct ash_shell* shell,
    const struct ash_command* command,
    enum ash_control_kind kind
) {
    const char* name = kind == ASH_CONTROL_BREAK ? "break" : "continue";
    if (command->word_count > 2u) {
        ash_diag(shell, "%s: too many arguments", name);
        return 2;
    }

    unsigned long levels = 1u;
    if (command->word_count == 2u) {
        char* end = NULL;
        errno = 0;
        levels = strtoul(command->words[1], &end, 10);
        if (errno != 0 || end == command->words[1] || *end != '\0' ||
            levels == 0u || levels > UINT_MAX) {
            ash_diag(
                shell,
                "%s: Illegal number: %s",
                name,
                command->words[1]
            );
            return 2;
        }
    }

    ash_control_request_loop(shell, kind, (unsigned int)levels);
    return 0;
}

static int ash_builtin_return(
    struct ash_shell* shell,
    const struct ash_command* command
) {
    if (command->word_count > 2u) {
        ash_diag(shell, "return: too many arguments");
        return 2;
    }
    int status = shell->last_status;
    if (command->word_count == 2u &&
        ash_parse_status_code(command->words[1], &status) != 0) {
        ash_diag(shell, "return: numeric argument required");
        return 2;
    }
    if (!ash_control_request_return(shell, status)) {
        ash_diag(shell, "return: not in a function");
        return 2;
    }
    return status;
}

static int ash_builtin_shift(
    struct ash_shell* shell,
    const struct ash_command* command
) {
    if (command->word_count > 2u) {
        ash_diag(shell, "shift: too many arguments");
        return 2;
    }
    unsigned long count = 1u;
    if (command->word_count == 2u) {
        char* end = NULL;
        errno = 0;
        count = strtoul(command->words[1], &end, 10);
        if (errno != 0 || end == command->words[1] || *end != '\0' ||
            count > INT_MAX) {
            ash_diag(
                shell,
                "shift: Illegal number: %s",
                command->words[1]
            );
            return 2;
        }
    }
    struct ash_positional_frame* positionals =
        ash_scope_positionals_mut(shell);
    if (positionals == NULL ||
        count > (unsigned long)positionals->count) {
        ash_diag(shell, "shift: can't shift that many");
        return 1;
    }
    if (count != 0u) {
        positionals->values += count;
    }
    positionals->count -= (size_t)count;
    return 0;
}

static int ash_builtin_wait(
    struct ash_shell* shell,
    const struct ash_command* command
) {
    if (command->word_count == 1u) {
        int status;
        int result = ash_jobs_wait_all(shell, &status, ash_trap_signal_wait_child);
        if (result > 0)
            return status;
        if (result < 0) {
            ash_exec_error(shell, "wait", errno);
            return 1;
        }
        return 0;
    }

    int status = 0;
    for (size_t i = 1u; i < command->word_count; i++) {
        char* end = NULL;
        errno = 0;
        long parsed = strtol(command->words[i], &end, 10);
        if (errno != 0 || end == command->words[i] || *end != '\0' ||
            parsed <= 0 || parsed > INT_MAX) {
            ash_diag(shell, "wait: invalid pid '%s'", command->words[i]);
            status = 127;
            continue;
        }

        int child_status;
        int result = ash_jobs_wait_pid(shell, (pid_t)parsed, &child_status, ash_trap_signal_wait_child);
        if (result > 0)
            return child_status;
        if (result < 0) {
            ash_exec_error(shell, command->words[i], errno);
            status = 127;
            continue;
        }
        status = child_status;
    }
    return status;
}

static int ash_run_input_builtin(struct ash_shell* shell, enum ash_builtin_kind builtin, const struct ash_command* command) {
    bool saved = shell->errexit_diagnostics_suppressed;
    shell->errexit_diagnostics_suppressed = saved || shell->errexit_suppressed;
    int status = builtin == ASH_BUILTIN_EVAL ? ash_input_builtin_eval(shell, command) : ash_input_builtin_source(shell, command);
    shell->errexit_diagnostics_suppressed = saved;
    return status;
}

/* Returns 1 for a match, 0 for an unknown name and -1 on output failure. */
static int ash_describe_command(struct ash_shell* shell, const char* name, const struct ash_command_options* options) {
    bool verbose = options->query == ASH_COMMAND_QUERY_VERBOSE;
    const char* kind = NULL;
    struct ash_alias* alias = ash_alias_find(ash_shell_active_aliases(shell), name);
    if (ash_reserved_word_from_span(name, strlen(name)) != ASH_RESERVED_NONE) {
        kind = "a shell keyword";
    } else if (alias != NULL) {
        if (!verbose)
            return ash_alias_print(alias, true) ? 1 : -1;
        return printf("%s is aliased to ", name) >= 0 &&
            bx_output_quote_write_single(stdout, ash_alias_value(alias)) &&
            fputc('\n', stdout) != EOF ? 1 : -1;
    } else {
        struct ash_command_resolution resolution = ash_command_resolve_query(shell, name, options->default_path);
        switch (resolution.kind) {
            case ASH_COMMAND_SPECIAL_BUILTIN:
            case ASH_COMMAND_REGULAR_BUILTIN:
                kind = "a shell builtin";
                break;
            case ASH_COMMAND_FUNCTION:
                kind = "a shell function";
                break;
            case ASH_COMMAND_BX_APPLET:
                kind = "a bx applet";
                break;
            default: {
                char* path;
                int error = ash_external_command_find(shell, &resolution, &path);
                if (error != 0) {
                    if (error == ENOMEM) {
                        ash_diag_oom(shell);
                        return -1;
                    }
                    if (verbose)
                        ash_diag(shell, "command: %s: not found", name);
                    return 0;
                }
                if (path[0] != '/') {
                    char* absolute = bx_path_make_absolute_dup(path);
                    error = errno;
                    free(path);
                    if (absolute == NULL) {
                        ash_exec_error(shell, "command: getcwd", error);
                        return -1;
                    }
                    path = absolute;
                }
                int written = verbose ? printf("%s is %s\n", name, path) : puts(path);
                free(path);
                return written >= 0 ? 1 : -1;
            }
        }
    }
    return (verbose ? printf("%s is %s\n", name, kind) : puts(name)) >= 0 ? 1 : -1;
}

static int ash_builtin_hash(struct ash_shell* shell, const struct ash_command* command) {
    size_t i = 1;
    bool reset = i < command->word_count && strcmp(command->words[i], "-r") == 0;
    if (reset)
        i++;
    if (i < command->word_count && strcmp(command->words[i], "--") == 0)
        i++;
    else if (i < command->word_count && command->words[i][0] == '-' && command->words[i][1] != '\0') {
        ash_diag(shell, "hash: unsupported option '%s'", command->words[i]);
        return 2;
    }
    struct ash_scope* owner = ash_var_path_scope(shell);
    if (reset) {
        if (i != command->word_count) {
            ash_diag(shell, "hash: -r takes no operands");
            return 2;
        }
        if (owner != NULL)
            ash_command_cache_clear(&owner->command_cache);
        return 0;
    }
    if (i == command->word_count) {
        for (const struct ash_command_cache* entry = owner != NULL ? owner->command_cache : NULL; entry != NULL; entry = entry->next) {
            if (ash_command_resolve(shell, entry->name).kind == ASH_COMMAND_PATH_SEARCH && puts(entry->path) == EOF)
                break;
        }
        if (ferror(stdout) || fflush(stdout) != 0) {
            ash_diag(shell, "hash: write error: %s", strerror(errno));
            clearerr(stdout);
            return 1;
        }
        return 0;
    }
    int status = 0;
    for (; i < command->word_count; i++) {
        const char* name = command->words[i];
        struct ash_command_resolution resolution = ash_command_resolve(shell, name);
        if (resolution.kind == ASH_COMMAND_EXPLICIT_PATH || resolution.kind == ASH_COMMAND_FUNCTION || resolution.kind == ASH_COMMAND_BX_APPLET || ash_command_resolution_is_builtin(&resolution))
            continue;
        int error = resolution.kind == ASH_COMMAND_PATH_SEARCH ? ash_external_command_remember(shell, name, true) : ENOENT;
        if (error != 0) {
            ash_diag(shell, "hash: %s: %s", name, strerror(error));
            status = 1;
        }
    }
    return status;
}

static int ash_builtin_command(struct ash_shell* shell, const struct ash_command* command) {
    struct ash_command_options options = {0};
    size_t index = 1;
    for (; index < command->word_count; index++) {
        const char* word = command->words[index];
        if (strcmp(word, "--") == 0) {
            index++;
            break;
        }
        if (word[0] != '-' || word[1] == '\0')
            break;
        if (!ash_command_options_add(&options, word + 1)) {
            ash_diag(shell, "command: unsupported option '%s'", word);
            return 2;
        }
    }
    if (index == command->word_count)
        return 0;

    int status = 1;
    for (; index < command->word_count; index++) {
        int result = ash_describe_command(shell, command->words[index], &options);
        if (result < 0) {
            status = 2;
            break;
        }
        if (result > 0)
            status = 0;
    }
    if (fflush(stdout) == EOF || ferror(stdout)) {
        int error = errno != 0 ? errno : EIO;
        clearerr(stdout);
        ash_exec_error(shell, "command: stdout", error);
        return 2;
    }
    return status;
}

static void ash_getopts_scan_error(const struct ash_shell* shell, const char* message, char option) {
    if (!ash_shell_policy_is_bash(&shell->policy)) {
        ash_diag(shell, "getopts: %s -- %c", message, option);
        return;
    }
    const char* setting = ash_var_get(shell, "OPTERR");
    /* Only the zero/nonzero distinction of the signed decimal prefix matters. */
    if (setting != NULL && *setting != '\0') {
        while (isspace((unsigned char)*setting))
            setting++;
        if (*setting == '+' || *setting == '-')
            setting++;
        setting += strspn(setting, "0");
        if (*setting < '1' || *setting > '9')
            return;
    }
    fprintf(stderr, "%s: %s -- %c\n", ash_scope_positionals(shell)->argv0, message, option);
}

static int ash_getopts_usage(const struct ash_shell* shell) {
    if (ash_shell_policy_is_bash(&shell->policy))
        fputs("getopts: usage: getopts optstring name [arg ...]\n", stderr);
    else
        ash_diag(shell, "usage: getopts OPTSTRING NAME [ARG ...]");
    return 2;
}

static int ash_builtin_getopts(struct ash_shell* shell, const struct ash_command* command) {
    size_t first = 1u;
    bool bash = ash_shell_policy_is_bash(&shell->policy);
    if (command->word_count > first) {
        const char* argument = command->words[first];
        if (strcmp(argument, "--") == 0)
            first++;
        else if (bash && argument[0] == '-' && argument[1] != '\0') {
            ash_diag(shell, "getopts: -%c: invalid option", argument[1]);
            return ash_getopts_usage(shell);
        }
    }
    if (command->word_count - first < 2u)
        return ash_getopts_usage(shell);
    const char* spec = command->words[first++];
    const char* name = command->words[first++];
    size_t name_length = strlen(name);
    bool valid_name = ash_is_valid_name_span(name, name_length);
    if (!valid_name && !bash) {
        ash_diag(shell, "getopts: invalid variable name '%s'", name);
        return 2;
    }
    if ((!bash && !ash_var_builtin_assignment_allowed(shell, name, name_length)) ||
        !ash_var_builtin_assignment_allowed(shell, "OPTIND", 6u) ||
        (!bash && !ash_var_builtin_assignment_allowed(shell, "OPTARG", 6u)))
        return 2;

    const struct ash_positional_frame* frame = ash_scope_positionals(shell);
    bool explicit_args = command->word_count > first;
    char* const* args = explicit_args ? command->words + first : frame->values;
    size_t count = explicit_args ? command->word_count - first : frame->count;
    const char* index = ash_var_get(shell, "OPTIND");
    size_t word = 0u;
    if (index != NULL && *index >= '0' && *index <= '9') {
        char* end;
        errno = 0;
        unsigned long long value = strtoull(index, &end, 10);
        if (*end == '\0' && value > 0u)
            word = (errno == ERANGE || value - 1u > count) ? count : (size_t)(value - 1u);
    }
    size_t offset = ash_var_optind_offset(shell);
    const char* arg = word < count ? args[word] : NULL;
    const char* value = NULL;
    char result[2] = {'?', '\0'};
    char bad[2] = {'\0', '\0'};
    int status = 1;
    if (arg == NULL || arg[0] != '-' || arg[1] == '\0') {
        offset = 0u;
    }
    else if (offset == 0u && strcmp(arg, "--") == 0) {
        word++;
    }
    else {
        if (offset == 0u || offset >= strlen(arg))
            offset = 1u;
        bool silent = spec[0] == ':';
        char option = arg[offset++];
        const char* found = option == ':' || option == '?' ? NULL :
            strchr(spec + silent, option);
        status = 0;
        if (found == NULL) {
            if (silent) {
                bad[0] = option;
                value = bad;
            }
            else
                ash_getopts_scan_error(shell, "illegal option", option);
        }
        else if (found[1] == ':') {
            if (arg[offset] != '\0') {
                value = arg + offset;
                offset = 0u;
                word++;
                result[0] = option;
            }
            else if (word + 1u < count) {
                value = args[word + 1u];
                offset = 0u;
                word += 2u;
                result[0] = option;
            }
            else if (silent) {
                result[0] = ':';
                bad[0] = option;
                value = bad;
            }
            else
                ash_getopts_scan_error(shell, "option requires an argument", option);
        }
        else {
            result[0] = option;
        }
        if (offset != 0u && arg[offset] == '\0') {
            offset = 0u;
            word++;
        }
    }

    char next[3u * sizeof(size_t) + 1u];
    snprintf(next, sizeof(next), "%zu", word + 1u);
    if (bash && ash_var_has_attribute(shell, "OPTARG", ASH_VAR_ATTR_READONLY)) {
        /* Reject the write, not the scan. Clearing an already-unset value
         * needs no diagnostic and must not remove the readonly binding. */
        bool clear = status != 0 || (result[0] == '?' && value == NULL);
        if (!clear || ash_var_get(shell, "OPTARG") != NULL)
            (void)ash_var_builtin_assignment_allowed(shell, "OPTARG", 6u);
    }
    else if (!ash_var_set_caller(shell, "OPTARG", value, false))
        return 2;
    if (!ash_var_set_optind(shell, next, offset))
        return 2;
    /* Bash consumes the option even if it cannot bind the result name. */
    if (!valid_name) {
        ash_diag(shell, "getopts: `%s': not a valid identifier", name);
        return 1;
    }
    if (bash && !ash_var_builtin_assignment_allowed(shell, name, name_length))
        return status == 0 ? 2 : status; /* End-of-options still returns 1. */
    if (!ash_var_set_caller(shell, name, result, false))
        return 2;
    return status;
}

/* Successfully selected operands have already been resolved by the prefix scanner. */
static int ash_builtin_unresolved(struct ash_shell* shell, const struct ash_command* command) {
    size_t i = 1u;
    if (i < command->word_count && strcmp(command->words[i], "--") == 0)
        i++;
    else if (i < command->word_count && command->words[i][0] == '-' && command->words[i][1] != '\0') {
        ash_diag(shell, "builtin: -%c: invalid option", command->words[i][1]);
        fputs("builtin: usage: builtin [shell-builtin [arg ...]]\n", stderr);
        return 2;
    }
    if (i == command->word_count)
        return 0;
    ash_diag(shell, "builtin: %s: not a shell builtin", command->words[i]);
    return 1;
}

static int ash_run_builtin(struct ash_shell* shell, enum ash_builtin_kind builtin, const struct ash_command* command) {
    switch (builtin) {
        case ASH_BUILTIN_BUILTIN:
            return ash_builtin_unresolved(shell, command);
        case ASH_BUILTIN_COMMAND:
            return ash_builtin_command(shell, command);
        case ASH_BUILTIN_ALIAS:
            return ash_alias_builtin(shell, command);
        case ASH_BUILTIN_COLON:
            return 0;
        case ASH_BUILTIN_CD:
            return ash_builtin_cd(shell, command);
        case ASH_BUILTIN_DOT:
        case ASH_BUILTIN_SOURCE:
        case ASH_BUILTIN_EVAL:
            return ash_run_input_builtin(shell, builtin, command);
        case ASH_BUILTIN_EXIT:
            return ash_builtin_exit(shell, command);
        case ASH_BUILTIN_TRAP:
            return ash_trap_builtin(shell, command);
        case ASH_BUILTIN_HASH:
            return ash_builtin_hash(shell, command);
        case ASH_BUILTIN_TIMES:
            return ash_builtin_times(shell, command);
        case ASH_BUILTIN_LET:
            return ash_let_builtin(shell, command);
        case ASH_BUILTIN_KILL:
            return ash_kill_builtin(shell, command);
        case ASH_BUILTIN_GETOPTS:
            return ash_builtin_getopts(shell, command);
        case ASH_BUILTIN_READ:
            return ash_read_builtin(shell, command);
        case ASH_BUILTIN_LOCAL:
        case ASH_BUILTIN_DECLARE:
            return ash_builtin_declare(shell, command, builtin == ASH_BUILTIN_LOCAL);
        case ASH_BUILTIN_EXPORT:
            return ash_builtin_export(shell, command);
        case ASH_BUILTIN_READONLY:
            return ash_builtin_readonly(shell, command);
        case ASH_BUILTIN_UNSET:
            return ash_builtin_unset(shell, command);
        case ASH_BUILTIN_UNALIAS:
            return ash_unalias_builtin(shell, command);
        case ASH_BUILTIN_UMASK:
            return ash_builtin_umask(shell, command);
        case ASH_BUILTIN_PWD:
            return ash_builtin_pwd(shell, command);
        case ASH_BUILTIN_EXEC:
            return ash_builtin_exec(shell, command);
        case ASH_BUILTIN_SET:
            return ash_builtin_set(shell, command);
        case ASH_BUILTIN_SHOPT:
            return ash_shopt_builtin(shell, command);
        case ASH_BUILTIN_BREAK:
            return ash_builtin_loop_control(
                shell,
                command,
                ASH_CONTROL_BREAK
            );
        case ASH_BUILTIN_CONTINUE:
            return ash_builtin_loop_control(
                shell,
                command,
                ASH_CONTROL_CONTINUE
            );
        case ASH_BUILTIN_RETURN:
            return ash_builtin_return(shell, command);
        case ASH_BUILTIN_SHIFT:
            return ash_builtin_shift(shell, command);
        case ASH_BUILTIN_WAIT:
            return ash_builtin_wait(shell, command);
        case ASH_BUILTIN_INVALID:
            break;
    }

    return 1;
}

static int ash_execute_function_body(
    struct ash_shell* shell,
    const struct ash_function_body* body,
    const struct ash_command* command
) {
    struct ash_source_location caller =
        ash_execution_current_location(shell);
    if (!ash_source_location_valid(&caller)) {
        ash_diag(shell, "function call has no source location");
        return 2;
    }
    bool temporary_scope = command->assignment_count != 0u;
    struct ash_redirection_transaction saved_fds;
    ash_redirection_transaction_init(&saved_fds);
    if (ash_redirection_transaction_apply(shell, command, &saved_fds) != 0) {
        return 1;
    }
    if (!ash_prepare_scoped_command(shell, command, true)) {
        (void)ash_redirection_transaction_rollback(shell, &saved_fds);
        return 2;
    }

    if (!ash_scope_push_function(shell, command->word_count > 1u ? &command->words[1] : NULL, command->word_count > 1u ? command->word_count - 1u : 0u)) {
        ash_diag_oom(shell);
        (void)ash_redirection_transaction_rollback(shell, &saved_fds);
        if (temporary_scope) {
            (void)ash_scope_pop(
                shell,
                ASH_SCOPE_TEMPORARY_ASSIGNMENT
            );
        }
        return 2;
    }
    unsigned int caller_loop_depth = shell->control.loop_depth;
    shell->control.loop_depth = 0u;
    struct ash_execution_frame execution_frame = {0};
    if (!ash_execution_push_function(
            shell,
            &execution_frame,
            command->words[0],
            ash_function_body_location(body),
            caller
        )) {
        ash_diag(shell, "source nesting overflow");
        shell->control.loop_depth = caller_loop_depth;
        (void)ash_scope_pop(shell, ASH_SCOPE_FUNCTION);
        (void)ash_redirection_transaction_rollback(
            shell,
            &saved_fds
        );
        if (temporary_scope) {
            (void)ash_scope_pop(
                shell,
                ASH_SCOPE_TEMPORARY_ASSIGNMENT
            );
        }
        return 2;
    }
    ash_control_enter_function(shell);
    int status = ash_execute_ast(shell, ash_function_body_ast(body));
    (void)ash_control_consume_return(shell, &status);
    ash_control_leave_function(shell);
    bool execution_frame_pop = ash_execution_pop(
        shell,
        &execution_frame
    );
    shell->control.loop_depth = caller_loop_depth;
    enum ash_scope_pop_result function_scope_pop = ash_scope_pop(
        shell,
        ASH_SCOPE_FUNCTION
    );

    if (ash_redirection_transaction_rollback(shell, &saved_fds) != 0) {
        status = 1;
    }
    enum ash_scope_pop_result temporary_scope_pop =
        ASH_SCOPE_POP_OK;
    if (temporary_scope) {
        temporary_scope_pop = ash_scope_pop(
            shell,
            ASH_SCOPE_TEMPORARY_ASSIGNMENT
        );
    }
    if (!execution_frame_pop ||
        function_scope_pop != ASH_SCOPE_POP_OK ||
        temporary_scope_pop != ASH_SCOPE_POP_OK) {
        return 2;
    }
    return status;
}

static int ash_execute_function(struct ash_shell* shell, const struct ash_function* function, const struct ash_command* command) {
    struct ash_function_body* body = ash_function_body_retain(function);
    if (body == NULL) {
        ash_diag(shell, "function nesting overflow");
        return 2;
    }
    int status = ash_execute_function_body(shell, body, command);
    ash_function_body_release(shell, body);
    return status;
}

static int ash_execute_builtin_current(struct ash_shell* shell, const struct ash_command* command, const struct ash_command_resolution* resolution);

static int ash_execute_in_child(struct ash_shell* shell,
                                const struct ash_command* command,
                                const struct ash_command_resolution* resolution,
                                struct ash_applet_child_plan* applet_plan,
                                char* const* assignment_values) {
    if (!ash_command_resolution_valid(resolution)) {
        ash_exec_error(
            shell,
            command->word_count != 0u ? command->words[0] : "",
            EINVAL
        );
        return 126;
    }
    if (resolution->kind == ASH_COMMAND_FUNCTION) {
        return ash_execute_function(
            shell,
            resolution->target.function,
            command
        );
    }
    if (ash_command_resolution_is_builtin(resolution)) {
        return ash_execute_builtin_current(shell, command, resolution);
    }
    if (ash_redirections_apply_permanently(shell, command) != 0) {
        return 1;
    }

    if (ash_apply_command_assignments_env(shell, command, assignment_values) != 0) {
        return 1;
    }

    if (resolution->kind == ASH_COMMAND_BX_APPLET) {
        return ash_applet_command_run_child(
            shell,
            command->word_count,
            command->words,
            resolution,
            applet_plan
        );
    }
    return ash_external_command_exec(shell, command->words, resolution, false);
}

static int ash_execute_builtin_current(struct ash_shell* shell, const struct ash_command* command, const struct ash_command_resolution* resolution) {
    bool temporary_scope =
        command->assignment_count != 0u && (command->regular_builtin_semantics || resolution->kind == ASH_COMMAND_REGULAR_BUILTIN || !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX));
    struct ash_redirection_transaction saved;
    ash_redirection_transaction_init(&saved);

    int substitution_status = command->substitution_status;
    if (!temporary_scope && ash_apply_command_assignments_shell(shell, command, true, &substitution_status) != 0) {
        return 1;
    }
    if (ash_redirection_transaction_apply(shell, command, &saved) != 0) {
        if (!command->regular_builtin_semantics && resolution->kind == ASH_COMMAND_SPECIAL_BUILTIN &&
            ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution) && !shell->should_exit) {
            shell->should_exit = true;
            shell->requested_exit_status = 1;
        }
        return 1;
    }
    if (!(temporary_scope ? ash_prepare_scoped_command(shell, command, false) : ash_trace_prepared_command(shell, command))) {
        (void)ash_redirection_transaction_rollback(shell, &saved);
        return 1;
    }

    shell->exit_trap_defer_depth++;
    int status = ash_run_builtin(shell, resolution->target.builtin, command);

    bool permanent_redirections = !command->via_builtin && status == 0 && resolution->target.builtin == ASH_BUILTIN_EXEC && command->word_count == 1u;
    if (!permanent_redirections) {
        if (ash_redirection_transaction_rollback(shell, &saved) != 0) {
            status = 1;
        }
    }
    else if (ash_redirection_transaction_commit(shell, &saved) != 0) {
        status = 1;
    }
    shell->exit_trap_defer_depth--;
    if (shell->should_exit) {
        status = ash_finish_execution(shell, status);
    }
    if (temporary_scope && ash_scope_pop(shell, ASH_SCOPE_TEMPORARY_ASSIGNMENT) != ASH_SCOPE_POP_OK) {
        status = 2;
    }

    return status;
}

struct ash_command_child_context {
    struct ash_shell* shell;
    const struct ash_command* command;
    struct ash_command_resolution resolution;
    struct ash_applet_child_plan applet_plan;
    char** assignment_values;
};

static bool ash_default_bash_mode(const struct ash_shell* shell) {
    return ash_shell_policy_is_bash(&shell->policy) && !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX);
}

static void ash_detach_for_redirections(struct ash_shell* shell, size_t count) {
    bool top_level_setup = count != 0u && !shell->forked_execution && ash_default_bash_mode(shell);
    ash_shell_context_detach_after_fork(shell);
    if (top_level_setup)
        shell->forked_execution = ASH_PROCESS_TOP_LEVEL_SETUP;
}

static int ash_command_child_main(void* user_data) {
    struct ash_command_child_context* context = user_data;
    ash_detach_for_redirections(context->shell, context->command->redir_count);
    int status = ash_execute_in_child(context->shell, context->command, &context->resolution, &context->applet_plan, context->assignment_values);
    return ash_finish_execution(context->shell, status);
}

static int ash_run_foreground_child(struct ash_shell* shell,
                                    enum ash_job_kind job_kind,
                                    enum ash_process_role process_role,
                                    ash_child_callback callback,
                                    void* user_data,
                                    struct ash_redirection_transaction* inherited_redirections) {
    struct ash_job* job = ash_job_create(shell, job_kind, true);
    if (job == NULL) {
        if (inherited_redirections != NULL) {
            (void)ash_redirection_transaction_rollback(shell, inherited_redirections);
        }
        ash_diag_oom(shell);
        return 1;
    }
    size_t process_index;
    if (ash_job_start_process(job, process_role, callback, user_data, NULL, &process_index) != 0) {
        int error = errno;
        ash_job_abort(job);
        if (inherited_redirections != NULL) {
            (void)ash_redirection_transaction_rollback(shell, inherited_redirections);
        }
        ash_exec_error(shell, "fork", error);
        return 1;
    }
    (void)process_index;
    if (inherited_redirections != NULL && ash_redirection_transaction_rollback(shell, inherited_redirections) != 0) {
        ash_job_abort(job);
        return 1;
    }
    if (!ash_job_commit(job, ASH_JOB_PRIVATE)) {
        ash_job_abort(job);
        ash_exec_error(shell, "child registration", EINVAL);
        return 1;
    }
    int status;
    if (ash_job_wait(job, &status) != 0) {
        int error = errno;
        ash_job_abort(job);
        ash_exec_error(shell, "waitpid", error);
        return 1;
    }
    (void)ash_job_release(job);
    return status;
}

static int ash_execute_single_command_forked(
    struct ash_shell* shell,
    const struct ash_command* command,
    const struct ash_command_resolution* resolution
) {
    struct ash_command_child_context context = {
        .shell = shell,
        .command = command,
        .resolution = *resolution,
    };
    enum ash_job_kind job_kind = ASH_JOB_FOREGROUND_COMMAND;
    enum ash_process_role process_role = ASH_PROCESS_EXTERNAL_COMMAND;
    if (resolution->kind == ASH_COMMAND_BX_APPLET) {
        int prepare_status = ash_applet_command_prepare_fork(
            shell,
            command->word_count,
            command->words,
            resolution,
            &context.applet_plan
        );
        if (prepare_status != 0) {
            return prepare_status;
        }
        job_kind = ASH_JOB_APPLET_CHILD;
        process_role = ASH_PROCESS_APPLET_CHILD;
    }
    struct ash_redirection_transaction saved;
    ash_redirection_transaction_init(&saved);
    struct ash_command prepared = *command;
    /* Default Bash prepares prefixes and traces in the caller, then expands
     * redirections in the utility child. POSIX setup stays caller-owned. */
    bool prepare_redirections = command->redir_count != 0u && !ash_default_bash_mode(shell);
    if (prepare_redirections) {
        if (ash_redirection_transaction_apply(shell, command, &saved) != 0) {
            return 1;
        }
        /* The child inherits installed descriptors, not deferred expansions. */
        prepared.redirs = NULL;
        prepared.redir_count = prepared.redir_cap = 0u;
        prepared.substitution_status = saved.substitution_status;
        context.command = &prepared;
    }
    if (!ash_expand_command_assignments(shell, command, &prepared.substitution_status, &context.assignment_values) || !ash_trace_prepared_command(shell, command)) {
        if (context.assignment_values != NULL) {
            ash_assignment_values_destroy(context.assignment_values, command->assignment_count);
        }
        if (prepare_redirections) {
            (void)ash_redirection_transaction_rollback(shell, &saved);
        }
        return 1;
    }
    if ((shell->options & ASH_SHELL_OPTION_HASHALL) != 0u && resolution->kind == ASH_COMMAND_PATH_SEARCH && !resolution->default_path) {
        /* Caller-owned expansions can reassign PATH.
         * A child-only PATH prefix must never populate the parent's binding. */
        bool private_path = false;
        for (size_t i = 0; i < command->assignment_count; i++) {
            if (strncmp(context.assignment_values[i], "PATH=", 5u) == 0) {
                private_path = true;
                break;
            }
        }
        if (!private_path) {
            /* Optional memoization: exec still owns search failures and status. */
            (void)ash_external_command_remember(shell, resolution->command_name, false);
        }
    }
    int status = ash_run_foreground_child(shell, job_kind, process_role, ash_command_child_main, &context, prepare_redirections ? &saved : NULL);
    ash_assignment_values_destroy(context.assignment_values, command->assignment_count);
    return status;
}

struct ash_commandless_child_context {
    struct ash_shell* shell;
    const struct ash_command* command;
    bool bash_stdin;
};

static int ash_commandless_child_main(void* user_data) {
    struct ash_commandless_child_context* context = user_data;
    ash_shell_context_detach_after_fork(context->shell);
    struct ash_redirection_transaction saved;
    ash_redirection_transaction_init(&saved);
    if (ash_redirection_transaction_apply(context->shell, context->command, &saved) != 0) {
        return ash_finish_execution(context->shell, 1);
    }
    int status = context->bash_stdin ? 0 : saved.substitution_status;
    if (ash_redirection_transaction_commit(context->shell, &saved) != 0) {
        status = 1;
    }
    return ash_finish_execution(context->shell, status);
}

static int ash_execute_command(
    struct ash_shell* shell,
    const struct ash_command* command
) {
    if (command->word_count == 0u) {
        struct ash_command prepared = *command;
        if (ash_apply_command_assignments_shell(shell, command, false, &prepared.substitution_status) != 0) {
            return 1;
        }
        if (command->redir_count == 0u) {
            return prepared.substitution_status;
        }

        struct ash_commandless_child_context context = {.shell = shell, .command = &prepared};
        if (ash_shell_policy_is_bash(&shell->policy)) {
            bool posix = ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX);
            for (size_t i = 0; i < prepared.redir_count; i++) {
                const struct ash_redir* redirection = &prepared.redirs[i];
                if (redirection->fd == STDIN_FILENO && (!posix || redirection->kind == ASH_REDIR_HERE_STRING)) {
                    context.bash_stdin = true;
                    break;
                }
            }
            /* Without a stdin redirection, Bash keeps operand side effects but restores the descriptors. */
            if (!posix && !context.bash_stdin) {
                struct ash_redirection_transaction saved;
                ash_redirection_transaction_init(&saved);
                if (ash_redirection_transaction_apply(shell, &prepared, &saved) != 0)
                    return 1;
                int status = saved.substitution_status;
                return ash_redirection_transaction_rollback(shell, &saved) == 0 ? status : 1;
            }
        }
        return ash_run_foreground_child(shell, ASH_JOB_FOREGROUND_COMMAND, ASH_PROCESS_SUBSHELL, ash_commandless_child_main, &context, NULL);
    }

    struct ash_command_prefix prefix = {0};
    for (size_t i = 0u; i < command->word_count && prefix.state != ASH_COMMAND_PREFIX_COMPLETE; i++) {
        ash_command_prefix_add(shell, &prefix, command->words[i], i);
    }
    struct ash_command prepared = *command;
    prepared.trace_source = command;
    prepared.words += prefix.index;
    prepared.word_count -= prefix.index;
    prepared.regular_builtin_semantics = prefix.via_command || prefix.via_builtin;
    prepared.via_builtin = prefix.via_builtin;
    if (prefix.option_error_index != 0u)
        prepared.word_count = prefix.option_error_index - prefix.index + 1u;
    command = &prepared;
    struct ash_command_resolution resolution = prefix.target;
    if (!ash_command_resolution_valid(&resolution)) {
        ash_exec_error(shell, command->words[0], EINVAL);
        return 126;
    }
    switch (resolution.kind) {
        case ASH_COMMAND_SPECIAL_BUILTIN:
        case ASH_COMMAND_REGULAR_BUILTIN:
            return ash_execute_builtin_current(
                shell,
                command,
                &resolution
            );
        case ASH_COMMAND_FUNCTION:
            return ash_execute_function(
                shell,
                resolution.target.function,
                command
            );
        case ASH_COMMAND_BX_APPLET:
        case ASH_COMMAND_PATH_SEARCH:
        case ASH_COMMAND_HASHED_EXTERNAL:
        case ASH_COMMAND_EXPLICIT_PATH:
        case ASH_COMMAND_NOT_FOUND:
            return ash_execute_single_command_forked(
                shell,
                command,
                &resolution
            );
        case ASH_COMMAND_INVALID:
            break;
    }
    ash_exec_error(shell, command->words[0], EINVAL);
    return 126;
}

struct ash_substitution_child_context {
    struct ash_shell* shell;
    const char* command;
    size_t length;
    int read_fd;
    int write_fd;
};

static int ash_child_move_fd(struct ash_shell* shell, int source, int target) {
    int moved = source == target ? bx_fd_set_cloexec(source, false) : bx_fd_dup2_exact(source, target);
    if (moved < 0) {
        if (shell != NULL) {
            ash_exec_error(shell, source == target ? "fcntl" : "dup2", errno);
        }
        return -1;
    }
    if (source != target) {
        close(source);
    }
    return 0;
}

static int ash_substitution_child_prepare(void* user_data) {
    struct ash_substitution_child_context* context = user_data;
    close(context->read_fd);
    /* The parent reports preparation failure before publishing any output. */
    return ash_child_move_fd(NULL, context->write_fd, STDOUT_FILENO);
}

static int ash_substitution_child_main(void* user_data) {
    struct ash_substitution_child_context* context = user_data;
    struct ash_shell* child = context->shell;
    ash_shell_context_detach_after_fork(child);
    child->options &= ~ASH_SHELL_OPTION_VERBOSE;
    if (ash_shell_policy_is_bash(&child->policy) && !ash_shopt_enabled(&child->shopt, ASH_SHOPT_INHERIT_ERREXIT)) {
        child->options &= ~ASH_SHELL_OPTION_ERREXIT;
    }
    child->should_exit = false;
    child->requested_exit_status = 0;
    int status = ash_input_execute_string(child, ASH_INPUT_COMMAND_SUBSTITUTION, NULL, context->command, context->length);
    return ash_finish_execution(child, status);
}

static bool ash_command_substitute(
    struct ash_shell* shell,
    const char* command,
    size_t length,
    char** output,
    int* substitution_status
) {
    *output = NULL;
    int pipe_fds[2];
    if (bx_fd_pipe_cloexec(pipe_fds) != 0) {
        ash_exec_error(shell, "pipe", errno);
        return false;
    }

    struct ash_job* job = ash_job_create(
        shell,
        ASH_JOB_COMMAND_SUBSTITUTION,
        true
    );
    if (job == NULL) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return ash_diag_oom(shell);
    }
    struct ash_substitution_child_context context = {
        .shell = shell,
        .command = command,
        .length = length,
        .read_fd = pipe_fds[0],
        .write_fd = pipe_fds[1],
    };
    size_t process_index;
    if (ash_job_start_process(
            job,
            ASH_PROCESS_COMMAND_SUBSTITUTION,
            ash_substitution_child_main,
            &context,
            ash_substitution_child_prepare,
            &process_index
        ) != 0) {
        int error = errno;
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        ash_job_abort(job);
        ash_exec_error(shell, "command substitution launch", error);
        return false;
    }
    (void)process_index;
    if (!ash_job_commit(job, ASH_JOB_PRIVATE)) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        ash_job_abort(job);
        ash_exec_error(shell, "child registration", EINVAL);
        return false;
    }

    close(pipe_fds[1]);
    struct bx_text_buffer captured;
    bx_text_buffer_init(&captured);
    bool read_ok = true;
    bool warn_on_nul = ash_shell_policy_is_bash(&shell->policy);
    char chunk[4096];
    while (true) {
        ssize_t count = read(pipe_fds[0], chunk, sizeof(chunk));
        if (count > 0) {
            size_t text_length = (size_t)count;
            /* SC-unspecified NUL output is discarded before string expansion. */
            const char* nul = memchr(chunk, '\0', text_length);
            if (nul != NULL) {
                if (warn_on_nul) {
                    ash_diag_expansion(shell, "warning: command substitution: ignored null byte in input");
                    warn_on_nul = false;
                }
                text_length = (size_t)(nul - chunk);
                for (size_t i = text_length + 1u; i < (size_t)count; i++) {
                    if (chunk[i] != '\0') {
                        chunk[text_length++] = chunk[i];
                    }
                }
            }
            if (!bx_text_buffer_append_span(
                    &captured,
                    chunk,
                    text_length
                )) {
                ash_diag_oom(shell);
                read_ok = false;
                break;
            }
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            ash_exec_error(shell, "read", errno);
            read_ok = false;
        }
        break;
    }
    close(pipe_fds[0]);
    if (!read_ok) {
        ash_job_abort(job);
        bx_text_buffer_destroy(&captured);
        return false;
    }

    int status;
    if (ash_job_wait(job, &status) != 0) {
        int error = errno;
        ash_job_abort(job);
        ash_exec_error(shell, "waitpid", error);
        bx_text_buffer_destroy(&captured);
        return false;
    }
    (void)ash_job_release(job);
    if (!ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX)) {
        ash_control_publish_status(shell, status);
    }
    while (captured.length != 0u &&
           captured.data[captured.length - 1u] == '\n') {
        captured.data[--captured.length] = '\0';
    }
    *output = bx_text_buffer_take(&captured);
    if (*output == NULL) {
        bx_text_buffer_destroy(&captured);
        return ash_diag_oom(shell);
    }
    *substitution_status = status;
    return true;
}

enum ash_command_build_result {
    ASH_COMMAND_BUILD_OK = 0,
    ASH_COMMAND_BUILD_SHELL_ERROR,
};

static enum ash_command_build_result ash_ast_add_redirection(
    struct ash_shell* shell,
    struct ash_command* command,
    const struct ash_redirection* redirection
) {
    int fd;
    switch (redirection->prefix.kind) {
        case ASH_REDIRECTION_PREFIX_DEFAULT:
            fd = (redirection->operator == ASH_TOKEN_LESS || redirection->operator == ASH_TOKEN_LESS_AND || redirection->operator == ASH_TOKEN_LESS_GREAT || redirection->operator == ASH_TOKEN_DLESS ||
                  redirection->operator == ASH_TOKEN_DLESS_DASH || redirection->operator == ASH_TOKEN_TLESS)
                     ? 0
                     : 1;
            break;
        case ASH_REDIRECTION_PREFIX_NUMBER:
            if (!ash_redirection_parse_fd(
                    shell,
                    redirection->prefix.text,
                    &fd
                )) {
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
            break;
        case ASH_REDIRECTION_PREFIX_VARIABLE:
            ash_diag(
                shell,
                "{%s}: IO-variable redirection is not implemented",
                redirection->prefix.text
            );
            return ASH_COMMAND_BUILD_SHELL_ERROR;
        default:
            ash_diag(shell, "invalid redirection prefix");
            return ASH_COMMAND_BUILD_SHELL_ERROR;
    }

    enum ash_redir_kind kind;
    bool redirect_stderr = false;
    switch (redirection->operator) {
        case ASH_TOKEN_DLESS:
        case ASH_TOKEN_DLESS_DASH: {
            if (redirection->here_document == NULL || redirection->here_document->state != ASH_HERE_DOCUMENT_COMPLETE) {
                ash_diag(shell, "incomplete here-document");
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
            if (redirection->here_document->body == NULL && redirection->here_document->body_length != 0u) {
                ash_diag(shell, "invalid here-document body");
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
            if (!ash_command_push_redir(shell, command, fd, ASH_REDIR_HERE_DOCUMENT, redirection->here_document->body != NULL ? redirection->here_document->body : "",
                                        redirection->here_document->body_length)) {
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
            command->redirs[command->redir_count - 1u].expand_here_document = !redirection->here_document->delimiter_quoted;
            command->redirs[command->redir_count - 1u].strip_here_document_tabs = redirection->here_document->strip_tabs;
            command->redirs[command->redir_count - 1u].body_location = redirection->here_document->body_location;
            if (redirection->here_document->delimiter_quoted && redirection->here_document->strip_tabs) {
                struct ash_redir* lowered = &command->redirs[command->redir_count - 1u];
                lowered->target_length = ash_here_document_normalize_span(lowered->target, lowered->target_length, true, true, true);
            }
            return ASH_COMMAND_BUILD_OK;
        }
        case ASH_TOKEN_TLESS:
            kind = ASH_REDIR_HERE_STRING;
            break;
        case ASH_TOKEN_LESS:
            kind = ASH_REDIR_IN;
            break;
        case ASH_TOKEN_GREAT:
            kind = ASH_REDIR_OUT;
            break;
        case ASH_TOKEN_CLOBBER:
            kind = ASH_REDIR_CLOBBER;
            break;
        case ASH_TOKEN_DGREAT:
            kind = ASH_REDIR_APPEND;
            break;
        case ASH_TOKEN_AND_GREAT:
            kind = ASH_REDIR_OUT;
            redirect_stderr = true;
            break;
        case ASH_TOKEN_AND_DGREAT:
            kind = ASH_REDIR_APPEND;
            redirect_stderr = true;
            break;
        case ASH_TOKEN_LESS_GREAT:
            kind = ASH_REDIR_READWRITE;
            break;
        case ASH_TOKEN_LESS_AND:
        case ASH_TOKEN_GREAT_AND:
            kind = ASH_REDIR_DUP;
            break;
        default:
            ash_diag(
                shell,
                "redirection not implemented: %s",
                ash_token_kind_name(redirection->operator)
            );
            return ASH_COMMAND_BUILD_SHELL_ERROR;
    }

    bool added = ash_command_push_redir(shell, command, fd, kind, "", 0u);
    if (added) {
        command->redirs[command->redir_count - 1u].target_word = &redirection->target.syntax;
    }
    if (added && redirect_stderr) {
        /*
         * Bash defines &> and &>> as an ordered stdout redirection followed
         * by 2>&1. Normalize to those existing mechanics so open, rollback,
         * and noclobber behavior retain one implementation.
         */
        added = ash_command_push_redir(
            shell,
            command,
            2,
            ASH_REDIR_DUP,
            "1",
            1u
        );
    }
    return added ?
        ASH_COMMAND_BUILD_OK : ASH_COMMAND_BUILD_SHELL_ERROR;
}

static enum ash_command_build_result ash_ast_simple_to_command(struct ash_shell* shell, const struct ash_ast* node, struct ash_command* command) {
    ash_command_init(command);
    bool declaration_utility = false;
    struct ash_command_prefix prefix = {0};
    for (size_t i = 0u; i < node->value.simple.count; i++) {
        const struct ash_simple_item* item = &node->value.simple.items[i];
        if (item->kind != ASH_SIMPLE_WORD) {
            continue;
        }
        if (declaration_utility && ash_word_is_assignment(&item->value.word.syntax)) {
            char* text = NULL;
            bool expanded = ash_expand(shell, &item->value.word.syntax, ASH_EXPANSION_DECLARATION, &text, &command->substitution_status);
            if (!expanded || !ash_command_take_word(shell, command, &text)) {
                free(text);
                ash_command_destroy(command);
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
            continue;
        }
        struct ash_expanded_fields fields;
        if (!ash_expand_argument(
                shell,
                &item->value.word.syntax,
                &fields,
                &command->substitution_status
            )) {
            ash_command_destroy(command);
            return ASH_COMMAND_BUILD_SHELL_ERROR;
        }
        for (size_t j = 0u; j < fields.count; j++) {
            if (!ash_command_take_word(
                    shell,
                    command,
                    &fields.values[j]
                )) {
                ash_expanded_fields_destroy(&fields);
                ash_command_destroy(command);
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
            size_t index = command->word_count - 1u;
            ash_command_prefix_add(shell, &prefix, command->words[index], index);
        }
        declaration_utility = !prefix.via_builtin && ash_command_resolution_is_declaration_utility(&prefix.target);
        ash_expanded_fields_destroy(&fields);
    }
    for (size_t i = 0u; i < node->value.simple.count; i++) {
        const struct ash_simple_item* item = &node->value.simple.items[i];
        if (item->kind == ASH_SIMPLE_REDIRECTION) {
            enum ash_command_build_result result =
                ash_ast_add_redirection(
                    shell,
                    command,
                    &item->value.redirection
                );
            if (result != ASH_COMMAND_BUILD_OK) {
                ash_command_destroy(command);
                return result;
            }
            continue;
        }

        if (item->kind == ASH_SIMPLE_ASSIGNMENT) {
            bool added = ash_command_push_assignment(
                shell,
                command,
                &item->value.word.syntax
            );
            if (!added) {
                ash_command_destroy(command);
                return ASH_COMMAND_BUILD_SHELL_ERROR;
            }
        }
    }
    return ASH_COMMAND_BUILD_OK;
}

static enum ash_command_build_result
ash_ast_trailing_redirections_to_command(
    struct ash_shell* shell,
    const struct ash_ast* node,
    struct ash_command* command
) {
    ash_command_init(command);
    for (size_t i = 0u; i < node->trailing_redirection_count; i++) {
        enum ash_command_build_result result =
            ash_ast_add_redirection(
                shell,
                command,
                &node->trailing_redirections[i]
            );
        if (result != ASH_COMMAND_BUILD_OK) {
            ash_command_destroy(command);
            return result;
        }
    }
    return ASH_COMMAND_BUILD_OK;
}

static int ash_command_build_status(
    enum ash_command_build_result result
) {
    return result == ASH_COMMAND_BUILD_OK ? 0 : 2;
}

static int ash_errexit_status(struct ash_shell* shell, int status) {
    status = ash_dispatch_signal_traps(shell, status);
    if (status != 0 && (shell->options & ASH_SHELL_OPTION_ERREXIT) != 0u && !shell->errexit_suppressed && !shell->should_exit && !ash_control_pending(shell)) {
        shell->should_exit = true;
        shell->requested_exit_status = status;
        ash_trap_exit_override_status(shell);
        status = ash_finish_execution(shell, status);
    }
    return status;
}

static int ash_execute_ast_ignoring_errexit(struct ash_shell* shell, const struct ash_ast* node, bool ignore) {
    bool saved = shell->errexit_suppressed;
    shell->errexit_suppressed = saved || ignore;
    int status = ash_execute_ast(shell, node);
    shell->errexit_suppressed = saved;
    return status;
}

static int ash_execute_ast_simple(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    struct ash_command command;
    enum ash_command_build_result build = ash_ast_simple_to_command(
        shell,
        node,
        &command
    );
    if (build != ASH_COMMAND_BUILD_OK) {
        return ash_command_build_status(build);
    }
    int status = ash_execute_command(shell, &command);
    ash_command_destroy(&command);
    return status;
}

struct ash_subshell_child_context {
    struct ash_shell* shell;
    const struct ash_ast* node;
};

static void ash_enter_subshell_body(struct ash_shell* shell) {
    if (shell->input_stack != NULL)
        shell->input_stack->subshell_body = true;
}

static int ash_subshell_child_main(void* user_data) {
    struct ash_subshell_child_context* context = user_data;
    ash_detach_for_redirections(context->shell, context->node->trailing_redirection_count);
    struct ash_command redirections;
    enum ash_command_build_result build =
        ash_ast_trailing_redirections_to_command(
            context->shell,
            context->node,
            &redirections
        );
    if (build != ASH_COMMAND_BUILD_OK) {
        return ash_finish_execution(context->shell, ash_command_build_status(build));
    }
    struct ash_redirection_transaction saved;
    ash_redirection_transaction_init(&saved);
    if (ash_redirection_transaction_apply(
            context->shell,
            &redirections,
            &saved
        ) != 0) {
        ash_command_destroy(&redirections);
        return ash_finish_execution(context->shell, 1);
    }
    ash_command_destroy(&redirections);
    context->shell->forked_execution = ASH_PROCESS_FORKED_SHELL;
    ash_enter_subshell_body(context->shell);
    int status = ash_execute_ast(
        context->shell,
        context->node->value.group.body
    );
    status = ash_redirection_transaction_commit(context->shell, &saved) == 0 ? status : 1;
    return ash_finish_execution(context->shell, status);
}

static int ash_execute_ast_compound(struct ash_shell* shell, const struct ash_ast* node, bool fork_root, int (*body)(struct ash_shell*, const struct ash_ast*)) {
    struct ash_redirection_transaction saved;
    bool redirected = node->trailing_redirection_count != 0u;
    if (redirected) {
        struct ash_command redirections;
        enum ash_command_build_result build = ash_ast_trailing_redirections_to_command(shell, node, &redirections);
        if (build != ASH_COMMAND_BUILD_OK) {
            return ash_errexit_status(shell, ash_command_build_status(build));
        }
        ash_redirection_transaction_init(&saved);
        if (ash_redirection_transaction_apply(shell, &redirections, &saved) != 0) {
            ash_command_destroy(&redirections);
            return ash_errexit_status(shell, 1);
        }
        ash_command_destroy(&redirections);
        shell->exit_trap_defer_depth++;
    }
    if (fork_root)
        ash_enter_subshell_body(shell);
    int status = body(shell, node);
    if (!redirected)
        return status;
    status = ash_redirection_transaction_rollback(shell, &saved) == 0 ? status : ash_errexit_status(shell, 1);
    shell->exit_trap_defer_depth--;
    return shell->should_exit ? ash_finish_execution(shell, status) : status;
}

static int ash_execute_ast_group_body(struct ash_shell* shell, const struct ash_ast* node) {
    return ash_execute_ast(shell, node->value.group.body);
}

static int ash_execute_ast_subshell(struct ash_shell* shell, const struct ash_ast* node) {
    struct ash_subshell_child_context context = {.shell = shell, .node = node};
    return ash_run_foreground_child(shell, ASH_JOB_FOREGROUND_COMMAND, ASH_PROCESS_SUBSHELL, ash_subshell_child_main, &context, NULL);
}

static int ash_execute_ast_context(struct ash_shell* shell, const struct ash_ast* node, bool fork_root);

struct ash_pipeline_child_context {
    struct ash_shell* shell;
    const struct ash_ast* command;
    int previous_read;
    int pipe_read;
    int pipe_write;
    bool pipe_stderr;
};

static int ash_pipeline_child_main(void* user_data) {
    struct ash_pipeline_child_context* context = user_data;
    ash_shell_context_detach_after_fork(context->shell);
    if (context->pipe_read >= 0) {
        close(context->pipe_read);
    }
    int pipe_write = context->pipe_write;
    /* Preserve the output source before replacing stdin. */
    if (context->previous_read >= 0 && pipe_write == STDIN_FILENO) {
        pipe_write = bx_fd_dup_cloexec_min(pipe_write, STDERR_FILENO + 1);
        if (pipe_write < 0) {
            ash_exec_error(context->shell, "fcntl", errno);
            return 1;
        }
        close(context->pipe_write);
    }
    if (context->previous_read >= 0 && ash_child_move_fd(context->shell, context->previous_read, STDIN_FILENO) != 0) {
        return 1;
    }
    if (pipe_write >= 0) {
        if (ash_child_move_fd(context->shell, pipe_write, STDOUT_FILENO) != 0) {
            return 1;
        }
        if (context->pipe_stderr && bx_fd_dup2_exact(STDOUT_FILENO, STDERR_FILENO) < 0) {
            ash_exec_error(context->shell, "dup2", errno);
            return 1;
        }
    }
    context->shell->should_exit = false;
    /* The pipeline stage inherits the enclosing function frames and scopes. */
    context->shell->control = (struct ash_control_state){.function_depth = context->shell->control.function_depth};
    int status = ash_execute_ast_context(context->shell, context->command, true);
    return ash_finish_execution(context->shell, status);
}

static int ash_execute_ast_pipeline_forked(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    size_t command_count = node->value.pipeline.count;
    struct ash_job* job = ash_job_create(shell, ASH_JOB_PIPELINE, true);
    if (job == NULL) {
        ash_diag_oom(shell);
        return 1;
    }

    int previous_read = -1;
    for (size_t i = 0u; i < command_count; i++) {
        int pipe_fds[2] = {-1, -1};
        if (i + 1u < command_count &&
            bx_fd_pipe_cloexec(pipe_fds) != 0) {
            int error = errno;
            if (previous_read >= 0) {
                close(previous_read);
            }
            ash_job_abort(job);
            ash_exec_error(shell, "pipe", error);
            return 1;
        }

        struct ash_pipeline_child_context context = {
            .shell = shell,
            .command = node->value.pipeline.commands[i],
            .previous_read = previous_read,
            .pipe_read = pipe_fds[0],
            .pipe_write = pipe_fds[1],
            .pipe_stderr = i + 1u < command_count &&
                node->value.pipeline.operators[i] ==
                    ASH_PIPE_STDOUT_STDERR,
        };
        size_t process_index;
        if (ash_job_start_process(
                job,
                ASH_PROCESS_PIPELINE_MEMBER,
                ash_pipeline_child_main,
                &context,
                NULL,
                &process_index
            ) != 0) {
            int error = errno;
            if (previous_read >= 0) {
                close(previous_read);
            }
            if (pipe_fds[0] >= 0) {
                close(pipe_fds[0]);
                close(pipe_fds[1]);
            }
            ash_job_abort(job);
            ash_exec_error(shell, "fork", error);
            return 1;
        }
        (void)process_index;
        if (previous_read >= 0) {
            close(previous_read);
        }
        if (pipe_fds[1] >= 0) {
            close(pipe_fds[1]);
        }
        previous_read = pipe_fds[0];
    }
    if (previous_read >= 0) {
        close(previous_read);
    }

    if (!ash_job_commit(job, ASH_JOB_PRIVATE)) {
        ash_job_abort(job);
        ash_exec_error(shell, "child registration", EINVAL);
        return 1;
    }
    int status;
    if (ash_job_wait(job, &status) != 0) {
        int error = errno;
        ash_job_abort(job);
        ash_exec_error(shell, "waitpid", error);
        return 1;
    }
    (void)ash_job_release(job);
    return status;
}

static int ash_execute_ast_pipeline(struct ash_shell* shell, const struct ash_ast* node, bool fork_root) {
    /* ! still suppresses errexit in a background pipeline, but Bash wait
     * reports the job's status, not its foreground logical negation. */
    bool invert_status = node->value.pipeline.negated && !(fork_root && ash_default_bash_mode(shell));
    bool saved = shell->errexit_suppressed;
    shell->errexit_suppressed = saved || node->value.pipeline.negated;
    int status;
    if (node->value.pipeline.count == 1u) {
        status = ash_execute_ast_context(shell, node->value.pipeline.commands[0], fork_root);
    }
    else {
        status = ash_execute_ast_pipeline_forked(shell, node);
    }
    shell->errexit_suppressed = saved;
    if (!node->value.pipeline.negated && node->value.pipeline.count > 1u) {
        (void)ash_errexit_status(shell, status);
    }

    return invert_status ? (status == 0 ? 1 : 0) : status;
}

static bool ash_execution_suppressed(const struct ash_shell* shell) {
    return ash_shell_options_noexec(
        shell->options,
        ash_shell_policy_has(
            &shell->policy,
            ASH_SHELL_POLICY_INTERACTIVE
        )
    );
}

static int ash_execute_ast_and_or(struct ash_shell* shell, const struct ash_ast* node, bool fork_root) {
    /* A singleton is only a parser wrapper; the job's command owns setup.
     * A background &&/|| list instead executes its operands inside its body. */
    if (fork_root && node->value.and_or.count > 1u)
        ash_enter_subshell_body(shell);
    int status = shell->last_status;
    for (size_t i = 0u;
         i < node->value.and_or.count && !ash_execution_suppressed(shell);
         i++) {
        if (i != 0u) {
            enum ash_and_or_operator operator =
                node->value.and_or.operators[i - 1u];
            if ((operator == ASH_AND_IF && status != 0) ||
                (operator == ASH_OR_IF && status == 0)) {
                continue;
            }
        }
        const struct ash_ast* pipeline = node->value.and_or.pipelines[i];
        status = fork_root && node->value.and_or.count == 1u ? ash_execute_ast_context(shell, pipeline, true) : ash_execute_ast_ignoring_errexit(shell, pipeline, i + 1u < node->value.and_or.count);
        ash_control_publish_status(shell, status);
        if (shell->should_exit || ash_control_pending(shell)) {
            break;
        }
    }
    return status;
}

struct ash_async_child_context {
    struct ash_shell* shell;
    const struct ash_ast* command;
};

static int ash_async_child_main(void* user_data) {
    struct ash_async_child_context* context = user_data;
    ash_shell_context_detach_after_fork(context->shell);
    if ((context->shell->options & ASH_SHELL_OPTION_MONITOR) == 0u) {
        int null_fd = bx_fd_open_cloexec(
            "/dev/null",
            O_RDONLY,
            0
        );
        if (null_fd < 0) {
            ash_exec_error(context->shell, "/dev/null", errno);
            return 1;
        }
        if (ash_child_move_fd(context->shell, null_fd, STDIN_FILENO) != 0) {
            return 1;
        }
    }
    context->shell->should_exit = false;
    int status = ash_execute_ast_context(context->shell, context->command, true);
    return ash_finish_execution(context->shell, status);
}

static int ash_execute_ast_async(
    struct ash_shell* shell,
    const struct ash_ast* command
) {
    if ((shell->options & ASH_SHELL_OPTION_MONITOR) == 0u) {
        /* Keep child-only ignores out of the inherited trap baseline. */
        int error = ash_trap_signals_init(shell);
        if (error != 0) {
            ash_exec_error(shell, "signal setup", error);
            return 1;
        }
    }
    struct ash_job* job = ash_job_create(shell, ASH_JOB_ASYNC, false);
    if (job == NULL) {
        ash_diag_oom(shell);
        return 1;
    }
    struct ash_async_child_context context = {
        .shell = shell,
        .command = command,
    };
    size_t process_index;
    if (ash_job_start_process(
            job,
            ASH_PROCESS_ASYNC_COMMAND,
            ash_async_child_main,
            &context,
            NULL,
            &process_index
        ) != 0) {
        int error = errno;
        ash_job_abort(job);
        ash_exec_error(shell, "fork", error);
        return 1;
    }
    (void)process_index;
    if (!ash_job_commit(job, ASH_JOB_PUBLISHED)) {
        ash_job_abort(job);
        ash_exec_error(shell, "child registration", EINVAL);
        return 1;
    }
    shell->last_async_pid = ash_job_last_pid(job);
    return 0;
}

static int ash_execute_ast_list(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    int status = shell->last_status;
    for (size_t i = 0u;
         i < node->value.list.count && !ash_execution_suppressed(shell);
         i++) {
        const struct ash_list_entry* entry = &node->value.list.entries[i];
        status = entry->asynchronous ?
            ash_execute_ast_async(shell, entry->command) :
            ash_execute_ast(shell, entry->command);
        ash_control_publish_status(shell, status);
        if (shell->should_exit || ash_control_pending(shell)) {
            break;
        }
    }
    return status;
}

static int ash_execute_ast_if(struct ash_shell* shell, const struct ash_ast* node) {
    struct ash_execution_location_guard location_guard = {0};
    int status;
    for (;;) {
        status = ash_execute_ast_ignoring_errexit(shell, node->value.conditional.condition, true);
        if (shell->should_exit || ash_control_pending(shell)) {
            break;
        }
        if (status == 0) {
            status = ash_execute_ast(shell, node->value.conditional.then_branch);
            break;
        }
        node = node->value.conditional.else_branch;
        if (node == NULL) {
            status = 0;
            break;
        }
        if (node->kind != ASH_AST_IF || node->trailing_redirection_count != 0u) {
            status = ash_execute_ast(shell, node);
            break;
        }
        /* Flat elif arms share the enclosing if's redirection transaction. */
        status = ash_dispatch_signal_traps(shell, shell->last_status);
        if (shell->should_exit || ash_control_pending(shell)) {
            break;
        }
        if (ash_execution_suppressed(shell)) {
            status = 0;
            break;
        }
        if (location_guard.active) {
            ash_execution_location_leave(shell, &location_guard);
        }
        ash_execution_location_enter(shell, node->location, &location_guard);
    }
    if (location_guard.active) {
        ash_execution_location_leave(shell, &location_guard);
    }
    return status;
}

static int ash_execute_ast_loop(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    int status = 0;
    ash_control_enter_loop(shell);
    while (!shell->should_exit && !ash_execution_suppressed(shell)) {
        int condition = ash_execute_ast_ignoring_errexit(shell, node->value.loop.condition, true);
        if (shell->should_exit || ash_execution_suppressed(shell)) {
            break;
        }
        if (ash_control_pending(shell)) {
            enum ash_loop_control control = ash_control_consume_loop(shell);
            if (control == ASH_LOOP_CONTROL_CONTINUE) {
                continue;
            }
            break;
        }
        bool run = (node->kind == ASH_AST_WHILE) ?
            condition == 0 : condition != 0;
        if (!run) {
            break;
        }
        status = ash_execute_ast(shell, node->value.loop.body);
        if (ash_control_pending(shell)) {
            enum ash_loop_control control = ash_control_consume_loop(shell);
            if (control == ASH_LOOP_CONTROL_CONTINUE) {
                continue;
            }
            break;
        }
    }
    ash_control_leave_loop(shell);
    return status;
}

static int ash_execute_ast_for(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    struct ash_expanded_fields fields = {0};
    struct ash_positional_frame positionals = {0};
    char* const* items;
    size_t count;
    int status = 0;
    if (node->value.for_loop.explicit_words) {
        /* Finish expanding the list before assigning the first loop value. */
        for (size_t i = 0u; i < node->value.for_loop.word_count; i++) {
            if (shell->should_exit || ash_execution_suppressed(shell) || ash_control_pending(shell)) {
                goto out;
            }
            if (!ash_expand_argument_append(shell, &node->value.for_loop.words[i].syntax, &fields)) {
                status = 2;
                goto out;
            }
        }
        items = fields.values;
        count = fields.count;
    }
    else {
        if (!ash_expand_positional_snapshot(shell, &positionals)) {
            status = 2;
            goto out;
        }
        items = positionals.values;
        count = positionals.count;
    }
    ash_control_enter_loop(shell);
    for (size_t i = 0u; i < count && !shell->should_exit && !ash_execution_suppressed(shell) && !ash_control_pending(shell); i++) {
        char* const words[] = {"for", node->value.for_loop.name, "in", items[i]};
        if (!ash_trace_words(shell, words, sizeof(words) / sizeof(words[0])) || !ash_var_set(shell, node->value.for_loop.name, items[i], false)) {
            status = 2;
            break;
        }
        status = ash_execute_ast(shell, node->value.for_loop.body);
        if (ash_control_pending(shell) && ash_control_consume_loop(shell) != ASH_LOOP_CONTROL_CONTINUE) {
            break;
        }
    }
    ash_control_leave_loop(shell);
out:
    ash_expanded_fields_destroy(&fields);
    ash_positional_frame_destroy(&positionals);
    return status;
}

static int ash_execute_ast_case_body(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    char* subject = NULL;
    if (!ash_expand(shell, &node->value.case_command.subject.syntax, ASH_EXPANSION_COMPARISON, &subject, NULL)) {
        return 2;
    }

    char* const words[] = {"case", subject, "in"};
    if (!ash_trace_words(shell, words, sizeof(words) / sizeof(words[0]))) {
        free(subject);
        return 2;
    }

    int status = 0;
    bool falling_through = false;
    for (size_t i = 0u;
         i < node->value.case_command.clause_count;
         i++) {
        const struct ash_case_clause* clause =
            &node->value.case_command.clauses[i];
        bool clause_matched = falling_through;
        for (size_t j = 0u; !falling_through && j < clause->pattern_count; j++) {
            if (!ash_expand_case_pattern(
                    shell,
                    &clause->patterns[j].syntax,
                    subject,
                    &clause_matched
                )) {
                free(subject);
                return 2;
            }
            if (clause_matched) {
                break;
            }
        }
        if (!clause_matched) {
            continue;
        }
        if (clause->body->value.list.count != 0u) {
            status = ash_execute_ast(shell, clause->body);
        }
        else if (ash_shell_policy_is_bash(&shell->policy)) {
            /* An empty matched clause contributes zero to the case result,
             * without executing a command or changing $? for the next body. */
            status = 0;
        }
        if (clause->terminator == ASH_CASE_TERMINATE || shell->should_exit || ash_execution_suppressed(shell) || ash_control_pending(shell)) {
            break;
        }
        falling_through = clause->terminator == ASH_CASE_FALL_THROUGH;
    }
    free(subject);
    return status;
}

static int ash_execute_regex(struct ash_shell* shell, const struct ash_word* right, const char* value) {
    char* pattern = NULL;
    if (!ash_expand(shell, right, ASH_EXPANSION_REGEX, &pattern, NULL))
        return 2;
    regex_t regex;
    int error = regcomp(&regex, pattern, REG_EXTENDED);
    free(pattern);
    if (error != 0) {
        char message[128];
        regerror(error, &regex, message, sizeof(message));
        ash_diag(shell, "conditional regex: %s", message);
        return 2;
    }
    regmatch_t matches[65];
    if (regex.re_nsub >= sizeof(matches) / sizeof(matches[0])) {
        regfree(&regex);
        ash_diag(shell, "conditional regex: too many capture groups");
        return 2;
    }
    size_t count = regex.re_nsub + 1u;
    error = regexec(&regex, value, count, matches, 0);
    regfree(&regex);
    if (error != 0 && error != REG_NOMATCH) {
        ash_diag(shell, "conditional regex: match failed");
        return 2;
    }
    struct ash_value captures;
    ash_value_init_indexed(&captures);
    int status = error == REG_NOMATCH ? 1 : 0;
    if (status == 0) {
        for (size_t i = 0; i < count; i++) {
            regoff_t begin = matches[i].rm_so, end = matches[i].rm_eo;
            char* item = begin < 0 ? strdup("") : strndup(value + begin, (size_t)(end - begin));
            bool stored = item != NULL && ash_value_indexed_set(&captures, i, item);
            free(item);
            if (!stored) {
                ash_diag_oom(shell);
                status = 2;
                break;
            }
        }
    }
    if (status < 2 && !ash_var_take_rematch(shell, &captures))
        status = 2;
    ash_value_destroy(&captures);
    return status;
}

static int ash_condition_unary_status(struct ash_shell* shell, enum ash_condition_unary_operator op, const char* value) {
    struct stat st;
    switch (op) {
        case ASH_CONDITION_STRING_EMPTY: return *value != '\0';
        case ASH_CONDITION_STRING_NONEMPTY: return *value == '\0';
        case ASH_CONDITION_FILE_DIRECTORY: return stat(value, &st) != 0 || !S_ISDIR(st.st_mode);
        case ASH_CONDITION_FILE_TERMINAL: {
            char* end;
            errno = 0;
            intmax_t fd = strtoimax(value, &end, 10);
            if (errno == ERANGE || end == value || end[strspn(end, " \t\n\r\v\f")] != '\0') {
                ash_diag(shell, "[[: %s: integer expected", value);
                return 2;
            }
            return fd < 0 || fd > INT_MAX || !ash_terminal_fd_attached((int)fd);
        }
        default: return 2;
    }
}

static bool ash_condition_number(struct ash_shell* shell, const char* text, long* number) {
    struct ash_arithmetic_error error;
    if (ash_arithmetic_evaluate(shell, text, strlen(text), number, &error))
        return true;
    ash_arithmetic_command_error(shell, "[[", text, &error);
    return false;
}

static int ash_condition_compare(struct ash_shell* shell, enum ash_condition_binary_operator op,
                                 const char* left, const char* right) {
    if (op == ASH_CONDITION_STRING_BEFORE || op == ASH_CONDITION_STRING_AFTER) {
        int order = strcoll(left, right);
        return op == ASH_CONDITION_STRING_BEFORE ? order >= 0 : order <= 0;
    }
    if (op == ASH_CONDITION_FILE_SAME) {
        struct stat a, b;
        return stat(left, &a) != 0 || stat(right, &b) != 0 || !bx_same_file(&a, &b);
    }
    long a, b;
    if (!ash_condition_number(shell, left, &a) || !ash_condition_number(shell, right, &b))
        return 1;
    switch (op) {
        case ASH_CONDITION_ARITHMETIC_EQUAL: return a != b;
        case ASH_CONDITION_ARITHMETIC_NOT_EQUAL: return a == b;
        case ASH_CONDITION_ARITHMETIC_LESS: return a >= b;
        case ASH_CONDITION_ARITHMETIC_LESS_EQUAL: return a > b;
        case ASH_CONDITION_ARITHMETIC_GREATER: return a <= b;
        case ASH_CONDITION_ARITHMETIC_GREATER_EQUAL: return a < b;
        default: return 2;
    }
}

static int ash_execute_condition(struct ash_shell* shell, const struct ash_condition* condition) {
    int status;
    const struct ash_word* word;
    switch (condition->kind) {
        case ASH_CONDITION_NOT:
            status = ash_execute_condition(shell, condition->value.branches.left);
            return shell->should_exit || ash_control_pending(shell) ? status : !status;
        case ASH_CONDITION_GROUP:
            return ash_execute_condition(shell, condition->value.branches.left);
        case ASH_CONDITION_AND:
        case ASH_CONDITION_OR:
            status = ash_execute_condition(shell, condition->value.branches.left);
            if ((status == 0) != (condition->kind == ASH_CONDITION_AND) ||
                shell->should_exit || ash_control_pending(shell))
                return status;
            return ash_execute_condition(shell, condition->value.branches.right);
        case ASH_CONDITION_WORD:
            word = &condition->value.word.syntax;
            break;
        case ASH_CONDITION_UNARY:
            word = &condition->value.unary.operand.syntax;
            break;
        case ASH_CONDITION_BINARY:
            word = &condition->value.binary.left.syntax;
            break;
        default:
            return 2;
    }
    char* value = NULL;
    if (!ash_expand(shell, word, ASH_EXPANSION_COMPARISON, &value, NULL))
        return 2;
    if (condition->kind == ASH_CONDITION_BINARY &&
        condition->value.binary.operator == ASH_CONDITION_STRING_REGEX) {
        status = ash_execute_regex(shell, &condition->value.binary.right.syntax, value);
    }
    else if (condition->kind == ASH_CONDITION_BINARY &&
             (condition->value.binary.operator == ASH_CONDITION_STRING_PATTERN ||
              condition->value.binary.operator == ASH_CONDITION_STRING_NOT_PATTERN)) {
        bool matched;
        if (!ash_expand_conditional_pattern(shell, &condition->value.binary.right.syntax, value, &matched))
            status = 2;
        else
            status = condition->value.binary.operator == ASH_CONDITION_STRING_NOT_PATTERN ?
                matched : !matched;
    }
    else if (condition->kind == ASH_CONDITION_BINARY) {
        char* right = NULL;
        status = ash_expand(shell, &condition->value.binary.right.syntax, ASH_EXPANSION_COMPARISON, &right, NULL) ?
            ash_condition_compare(shell, condition->value.binary.operator, value, right) : 2;
        free(right);
    }
    else if (condition->kind == ASH_CONDITION_UNARY)
        status = ash_condition_unary_status(shell, condition->value.unary.operator, value);
    else
        status = *value == '\0';
    free(value);
    return status;
}

static int ash_execute_ast_conditional(struct ash_shell* shell, const struct ash_ast* node) {
    return ash_execute_condition(shell, node->value.conditional_command.root);
}

static int ash_execute_ast_function(
    struct ash_shell* shell,
    const struct ash_ast* node
) {
    return ash_function_define(
        shell,
        node->value.function.name,
        node->value.function.body,
        node->location
    ) ? 0 : 2;
}

static int ash_execute_ast_context(struct ash_shell* shell, const struct ash_ast* node, bool fork_root) {
    ash_shell_context_assert_invariants(shell);
    (void)ash_dispatch_signal_traps(shell, shell->last_status);
    if (shell->should_exit) {
        return shell->requested_exit_status;
    }
    if (ash_control_unit_discarded(shell)) {
        return shell->control.status;
    }
    if (ash_execution_suppressed(shell)) {
        return 0;
    }
    struct ash_source_location location = node->location;
    if (node->kind == ASH_AST_SIMPLE && node->value.simple.bash_site.line != 0u && ash_shell_policy_is_bash(&shell->policy))
        location = node->value.simple.bash_site;
    struct ash_execution_location_guard location_guard = {0};
    ash_execution_location_enter(shell, location, &location_guard);
    int status = 2;
    switch (node->kind) {
        case ASH_AST_SIMPLE:
            status = ash_errexit_status(shell, ash_execute_ast_simple(shell, node));
            break;
        case ASH_AST_LIST:
            status = ash_execute_ast_list(shell, node);
            break;
        case ASH_AST_AND_OR:
            status = ash_execute_ast_and_or(shell, node, fork_root);
            break;
        case ASH_AST_PIPELINE:
            status = ash_execute_ast_pipeline(shell, node, fork_root);
            break;
        case ASH_AST_SUBSHELL:
            status = ash_errexit_status(shell, ash_execute_ast_subshell(shell, node));
            break;
        case ASH_AST_BRACE_GROUP:
            status = ash_execute_ast_compound(shell, node, fork_root, ash_execute_ast_group_body);
            break;
        case ASH_AST_IF:
            status = ash_execute_ast_compound(shell, node, fork_root, ash_execute_ast_if);
            break;
        case ASH_AST_WHILE:
        case ASH_AST_UNTIL:
            status = ash_execute_ast_compound(shell, node, fork_root, ash_execute_ast_loop);
            break;
        case ASH_AST_FOR:
            status = ash_execute_ast_compound(shell, node, fork_root, ash_execute_ast_for);
            break;
        case ASH_AST_CASE:
            status = ash_execute_ast_compound(shell, node, fork_root, ash_execute_ast_case_body);
            break;
        case ASH_AST_FUNCTION:
            status = ash_execute_ast_function(shell, node);
            break;
        case ASH_AST_CONDITIONAL_COMMAND:
            status = ash_errexit_status(shell, ash_execute_ast_compound(shell, node, fork_root, ash_execute_ast_conditional));
            break;
        case ASH_AST_ARITHMETIC_COMMAND:
        case ASH_AST_C_STYLE_FOR:
        case ASH_AST_SELECT:
        case ASH_AST_TIME:
        case ASH_AST_COPROC:
            ash_diag(shell, "shell construct is not implemented");
            status = 2;
            break;
    }
    ash_execution_location_leave(shell, &location_guard);
    status = ash_dispatch_signal_traps(shell, status);
    ash_shell_context_assert_invariants(shell);
    return shell->should_exit ? shell->requested_exit_status :
        ash_control_unit_discarded(shell) ? shell->control.status : status;
}

int ash_execute_ast(struct ash_shell* shell, const struct ash_ast* node) {
    return ash_execute_ast_context(shell, node, false);
}

static void ash_print_usage(FILE* stream, const char* progname) {
    if (strcmp(progname, "bash") == 0) {
        fprintf(
            stream,
            "Usage:\t%s [GNU long option] [option] ...\n",
            progname
        );
        fprintf(
            stream,
            "\t%s [GNU long option] [option] script-file ...\n",
            progname
        );
    }
    else {
        fprintf(
            stream,
            "Usage: %s [--standalone-applets] [-aCefhilnpPsuvx] "
            "[-o option-name] [-c command] [script [arg ...]]\n",
            progname
        );
    }
}

static void ash_print_option_summary(
    FILE* stream,
    const char* progname
) {
    if (strcmp(progname, "bash") == 0) {
        fprintf(stream, "GNU long options:\n");
        fprintf(stream, "\t--help\n");
        fprintf(stream, "\t--init-file\n");
        fprintf(stream, "\t--login\n");
        fprintf(stream, "\t--noprofile\n");
        fprintf(stream, "\t--norc\n");
        fprintf(stream, "\t--rcfile\n");
        fprintf(stream, "\t--standalone-applets\n");
        fprintf(stream, "\t--verbose\n");
        fprintf(stream, "\t--version\n");
        fprintf(stream, "Shell options:\n");
        fprintf(
            stream,
            "\t-aCefhilnpPstuv or -c command or -o/+o option-name\n"
        );
    }
}

static void ash_print_help(FILE* stream, const char* progname) {
    ash_print_usage(stream, progname);
    fprintf(stream, "\n");
    fprintf(stream, "Minimal rescue shell applet.\n");
    fprintf(stream, "\n");
    fprintf(stream, "  -a           export variables assigned after enabling this option\n");
    fprintf(stream, "  -c command   run command string\n");
    fprintf(stream, "  -C           prevent output redirection from replacing files\n");
    fprintf(stream, "  -f           disable pathname expansion\n");
    fprintf(stream, "  -h           remember external command locations\n");
    fprintf(stream, "  -i           force interactive mode\n");
    fprintf(stream, "  -l           make the shell a login shell\n");
    fprintf(stream, "  -n           parse without execution (ignored when interactive)\n");
    fprintf(stream, "  -p           enable privileged mode\n");
    fprintf(stream, "  -P           use physical directory paths by default\n");
    fprintf(stream, "  -s           read commands from stdin\n");
    if (strcmp(progname, "bash") == 0) {
        fprintf(stream, "  -t           exit after one top-level input unit\n");
    }
    fprintf(stream, "  -e           exit on unsuppressed command failure\n");
    fprintf(stream, "  -u           report unset parameters during expansion\n");
    fprintf(stream, "  -v           print shell input lines as read\n");
    if (strcmp(progname, "bash") == 0) {
        fprintf(stream, "  --init-file file\n");
        fprintf(stream, "  --login      make the shell a login shell\n");
        fprintf(stream, "  --noprofile  do not read login startup files\n");
        fprintf(stream, "  --rcfile file\n");
        fprintf(stream, "               read file instead of ~/.bashrc\n");
        fprintf(stream, "  --norc       do not read ~/.bashrc\n");
    }
    if (strcmp(progname, "bash") != 0)
        fprintf(stream, "  -x           trace simple commands, for iterations and case subjects to stderr (PS4 prefix)\n");
    const char* onecmd = strcmp(progname, "bash") == 0 ? "onecmd, " : "";
    fprintf(stream, "  -o option-name\n");
    fprintf(stream, "               set allexport, errexit, hashall, noclobber, noexec, noglob, nounset, %sphysical, pipefail, or %s\n", onecmd, strcmp(progname, "bash") == 0 ? "verbose" : "verbose/xtrace");
    fprintf(stream, "  +o option-name\n");
    fprintf(stream, "               clear allexport, errexit, hashall, noclobber, noexec, noglob, nounset, %sphysical, pipefail, or %s\n", onecmd, strcmp(progname, "bash") == 0 ? "verbose" : "verbose/xtrace");
    if (strcmp(progname, "bash") == 0) {
        fprintf(stream, "  --verbose    equivalent to -v\n");
    }
    fprintf(stream, "  --standalone-applets\n");
    fprintf(stream, "               prefer registered bx applets over PATH commands\n");
    fprintf(stream, "  --help       display this help and exit\n");
    fprintf(stream, "  --version    output version information and exit\n");
}

static void ash_print_version(const char* progname) {
    printf("%s (bx) %s\n", progname, BX_VERSION);
}

static int ash_report_invocation_error(
    const struct ash_invocation_error* error
) {
    if (!ash_invocation_error_valid(error)) {
        fprintf(stderr, "ash: invalid invocation arguments\n");
        return 2;
    }
    switch (error->kind) {
        case ASH_INVOCATION_ERROR_NONE:
            return 0;
        case ASH_INVOCATION_ERROR_INVALID_ARGUMENT:
            fprintf(stderr, "ash: invalid invocation arguments\n");
            return 2;
        case ASH_INVOCATION_ERROR_INVALID_SHORT_OPTION:
            fprintf(
                stderr,
                "%s: %c%c: invalid option\n",
                error->progname,
                error->sign,
                error->option
            );
            ash_print_usage(stderr, error->progname);
            ash_print_option_summary(stderr, error->progname);
            return 2;
        case ASH_INVOCATION_ERROR_INVALID_LONG_OPTION:
            fprintf(
                stderr,
                "%s: %s: invalid option\n",
                error->progname,
                error->argument
            );
            ash_print_usage(stderr, error->progname);
            ash_print_option_summary(stderr, error->progname);
            return 2;
        case ASH_INVOCATION_ERROR_INVALID_OPTION_NAME:
            fprintf(
                stderr,
                "%s: line 0: %s: %s: invalid option name\n",
                error->progname,
                error->progname,
                error->argument
            );
            return 2;
        case ASH_INVOCATION_ERROR_INVALID_SHOPT_NAME:
            fprintf(
                stderr,
                "%s: line 0: %s: invalid shell option name\n",
                error->progname,
                error->argument
            );
            return 2;
        case ASH_INVOCATION_ERROR_MISSING_COMMAND:
            fprintf(
                stderr,
                "%s: -c: option requires an argument\n",
                error->progname
            );
            return 2;
        case ASH_INVOCATION_ERROR_MISSING_LONG_OPTION_ARGUMENT:
            fprintf(
                stderr,
                "%s: %s: option requires an argument\n",
                error->progname,
                error->argument
            );
            return 2;
    }
    fprintf(stderr, "ash: invalid invocation arguments\n");
    return 2;
}

static int ash_prepare_stdin(bool terminal) {
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    if (flags < 0)
        return errno == EBADF ? 0 : errno;
    if ((flags & O_NONBLOCK) == 0 || (flags & O_ACCMODE) == O_WRONLY)
        return 0;
    if (!terminal) {
        struct stat st;
        if (fstat(STDIN_FILENO, &st) != 0)
            return errno;
        if (!S_ISFIFO(st.st_mode))
            return 0;
    }
    /* POSIX sh leaves this change on the shared open file description. */
    return bx_fd_set_nonblocking(STDIN_FILENO, false) == 0 ? 0 : errno;
}

static int ash_run_invocation(const struct ash_invocation* invocation, const struct ash_privilege_plan* privilege, struct ash_locale_scope* locale) {
    const char* progname = invocation->progname;
    struct ash_interactive_state interactive;
    if (!ash_interactive_state_resolve(
            invocation->input,
            invocation->force_interactive,
            ash_terminal_fd_attached(STDIN_FILENO),
            ash_terminal_fd_attached(STDERR_FILENO),
            &interactive
        )) {
        fprintf(stderr, "%s: invalid interactive startup state\n", progname);
        return 2;
    }
    uint32_t policy_flags = 0u;
    if (ash_interactive_state_enabled(&interactive)) {
        policy_flags |= ASH_SHELL_POLICY_INTERACTIVE;
    }
    if (invocation->login_shell) {
        policy_flags |= ASH_SHELL_POLICY_LOGIN;
    }
    if (invocation->standalone_applets) {
        policy_flags |= ASH_SHELL_POLICY_STANDALONE_APPLETS;
    }
    if (privilege->privileged) {
        policy_flags |= ASH_SHELL_POLICY_PRIVILEGED;
    }
    if (privilege->suppress_startup) {
        policy_flags |= ASH_SHELL_POLICY_STARTUP_SUPPRESSED;
    }
    struct ash_shell_policy policy;
    if (!ash_shell_policy_for_invocation(
            progname,
            policy_flags,
            &policy
        )) {
        fprintf(stderr, "%s: unsupported shell invocation\n", progname);
        return 2;
    }

    int self_executable_fd = -1;
    if (invocation->standalone_applets) {
        self_executable_fd = bx_self_exec_fd_dup();
        if (self_executable_fd < 0) {
            fprintf(
                stderr,
                "%s: standalone applets unavailable: %s\n",
                progname,
                strerror(errno != 0 ? errno : ENOENT)
            );
            return 2;
        }
    }

    struct ash_shell shell;
    struct ash_shopt_state shopt = invocation->shopt;
    if (ash_shell_policy_is_bash(&policy) && !invocation->expand_aliases_explicit && ash_shell_policy_expands_aliases_by_default(&policy))
        shopt.enabled |= ASH_SHOPT_EXPAND_ALIASES;
    const struct ash_shell_context_config context_config = {
        .progname = progname,
        .argv0 = invocation->argv0,
        .positional_values = invocation->positional_values,
        .positional_count = invocation->positional_count,
        .options = invocation->options,
        .shopt = shopt,
        .policy = policy,
        .interactive = interactive,
        .take_self_executable_fd = invocation->standalone_applets,
        .self_executable_fd = self_executable_fd,
        .shell_pid = getpid(),
        .command_substitution = ash_command_substitute,
    };
    if (!ash_shell_context_init(&shell, &context_config)) {
        if (self_executable_fd >= 0) {
            close(self_executable_fd);
        }
        fprintf(stderr, "%s: invalid shell context configuration\n", progname);
        return 2;
    }

    if (ash_shell_policy_has(&shell.policy, ASH_SHELL_POLICY_POSIX)) {
        int error = ash_prepare_stdin((interactive.terminal_attachments & ASH_TERMINAL_STANDARD_INPUT) != 0u);
        if (error != 0) {
            ash_exec_error(&shell, "standard input", error);
            ash_shell_context_release_owned(&shell);
            return 1;
        }
    }
    int signal_error = ash_traps_enter_signals(&shell);
    if (signal_error != 0) {
        ash_exec_error(&shell, "signal startup", signal_error);
        ash_shell_context_release_owned(&shell);
        return 1;
    }
    if (!ash_import_environment(&shell)) {
        ash_shell_context_release_owned(&shell);
        return 1;
    }
    shell.locale_scope = locale;
    if (ash_shell_policy_has(
            &shell.policy,
            ASH_SHELL_POLICY_INTERACTIVE
        ) &&
        !ash_var_exists(&shell, "PS1")) {
        if (!ash_var_set(
                &shell,
                "PS1",
                ash_input_default_prompt(),
                false
            )) {
            ash_shell_context_release_owned(&shell);
            return 1;
        }
    }

    enum ash_startup_outcome startup = ash_startup_execute(
        &shell,
        &invocation->startup
    );
    if (startup == ASH_STARTUP_FATAL) {
        int status = ash_finish_execution(&shell, 2);
        ash_shell_context_release_owned(&shell);
        return status;
    }

    int status = 0;
    if (startup == ASH_STARTUP_CONTINUE &&
        invocation->input == ASH_STARTUP_COMMAND_STRING) {
        status = ash_input_execute_string(
            &shell,
            ASH_INPUT_COMMAND_STRING,
            "-c",
            invocation->command_string,
            strlen(invocation->command_string)
        );
    }
    else if (startup == ASH_STARTUP_CONTINUE &&
             invocation->input == ASH_STARTUP_SCRIPT_FILE) {
        FILE* script;
        status = ash_input_open_main_script(&shell, invocation->script_path, &script);
        if (status != 0) {
            status = ash_finish_execution(&shell, status);
            ash_shell_context_release_owned(&shell);
            return status;
        }

        bool prompt = ash_interactive_state_should_prompt(
            &shell.interactive,
            ash_terminal_fd_attached(fileno(script))
        );
        status = ash_input_execute_stream(
            &shell,
            ASH_INPUT_SCRIPT_FILE,
            invocation->script_path,
            script,
            ASH_INPUT_TAKE_STREAM,
            prompt
        );
    }
    else if (startup == ASH_STARTUP_CONTINUE) {
        bool prompt = ash_interactive_state_should_prompt(
            &shell.interactive,
            false
        );
        status = ash_input_execute_stream(
            &shell,
            ash_interactive_state_enabled(&shell.interactive) ?
                ASH_INPUT_INTERACTIVE :
                ASH_INPUT_STDIN,
            "<stdin>",
            stdin,
            ASH_INPUT_BORROW_STREAM,
            prompt
        );
    }

    status = ash_finish_execution(&shell, status);

    ash_shell_context_release_owned(&shell);
    return status;
}

int bx_ash_main(int argc, char** argv) {
    struct ash_invocation invocation;
    struct ash_invocation_error invocation_error;
    if (!ash_invocation_parse(
            argc,
            argv,
            &invocation,
            &invocation_error
        )) {
        return ash_report_invocation_error(&invocation_error);
    }
    const char* progname = invocation.progname;
    struct ash_privilege_plan privilege;
    struct ash_credential_snapshot credentials =
        ash_credential_snapshot_current();
    if (!ash_privilege_plan_build(
            &credentials,
            invocation.privileged,
            &privilege
        ) ||
        !ash_privilege_plan_apply(&privilege)) {
        fprintf(
            stderr,
            "%s: cannot drop privileges: %s\n",
            progname,
            strerror(errno != 0 ? errno : EPERM)
        );
        return 2;
    }
    if (invocation.action == ASH_INVOCATION_HELP) {
        ash_print_help(stdout, progname);
        return 0;
    }
    if (invocation.action == ASH_INVOCATION_VERSION) {
        ash_print_version(progname);
        return 0;
    }

    struct ash_locale_scope locale = {0};
    int error = ash_locale_scope_enter(&locale);
    if (error != 0) {
        fprintf(stderr, "%s: locale startup: %s\n", progname, strerror(error));
        return 2;
    }
    int status = ash_run_invocation(&invocation, &privilege, &locale);
    error = ash_locale_scope_leave(&locale);
    if (error != 0) {
        fprintf(stderr, "%s: locale restoration: %s\n", progname, strerror(error));
        return 2;
    }
    return status;
}
