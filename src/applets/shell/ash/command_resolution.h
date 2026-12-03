#ifndef BX_APPLETS_SHELL_ASH_COMMAND_RESOLUTION_H
#define BX_APPLETS_SHELL_ASH_COMMAND_RESOLUTION_H

#include <stdbool.h>
#include <stddef.h>

#include "dispatch/dispatch.h"

struct ash_function;
struct ash_shell;

enum ash_builtin_kind {
    ASH_BUILTIN_INVALID = 0,
    ASH_BUILTIN_ALIAS,
    ASH_BUILTIN_COLON,
    ASH_BUILTIN_BUILTIN,
    ASH_BUILTIN_CD,
    ASH_BUILTIN_COMMAND,
    ASH_BUILTIN_DECLARE,
    ASH_BUILTIN_LOCAL,
    ASH_BUILTIN_DOT,
    ASH_BUILTIN_EVAL,
    ASH_BUILTIN_EXIT,
    ASH_BUILTIN_EXPORT,
    ASH_BUILTIN_GETOPTS,
    ASH_BUILTIN_HASH,
    ASH_BUILTIN_KILL,
    ASH_BUILTIN_LET,
    ASH_BUILTIN_READ,
    ASH_BUILTIN_READONLY,
    ASH_BUILTIN_UNSET,
    ASH_BUILTIN_UNALIAS,
    ASH_BUILTIN_UMASK,
    ASH_BUILTIN_PWD,
    ASH_BUILTIN_EXEC,
    ASH_BUILTIN_SET,
    ASH_BUILTIN_SHOPT,
    ASH_BUILTIN_BREAK,
    ASH_BUILTIN_CONTINUE,
    ASH_BUILTIN_RETURN,
    ASH_BUILTIN_SHIFT,
    ASH_BUILTIN_TIMES,
    ASH_BUILTIN_TRAP,
    ASH_BUILTIN_WAIT,
    ASH_BUILTIN_SOURCE,
};

enum ash_command_resolution_kind {
    ASH_COMMAND_INVALID = 0,
    ASH_COMMAND_SPECIAL_BUILTIN,
    ASH_COMMAND_REGULAR_BUILTIN,
    ASH_COMMAND_FUNCTION,
    ASH_COMMAND_BX_APPLET,
    ASH_COMMAND_PATH_SEARCH,
    ASH_COMMAND_HASHED_EXTERNAL,
    ASH_COMMAND_EXPLICIT_PATH,
    ASH_COMMAND_NOT_FOUND,
};

/*
 * Resolution values own no storage. command_name and every pointer in target
 * borrow from the command, shell context, dispatch registry, or command cache
 * and must remain valid until execution consumes the value.
 */
struct ash_command_resolution {
    enum ash_command_resolution_kind kind;
    const char* command_name;
    /* Applies only to PATH_SEARCH; never changes the command environment. */
    bool default_path;
    union {
        enum ash_builtin_kind builtin;
        const struct ash_function* function;
        struct {
            const struct bx_applet* applet;
            enum bx_applet_execution_class execution_class;
            /*
             * Borrowed exact multicall executable selected with the applet
             * identity. Unsafe or otherwise ineligible applets exec this
             * descriptor without pathname or PATH rediscovery.
             */
            int executable_fd;
        } bx_applet;
        const char* path;
        int lookup_error;
    } target;
};

enum ash_command_prefix_state {
    ASH_COMMAND_PREFIX_NAME = 0,
    ASH_COMMAND_PREFIX_OPTIONS,
    ASH_COMMAND_PREFIX_OPERAND,
    ASH_COMMAND_PREFIX_COMPLETE,
};

enum ash_command_query {
    ASH_COMMAND_EXECUTE = 0,
    ASH_COMMAND_QUERY_SHORT,
    ASH_COMMAND_QUERY_VERBOSE,
};

struct ash_command_options {
    enum ash_command_query query;
    bool default_path;
};

/* Parse a nonempty option cluster (without its leading dash). */
bool ash_command_options_add(struct ash_command_options* options, const char* letters);

/* Zero-initialize, then feed expanded fields in order; names remain borrowed. */
struct ash_command_prefix {
    struct ash_command_resolution target;
    size_t index;
    enum ash_command_prefix_state state;
    bool via_command;
    bool via_builtin;
    struct ash_command_options options;
    size_t option_error_index;
};

void ash_command_prefix_add(const struct ash_shell* shell, struct ash_command_prefix* prefix, const char* name, size_t index);

/*
 * POSIX policy resolves special builtins before functions; default Bash
 * resolves functions before all builtins. External lookup follows both
 * namespaces. Slash-containing names bypass shell namespaces. The
 * explicit standalone-applets policy may select a registered applet only at
 * that final external stage; ordinary policy never consults the registry.
 */
struct ash_command_resolution ash_command_resolve(
    const struct ash_shell* shell,
    const char* name
);
struct ash_command_resolution ash_command_resolve_query(
    const struct ash_shell* shell, const char* name, bool default_path);
/* Recognize supported declaration utilities under the active namespace policy. */
bool ash_command_resolution_is_declaration_utility(const struct ash_command_resolution* resolution);
/* Resolve an operand that must cross an external-command exec boundary. */
struct ash_command_resolution ash_command_resolve_external(const char* name);

struct ash_command_resolution ash_command_resolution_function(
    const char* name,
    const struct ash_function* function
);
struct ash_command_resolution ash_command_resolution_bx_applet(
    const char* name,
    const struct bx_applet* applet,
    int executable_fd
);
struct ash_command_resolution ash_command_resolution_path_search(
    const char* name
);
struct ash_command_resolution ash_command_resolution_hashed_external(
    const char* name,
    const char* path
);
struct ash_command_resolution ash_command_resolution_explicit_path(
    const char* name,
    const char* path
);
struct ash_command_resolution ash_command_resolution_not_found(
    const char* name,
    int lookup_error
);

bool ash_command_resolution_valid(
    const struct ash_command_resolution* resolution
);
bool ash_command_resolution_is_builtin(
    const struct ash_command_resolution* resolution
);

#endif /* BX_APPLETS_SHELL_ASH_COMMAND_RESOLUTION_H */
