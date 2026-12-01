#ifndef BX_APPLETS_SHELL_ASH_SHELL_CONTEXT_H
#define BX_APPLETS_SHELL_ASH_SHELL_CONTEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "applets/shell/ash/control.h"
#include "applets/shell/ash/interactive.h"
#include "applets/shell/ash/parser.h"
#include "applets/shell/ash/scope.h"
#include "applets/shell/ash/shell_options.h"
#include "applets/shell/ash/shell_policy.h"
#include "applets/shell/ash/shopt.h"
#include "applets/shell/ash/source_trace.h"
#include "lib/fd_transaction.h"

struct ash_alias_table;
struct ash_completion_state;
struct ash_function;
struct ash_history_state;
struct ash_input_source;
struct ash_job;
struct ash_locale_scope;
struct ash_source_name;
struct ash_trap_table;
struct ash_shell;

typedef bool (*ash_command_substitution_fn)(
    struct ash_shell* shell,
    const char* command,
    size_t length,
    char** output,
    int* status
);
/*
 * The command span is borrowed. On success output receives one caller-owned
 * allocation and status receives the child result; on failure output remains
 * NULL.
 */

struct ash_cwd_state {
    char* physical;
    char* logical;
    char* old_logical;
};

struct ash_shell_context_config {
    const char* progname;
    const char* argv0;
    char** positional_values;
    int positional_count;
    uint32_t options;
    struct ash_shopt_state shopt;
    struct ash_shell_policy policy;
    struct ash_interactive_state interactive;
    /*
     * Standalone mode requires an already-open exact bx executable. Ownership
     * transfers to the context only when initialization succeeds.
     */
    bool take_self_executable_fd;
    int self_executable_fd;
    pid_t shell_pid;
    ash_command_substitution_fn command_substitution;
};

/*
 * Shell ownership contract:
 *
 * - const pointer parameters are borrowed for the call unless an API states a
 *   longer lifetime.
 * - init/destroy pairs own all nested allocations between those calls.
 * - clone APIs deep-copy owned data.
 * - take APIs transfer ownership only on success and clear the source.
 * - returned mutable strings and output collections belong to the caller.
 * - transient token/word/AST locations borrow their active source identity;
 *   persistent owners such as functions retain it explicitly.
 * - descriptor transactions own only their saved backup descriptors; restore
 *   rolls back target descriptors and commit keeps target changes.
 *
 * One invocation owns one active context. These fields are the sole roots for
 * shell-language state; subsystems may not publish parallel global authority.
 * Invocation strings and positional arrays are borrowed for the context
 * lifetime. Subsystem root pointers are context-owned when non-NULL. Deferred
 * cache/history/completion roots remain NULL until their subsystems
 * provide validation and teardown. Every stable execution boundary satisfies
 * ash_shell_context_invariants(); a
 * subsystem may violate only its own invariant while a private transition is
 * in progress and must restore it before returning.
 */
struct ash_shell {
    const char* progname;
    /*
     * The scope stack is the sole root for variables and positional
     * parameters. Its bottom frame is always the global scope.
     */
    struct ash_scope* scopes;
    /* Retired nodes own pending environment names, not visible bindings. */
    struct ash_var* pending_exports;
    /* Borrow the invocation owner; forked shell contexts inherit its copy. */
    struct ash_locale_scope* locale_scope;
    uint32_t options;
    struct ash_shopt_state shopt;
    struct ash_shell_policy policy;
    /*
     * Immutable startup source/interactivity and descriptor attachment truth.
     * The policy interactive flag must agree with this state.
     */
    struct ash_interactive_state interactive;

    struct ash_alias_table* aliases;
    struct ash_function* functions;
    struct ash_trap_table* traps;
    /* Source frames and temporary builtin/compound fds unwind before EXIT. */
    unsigned int exit_trap_defer_depth;
    /* The jobs root is authoritative for all child lifecycle records. */
    struct ash_job* jobs;
    unsigned long next_job_id;
    struct ash_input_source* input_stack;
    struct ash_source_name* source_names;
    struct ash_source_identity* source_identities;
    /*
     * Interleaved source/function call truth. Source nodes are input-owned;
     * function nodes borrow synchronous invocation frames.
     */
    struct ash_execution_frame* execution_frames;
    struct ash_source_location execution_location;
    /* Caller-owned storage; end_parse releases the bound parser's resources. */
    struct ash_parser* active_parser;
    struct ash_history_state* history;
    struct ash_completion_state* completion;
    struct ash_cwd_state cwd;
    /* Sole owner of current-shell redirection backup descriptors. */
    struct bx_fd_transaction_stack redirections;

    bool owns_self_executable_fd;
    int self_executable_fd;
    /* Invocation PID used by `$$`, retained across fork detachment. */
    pid_t shell_pid;
    /* Cached from the latest committed published async job for `$!`. */
    pid_t last_async_pid;
    int last_status;
    /* Set at child detachment; input-unit errors cannot resume a fork child. */
    enum { ASH_PROCESS_CURRENT_SHELL, ASH_PROCESS_FORKED_SHELL, ASH_PROCESS_TOP_LEVEL_SETUP } forked_execution;
    /* Dynamically scoped execution suppression, independent of the -e bit. */
    bool errexit_suppressed;
    /* Ignored eval/source calls also mask diagnostic-triggered termination. */
    bool errexit_diagnostics_suppressed;
    bool should_exit;
    int requested_exit_status;
    struct ash_control_state control;
    ash_command_substitution_fn command_substitution;
};

static inline bool ash_shell_diagnostic_errexit(const struct ash_shell* shell) {
    /* POSIX guards suppress -e, not the independent expansion error rule. */
    bool suppressed = ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX) ? shell->errexit_suppressed : shell->errexit_diagnostics_suppressed;
    return (shell->options & ASH_SHELL_OPTION_ERREXIT) != 0u && !suppressed;
}

bool ash_shell_context_init(
    struct ash_shell* shell,
    const struct ash_shell_context_config* config
);
const struct ash_alias_table* ash_shell_active_aliases(const struct ash_shell* shell);
bool ash_shell_context_invariants(const struct ash_shell* shell);
void ash_shell_context_assert_invariants(const struct ash_shell* shell);
struct ash_lexer_options ash_shell_expansion_lexer_options(const struct ash_shell* shell);
/* Parser storage must be unowned and remain at this address until destroyed. */
struct ash_parser* ash_shell_context_begin_parse(
    struct ash_shell* shell,
    struct ash_parser* parser,
    struct ash_source_location origin,
    const char* input,
    size_t length
);
void ash_shell_context_end_parse(struct ash_shell* shell);
/* Unbound storage remains caller-owned and must precede source/context teardown. */
struct ash_parser* ash_shell_context_suspend_parse(struct ash_shell* shell);
bool ash_shell_context_resume_parse(struct ash_shell* shell, struct ash_parser* parser);
/*
 * A fork child keeps language state but must withdraw inherited parent-only
 * child records and redirection backups before executing shell semantics.
 */
void ash_shell_context_detach_after_fork(struct ash_shell* shell);
void ash_shell_option_letters(const struct ash_shell* shell, char* output, size_t output_size);
void ash_shell_context_release_owned(struct ash_shell* shell);

#endif /* BX_APPLETS_SHELL_ASH_SHELL_CONTEXT_H */
