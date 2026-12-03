#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "applets/shell/ash/command.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/runtime_options.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/shopt.h"
#include "applets/shell/ash/shopt_builtin.h"
#include "bx/diag.h"

enum ash_shopt_output {
    ASH_SHOPT_OUTPUT_STATUS = 0,
    ASH_SHOPT_OUTPUT_REUSABLE,
    ASH_SHOPT_OUTPUT_QUIET,
};

static int ash_shopt_usage(struct ash_shell* shell) {
    ash_diag(
        shell,
        "shopt: usage: shopt [-pqsu] [-o] [optname ...]"
    );
    return 2;
}

static bool ash_shopt_write(
    enum ash_shopt_option option,
    bool enabled,
    enum ash_shopt_output output
) {
    const char* name = ash_shopt_name(option);
    if (name == NULL) {
        return false;
    }
    errno = 0;
    switch (output) {
        case ASH_SHOPT_OUTPUT_STATUS:
            return printf(
                "%-20s\t%s\n",
                name,
                enabled ? "on" : "off"
            ) >= 0;
        case ASH_SHOPT_OUTPUT_REUSABLE:
            return printf(
                "shopt -%c %s\n",
                enabled ? 's' : 'u',
                name
            ) >= 0;
        case ASH_SHOPT_OUTPUT_QUIET:
            return true;
    }
    return false;
}

static int ash_shopt_flush(struct ash_shell* shell) {
    int output_error = errno;
    if (fflush(stdout) == EOF && errno != 0) {
        output_error = errno;
    }
    if (ferror(stdout)) {
        clearerr(stdout);
        ash_diag(
            shell,
            "shopt: write error: %s",
            bx_strerror(output_error != 0 ? output_error : EIO)
        );
        return 1;
    }
    return 0;
}

struct ash_shopt_set_query {
    const char* name;
    bool only_enabled;
    bool only_disabled;
    bool found;
    bool enabled;
    enum ash_shopt_output output;
};

static bool ash_shopt_print_set_option(const char* name, bool enabled, void* context) {
    struct ash_shopt_set_query* query = context;
    if ((query->name != NULL && strcmp(name, query->name) != 0) || (query->only_enabled && !enabled) || (query->only_disabled && enabled))
        return true;
    query->found = true;
    query->enabled = enabled;
    if (query->output == ASH_SHOPT_OUTPUT_QUIET)
        return true;
    if (query->output == ASH_SHOPT_OUTPUT_REUSABLE)
        return printf("set %co %s\n", enabled ? '-' : '+', name) >= 0;
    return printf("%-20s\t%s\n", name, enabled ? "on" : "off") >= 0;
}

static int ash_shopt_set_options(struct ash_shell* shell, const struct ash_command* command, size_t operand, bool set, bool unset, enum ash_shopt_output output) {
    struct ash_shopt_set_query query = {.output = output};
    int status = 0;
    if (operand == command->word_count) {
        query.only_enabled = set;
        query.only_disabled = unset;
        if (!ash_runtime_options_visit(shell, ash_shopt_print_set_option, &query))
            return ash_shopt_flush(shell);
    }
    for (; operand < command->word_count; operand++) {
        const char* name = command->words[operand];
        if (set || unset) {
            enum ash_shell_option_result result = ash_runtime_option_set(shell, name, set);
            if (result == ASH_SHELL_OPTION_APPLIED)
                continue;
        }
        else {
            query.name = name;
            query.found = false;
            if (!ash_runtime_options_visit(shell, ash_shopt_print_set_option, &query))
                return ash_shopt_flush(shell);
            if (query.found) {
                if (!query.enabled)
                    status = 1;
                continue;
            }
        }
        ash_diag(shell, "shopt: %s: invalid option name", name);
        status = 1;
    }
    return ash_shopt_flush(shell) != 0 ? 1 : status;
}

int ash_shopt_builtin(struct ash_shell* shell, const struct ash_command* command) {
    bool set = false;
    bool unset = false;
    bool set_options = false;
    enum ash_shopt_output output = ASH_SHOPT_OUTPUT_STATUS;
    size_t operand = 1u;
    while (operand < command->word_count &&
           command->words[operand][0] == '-' &&
           command->words[operand][1] != '\0') {
        const char* argument = command->words[operand];
        if (strcmp(argument, "--") == 0) {
            operand++;
            break;
        }
        for (size_t i = 1u; argument[i] != '\0'; i++) {
            switch (argument[i]) {
                case 'o':
                    set_options = true;
                    break;
                case 'p':
                    if (output != ASH_SHOPT_OUTPUT_QUIET)
                        output = ASH_SHOPT_OUTPUT_REUSABLE;
                    break;
                case 'q':
                    output = ASH_SHOPT_OUTPUT_QUIET;
                    break;
                case 's':
                    set = true;
                    break;
                case 'u':
                    unset = true;
                    break;
                default:
                    return ash_shopt_usage(shell);
            }
        }
        operand++;
    }
    if (set && unset) {
        ash_diag(
            shell,
            "shopt: cannot set and unset shell options "
            "simultaneously"
        );
        return 1;
    }

    if (set_options)
        return ash_shopt_set_options(shell, command, operand, set, unset, output);

    bool named = operand != command->word_count;
    if (!named) {
        for (size_t i = 0u;; i++) {
            enum ash_shopt_option option = ash_shopt_implemented_at(i);
            if (option == 0u) {
                break;
            }
            bool enabled = ash_shopt_enabled(&shell->shopt, option);
            if ((set && !enabled) || (unset && enabled)) {
                continue;
            }
            if (!ash_shopt_write(option, enabled, set || unset ? ASH_SHOPT_OUTPUT_STATUS : output)) {
                return ash_shopt_flush(shell);
            }
        }
        return ash_shopt_flush(shell);
    }

    int status = 0;
    while (operand < command->word_count) {
        const char* name = command->words[operand++];
        enum ash_shopt_option option = ash_shopt_resolve(name);
        if (option == 0u) {
            ash_diag(
                shell,
                "shopt: %s: invalid shell option name",
                name
            );
            status = 1;
            continue;
        }

        if (set || unset) {
            enum ash_shopt_result result = ash_shopt_apply(
                &shell->shopt,
                option,
                set,
                shell->policy.personality
            );
            if (result != ASH_SHOPT_APPLIED) {
                ash_diag(
                    shell,
                    "shopt: %s: invalid shell option name",
                    name
                );
                status = 1;
            }
            continue;
        }

        bool enabled = ash_shopt_enabled(&shell->shopt, option);
        if (!ash_shopt_write(option, enabled, output)) {
            return ash_shopt_flush(shell);
        }
        if (!enabled) {
            status = 1;
        }
    }

    int write_status = ash_shopt_flush(shell);
    return write_status != 0 ? write_status : status;
}
