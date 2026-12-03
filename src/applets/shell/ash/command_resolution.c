#include <errno.h>
#include <stddef.h>
#include <string.h>

#include "applets/shell/ash/command_resolution.h"
#include "applets/shell/ash/functions.h"
#include "applets/shell/ash/shell_context.h"

struct ash_builtin_definition {
    const char* name;
    enum ash_builtin_kind builtin;
};

static const struct ash_builtin_definition ash_builtins[] = {
    {":", ASH_BUILTIN_COLON},
    {".", ASH_BUILTIN_DOT},
    {"alias", ASH_BUILTIN_ALIAS},
    {"break", ASH_BUILTIN_BREAK},
    {"builtin", ASH_BUILTIN_BUILTIN},
    {"continue", ASH_BUILTIN_CONTINUE},
    {"command", ASH_BUILTIN_COMMAND},
    {"declare", ASH_BUILTIN_DECLARE},
    {"typeset", ASH_BUILTIN_DECLARE},
    {"local", ASH_BUILTIN_LOCAL},
    {"eval", ASH_BUILTIN_EVAL},
    {"exec", ASH_BUILTIN_EXEC},
    {"exit", ASH_BUILTIN_EXIT},
    {"export", ASH_BUILTIN_EXPORT},
    {"getopts", ASH_BUILTIN_GETOPTS},
    {"hash", ASH_BUILTIN_HASH},
    {"kill", ASH_BUILTIN_KILL},
    {"let", ASH_BUILTIN_LET},
    {"read", ASH_BUILTIN_READ},
    {"readonly", ASH_BUILTIN_READONLY},
    {"return", ASH_BUILTIN_RETURN},
    {"set", ASH_BUILTIN_SET},
    {"shopt", ASH_BUILTIN_SHOPT},
    {"shift", ASH_BUILTIN_SHIFT},
    {"source", ASH_BUILTIN_SOURCE},
    {"times", ASH_BUILTIN_TIMES},
    {"trap", ASH_BUILTIN_TRAP},
    {"unset", ASH_BUILTIN_UNSET},
    {"unalias", ASH_BUILTIN_UNALIAS},
    {"cd", ASH_BUILTIN_CD},
    {"pwd", ASH_BUILTIN_PWD},
    {"umask", ASH_BUILTIN_UMASK},
    {"wait", ASH_BUILTIN_WAIT},
};

static enum ash_command_resolution_kind ash_builtin_resolution_kind(
    enum ash_builtin_kind builtin
) {
    switch (builtin) {
        case ASH_BUILTIN_COLON:
        case ASH_BUILTIN_DOT:
        case ASH_BUILTIN_EVAL:
        case ASH_BUILTIN_EXIT:
        case ASH_BUILTIN_EXPORT:
        case ASH_BUILTIN_READONLY:
        case ASH_BUILTIN_UNSET:
        case ASH_BUILTIN_EXEC:
        case ASH_BUILTIN_SET:
        case ASH_BUILTIN_BREAK:
        case ASH_BUILTIN_CONTINUE:
        case ASH_BUILTIN_RETURN:
        case ASH_BUILTIN_SHIFT:
        case ASH_BUILTIN_SOURCE:
        case ASH_BUILTIN_TIMES:
        case ASH_BUILTIN_TRAP:
            return ASH_COMMAND_SPECIAL_BUILTIN;
        case ASH_BUILTIN_DECLARE:
        case ASH_BUILTIN_LOCAL:
        case ASH_BUILTIN_ALIAS:
        case ASH_BUILTIN_BUILTIN:
        case ASH_BUILTIN_CD:
        case ASH_BUILTIN_COMMAND:
        case ASH_BUILTIN_GETOPTS:
        case ASH_BUILTIN_HASH:
        case ASH_BUILTIN_LET:
        case ASH_BUILTIN_KILL:
        case ASH_BUILTIN_READ:
        case ASH_BUILTIN_UNALIAS:
        case ASH_BUILTIN_UMASK:
        case ASH_BUILTIN_PWD:
        case ASH_BUILTIN_SHOPT:
        case ASH_BUILTIN_WAIT:
            return ASH_COMMAND_REGULAR_BUILTIN;
        case ASH_BUILTIN_INVALID:
            return ASH_COMMAND_INVALID;
    }
    return ASH_COMMAND_INVALID;
}

static const struct ash_builtin_definition* ash_builtin_find(const struct ash_shell* shell, const char* name) {
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0u;
         i < sizeof(ash_builtins) / sizeof(ash_builtins[0]);
         i++) {
        if (strcmp(name, ash_builtins[i].name) == 0) {
            enum ash_builtin_kind kind = ash_builtins[i].builtin;
            if ((kind == ASH_BUILTIN_BUILTIN || kind == ASH_BUILTIN_LET || kind == ASH_BUILTIN_DECLARE || kind == ASH_BUILTIN_LOCAL) && (shell == NULL || !ash_shell_policy_is_bash(&shell->policy)))
                return NULL;
            return &ash_builtins[i];
        }
    }
    return NULL;
}

static struct ash_command_resolution ash_builtin_resolution(
    const char* name,
    const struct ash_builtin_definition* definition
) {
    return (struct ash_command_resolution){
        .kind = ash_builtin_resolution_kind(definition->builtin),
        .command_name = name,
        .target.builtin = definition->builtin,
    };
}

struct ash_command_resolution ash_command_resolution_function(
    const char* name,
    const struct ash_function* function
) {
    if (name == NULL || function == NULL) {
        return ash_command_resolution_not_found(name, ENOENT);
    }
    return (struct ash_command_resolution){
        .kind = ASH_COMMAND_FUNCTION,
        .command_name = name,
        .target.function = function,
    };
}

struct ash_command_resolution ash_command_resolution_bx_applet(
    const char* name,
    const struct bx_applet* applet,
    int executable_fd
) {
    if (name == NULL || applet == NULL || executable_fd < 0) {
        return ash_command_resolution_not_found(name, ENOENT);
    }
    return (struct ash_command_resolution){
        .kind = ASH_COMMAND_BX_APPLET,
        .command_name = name,
        .target.bx_applet = {
            .applet = applet,
            .execution_class = bx_applet_execution_class_get(applet),
            .executable_fd = executable_fd,
        },
    };
}

struct ash_command_resolution ash_command_resolution_path_search(
    const char* name
) {
    if (name == NULL || name[0] == '\0' || strchr(name, '/') != NULL) {
        return ash_command_resolution_not_found(name, ENOENT);
    }
    return (struct ash_command_resolution){
        .kind = ASH_COMMAND_PATH_SEARCH,
        .command_name = name,
    };
}

struct ash_command_resolution ash_command_resolution_hashed_external(
    const char* name,
    const char* path
) {
    if (name == NULL || path == NULL || path[0] == '\0') {
        return ash_command_resolution_not_found(name, ENOENT);
    }
    return (struct ash_command_resolution){
        .kind = ASH_COMMAND_HASHED_EXTERNAL,
        .command_name = name,
        .target.path = path,
    };
}

struct ash_command_resolution ash_command_resolution_explicit_path(
    const char* name,
    const char* path
) {
    if (name == NULL || path == NULL || strchr(path, '/') == NULL) {
        return ash_command_resolution_not_found(name, ENOENT);
    }
    return (struct ash_command_resolution){
        .kind = ASH_COMMAND_EXPLICIT_PATH,
        .command_name = name,
        .target.path = path,
    };
}

struct ash_command_resolution ash_command_resolution_not_found(
    const char* name,
    int lookup_error
) {
    return (struct ash_command_resolution){
        .kind = ASH_COMMAND_NOT_FOUND,
        .command_name = name != NULL ? name : "",
        .target.lookup_error = lookup_error != 0 ? lookup_error : ENOENT,
    };
}

struct ash_command_resolution ash_command_resolve_external(const char* name) {
    if (name == NULL || name[0] == '\0') {
        return ash_command_resolution_not_found(name, ENOENT);
    }
    if (strchr(name, '/') != NULL) {
        return ash_command_resolution_explicit_path(name, name);
    }
    return ash_command_resolution_path_search(name);
}

static struct ash_command_resolution ash_command_resolve_namespaces(const struct ash_shell* shell, const char* name, bool allow_functions, bool allow_applets) {
    struct ash_command_resolution external =
        ash_command_resolve_external(name);
    if (external.kind != ASH_COMMAND_PATH_SEARCH) {
        return external;
    }

    const struct ash_builtin_definition* builtin = ash_builtin_find(shell, name);
    bool functions_first = shell != NULL &&
        ash_shell_policy_valid(&shell->policy) &&
        ash_shell_policy_is_bash(&shell->policy) &&
        !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX);
    if (builtin != NULL &&
        !functions_first &&
        ash_builtin_resolution_kind(builtin->builtin) ==
            ASH_COMMAND_SPECIAL_BUILTIN) {
        return ash_builtin_resolution(name, builtin);
    }

    const struct ash_function* function = shell != NULL && allow_functions ? ash_function_find(shell, name) : NULL;
    if (function != NULL) {
        return ash_command_resolution_function(name, function);
    }

    if (builtin != NULL) {
        return ash_builtin_resolution(name, builtin);
    }

    if (allow_applets && shell != NULL && ash_shell_policy_valid(&shell->policy) && ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_STANDALONE_APPLETS) && shell->owns_self_executable_fd &&
        shell->self_executable_fd >= 0) {
        const struct bx_applet* applet = bx_applet_find(name);
        if (applet != NULL) {
            return ash_command_resolution_bx_applet(
                name,
                applet,
                shell->self_executable_fd
            );
        }
    }
    return external;
}

struct ash_command_resolution ash_command_resolve(const struct ash_shell* shell, const char* name) {
    return ash_command_resolve_namespaces(shell, name, true, true);
}

struct ash_command_resolution ash_command_resolve_query(const struct ash_shell* shell, const char* name, bool default_path) {
    struct ash_command_resolution result = ash_command_resolve_namespaces(shell, name, true, !default_path);
    result.default_path = default_path && result.kind == ASH_COMMAND_PATH_SEARCH;
    return result;
}

bool ash_command_options_add(struct ash_command_options* options, const char* letters) {
    for (; *letters != '\0'; letters++) {
        switch (*letters) {
            case 'p': options->default_path = true; break;
            case 'v': options->query = ASH_COMMAND_QUERY_SHORT; break;
            case 'V': options->query = ASH_COMMAND_QUERY_VERBOSE; break;
            default: return false;
        }
    }
    return true;
}

void ash_command_prefix_add(const struct ash_shell* shell, struct ash_command_prefix* prefix, const char* name, size_t index) {
    if (prefix->state == ASH_COMMAND_PREFIX_COMPLETE) {
        return;
    }
    bool builtin_only = prefix->state != ASH_COMMAND_PREFIX_NAME && prefix->target.target.builtin == ASH_BUILTIN_BUILTIN;
    if (prefix->state == ASH_COMMAND_PREFIX_OPTIONS) {
        if (strcmp(name, "--") == 0) {
            prefix->state = ASH_COMMAND_PREFIX_OPERAND;
            return;
        }
        if (!builtin_only && name[0] == '-' && name[1] != '\0') {
            if (ash_command_options_add(&prefix->options, name + 1u)) {
                return;
            }
            prefix->option_error_index = index;
            prefix->state = ASH_COMMAND_PREFIX_COMPLETE;
            return;
        }
    }
    if (prefix->options.query != ASH_COMMAND_EXECUTE) {
        prefix->state = ASH_COMMAND_PREFIX_COMPLETE;
        return;
    }
    if (builtin_only) {
        const struct ash_builtin_definition* definition = ash_builtin_find(shell, name);
        if (definition == NULL) {
            /* Keep builtin as the target: it diagnoses the rejected operand
             * after redirections, without falling through to another namespace. */
            prefix->state = ASH_COMMAND_PREFIX_COMPLETE;
            return;
        }
        prefix->target = ash_builtin_resolution(name, definition);
        prefix->via_builtin = true;
    }
    else if (prefix->state != ASH_COMMAND_PREFIX_NAME) {
        prefix->target = ash_command_resolve_namespaces(shell, name, false, !prefix->options.default_path);
        prefix->via_command = true;
    }
    else {
        prefix->target = ash_command_resolve(shell, name);
    }
    prefix->target.default_path = prefix->options.default_path && prefix->target.kind == ASH_COMMAND_PATH_SEARCH;
    prefix->index = index;
    prefix->state = ASH_COMMAND_PREFIX_COMPLETE;
    if (ash_command_resolution_is_builtin(&prefix->target) && (prefix->target.target.builtin == ASH_BUILTIN_COMMAND || prefix->target.target.builtin == ASH_BUILTIN_BUILTIN)) {
        prefix->state = ASH_COMMAND_PREFIX_OPTIONS;
        prefix->options = (struct ash_command_options){0};
    }
}

bool ash_command_resolution_valid(
    const struct ash_command_resolution* resolution
) {
    if (resolution == NULL || resolution->command_name == NULL) {
        return false;
    }
    if (resolution->default_path && resolution->kind != ASH_COMMAND_PATH_SEARCH) {
        return false;
    }
    if (resolution->kind != ASH_COMMAND_NOT_FOUND &&
        resolution->command_name[0] == '\0') {
        return false;
    }
    switch (resolution->kind) {
        case ASH_COMMAND_INVALID:
            return false;
        case ASH_COMMAND_SPECIAL_BUILTIN:
        case ASH_COMMAND_REGULAR_BUILTIN:
            return resolution->kind ==
                ash_builtin_resolution_kind(
                    resolution->target.builtin
                );
        case ASH_COMMAND_FUNCTION:
            return resolution->target.function != NULL;
        case ASH_COMMAND_BX_APPLET:
            return resolution->target.bx_applet.applet != NULL &&
                resolution->target.bx_applet.execution_class ==
                    bx_applet_execution_class_get(
                        resolution->target.bx_applet.applet
                    ) &&
                resolution->target.bx_applet.executable_fd >= 0;
        case ASH_COMMAND_PATH_SEARCH:
            return resolution->command_name[0] != '\0' &&
                strchr(resolution->command_name, '/') == NULL;
        case ASH_COMMAND_HASHED_EXTERNAL:
            return resolution->target.path != NULL &&
                resolution->target.path[0] != '\0';
        case ASH_COMMAND_EXPLICIT_PATH:
            return resolution->target.path != NULL &&
                strchr(resolution->target.path, '/') != NULL;
        case ASH_COMMAND_NOT_FOUND:
            return resolution->target.lookup_error != 0;
    }
    return false;
}

bool ash_command_resolution_is_builtin(
    const struct ash_command_resolution* resolution
) {
    return ash_command_resolution_valid(resolution) &&
        (resolution->kind == ASH_COMMAND_SPECIAL_BUILTIN || resolution->kind == ASH_COMMAND_REGULAR_BUILTIN);
}

bool ash_command_resolution_is_declaration_utility(const struct ash_command_resolution* resolution) {
    if (!ash_command_resolution_is_builtin(resolution))
        return false;
    enum ash_builtin_kind kind = resolution->target.builtin;
    return kind == ASH_BUILTIN_EXPORT || kind == ASH_BUILTIN_READONLY || kind == ASH_BUILTIN_DECLARE || kind == ASH_BUILTIN_LOCAL;
}
