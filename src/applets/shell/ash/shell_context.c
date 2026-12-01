#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "applets/shell/ash/aliases.h"
#include "applets/shell/ash/input.h"
#include "applets/shell/ash/locale_state.h"
#include "applets/shell/ash/functions.h"
#include "applets/shell/ash/process.h"
#include "applets/shell/ash/scope.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/traps.h"
#include "lib/fd_transaction.h"

static bool ash_parser_storage_invariants(const struct ash_parser* parser) {
    if (parser == NULL) {
        return true;
    }

    const struct ash_lexer* lexer = &parser->lexer;
    if (lexer->source_name == NULL || lexer->input == NULL ||
        lexer->offset > lexer->length ||
        lexer->source_offset > SIZE_MAX - lexer->length ||
        lexer->line == 0u || lexer->column == 0u ||
        parser->result < ASH_PARSER_COMPLETE ||
        parser->result > ASH_PARSER_ERROR ||
        !ash_lexer_options_valid(&lexer->options) ||
        parser->alias_frames == NULL ||
        parser->alias_frame_count >
            parser->alias_frame_capacity ||
        parser->alias_frame_capacity <
            ASH_PARSER_INLINE_ALIAS_FRAMES ||
        parser->pending_here_document_count >
            parser->pending_here_document_capacity ||
        ((parser->pending_here_documents == NULL) !=
         (parser->pending_here_document_capacity == 0u)) ||
        (parser->alias_frames ==
            parser->inline_alias_frames) !=
            (parser->alias_frame_capacity ==
             ASH_PARSER_INLINE_ALIAS_FRAMES) ||
        (parser->lookahead_alias_checked &&
         (!parser->has_lookahead ||
          parser->lookahead.kind != ASH_TOKEN_WORD)) ||
        (parser->has_lookahead &&
         (!ash_token_kind_valid(parser->lookahead.kind) ||
          (ash_token_is_redirection_prefix(
               parser->lookahead.kind
           ) !=
           (parser->lookahead.io_redirect != NULL))))) {
        return false;
    }
    for (size_t i = 0u;
         i < parser->alias_frame_count;
         i++) {
        const struct ash_parser_alias_frame* frame =
            &parser->alias_frames[i];
        if (frame->alias == NULL ||
            frame->alias_length !=
                ash_alias_value_length(frame->alias) ||
            frame->lexer.offset > frame->lexer.length ||
            frame->lexer.options.flags != lexer->options.flags ||
            frame->lexer.options.lexical_locale != lexer->options.lexical_locale ||
            frame->lexer.source_offset >
                SIZE_MAX - frame->lexer.length ||
            (frame->releases == NULL) !=
                (frame->release_count == 0u) ||
            (frame->owned_input == NULL &&
             frame->release_count != 0u) ||
            (frame->owned_input == NULL ?
                (frame->lexer.input != ash_alias_value(frame->alias) ||
                 frame->lexer.length != frame->alias_length) :
                (frame->lexer.input != frame->owned_input ||
                 frame->lexer.length < frame->alias_length))) {
            return false;
        }
        for (size_t j = 0u; j < frame->release_count; j++) {
            if (frame->releases[j].alias == NULL || frame->releases[j].offset > frame->lexer.length) {
                return false;
            }
            bool owned = false;
            for (size_t k = 0u; k < i; k++) {
                owned |= parser->alias_frames[k].alias == frame->releases[j].alias;
            }
            if (!owned) {
                return false;
            }
            for (size_t k = j + 1u;
                 k < frame->release_count;
                 k++) {
                if (frame->releases[j].alias ==
                    frame->releases[k].alias) {
                    return false;
                }
            }
        }
    }
    return true;
}

const struct ash_alias_table* ash_shell_active_aliases(const struct ash_shell* shell) {
    if (ash_shell_policy_is_bash(&shell->policy) && !ash_shopt_enabled(&shell->shopt, ASH_SHOPT_EXPAND_ALIASES))
        return NULL;
    return shell->aliases;
}

static bool ash_parser_state_invariants(const struct ash_shell* shell) {
    const struct ash_parser* parser = shell->active_parser;
    const struct ash_alias_table* expected_aliases = ash_shell_active_aliases(shell);
    return ash_parser_storage_invariants(parser) &&
           (parser == NULL || (parser->aliases == expected_aliases && parser->lexer.options.lexical_locale == ash_locale_lexical(shell) &&
                               (shell->input_stack == NULL || (parser->lexer.source_name == shell->input_stack->name && parser->lexer.source_identity == shell->input_stack->identity))));
}

static bool ash_control_invariants(const struct ash_shell* shell) {
    const struct ash_control_state* control = &shell->control;
    if (control->pending < ASH_CONTROL_NONE ||
        control->pending > ASH_CONTROL_DISCARD_UNIT) {
        return false;
    }
    switch (control->pending) {
        case ASH_CONTROL_NONE:
            return control->remaining_levels == 0u;
        case ASH_CONTROL_BREAK:
        case ASH_CONTROL_CONTINUE:
            return control->remaining_levels != 0u &&
                control->remaining_levels <= control->loop_depth;
        case ASH_CONTROL_RETURN:
            return control->remaining_levels == 0u &&
                ash_control_return_allowed(shell);
        case ASH_CONTROL_DISCARD_UNIT:
            return control->remaining_levels == 0u &&
                control->status > 0 && control->status <= 255;
    }
    return false;
}

static size_t ash_function_scope_count(const struct ash_shell* shell) {
    size_t count = 0u;
    for (const struct ash_scope* scope = shell->scopes;
         scope != NULL;
         scope = scope->parent) {
        count += scope->kind == ASH_SCOPE_FUNCTION;
    }
    return count;
}

static size_t ash_execution_function_count(const struct ash_shell* shell) {
    size_t count = 0u;
    for (const struct ash_execution_frame* frame =
             shell->execution_frames;
         frame != NULL;
         frame = frame->previous) {
        count += frame->kind == ASH_EXECUTION_FUNCTION_FRAME;
    }
    return count;
}

bool ash_shell_context_invariants(const struct ash_shell* shell) {
    bool standalone_applets = shell != NULL &&
        ash_shell_policy_has(
            &shell->policy,
            ASH_SHELL_POLICY_STANDALONE_APPLETS
        );
    bool interactive = shell != NULL &&
        ash_shell_policy_has(
            &shell->policy,
            ASH_SHELL_POLICY_INTERACTIVE
        );
    return shell != NULL && shell->progname != NULL &&
           (shell->locale_scope == NULL || (shell->locale_scope->active != (locale_t)0 && shell->locale_scope->lexical != (locale_t)0 && shell->locale_scope->previous != (locale_t)0 &&
                                            shell->locale_scope->requests[ASH_LOCALE_CTYPE] != NULL && shell->locale_scope->requests[ASH_LOCALE_COLLATE] != NULL)) &&
           standalone_applets == shell->owns_self_executable_fd && (shell->owns_self_executable_fd ? shell->self_executable_fd >= 0 : shell->self_executable_fd == -1) && shell->shell_pid > 0 &&
           shell->last_async_pid >= -1 && shell->command_substitution != NULL && ash_shell_options_valid_for_personality(shell->options, shell->policy.personality) &&
           ash_shopt_state_valid_for_personality(&shell->shopt, shell->policy.personality) && ash_shell_policy_valid(&shell->policy) && ash_aliases_invariants(shell->aliases) &&
           ash_traps_invariants(shell) && shell->history == NULL && shell->completion == NULL && ash_interactive_state_valid(&shell->interactive) &&
           interactive == ash_interactive_state_enabled(&shell->interactive) && ash_scope_stack_invariants(shell) && ash_functions_invariants(shell) && ash_input_stack_invariants(shell) &&
           ash_execution_trace_invariants(shell) && ash_parser_state_invariants(shell) && bx_fd_transaction_stack_invariants(&shell->redirections) && ash_jobs_invariants(shell) &&
           ash_control_invariants(shell) && ash_function_scope_count(shell) == shell->control.function_depth && ash_execution_function_count(shell) == shell->control.function_depth;
}

void ash_shell_context_assert_invariants(const struct ash_shell* shell) {
    (void)shell;
    assert(ash_shell_context_invariants(shell));
}

#ifndef NDEBUG
static bool ash_shell_context_empty(const struct ash_shell* shell) {
    return shell->progname == NULL && shell->locale_scope == NULL && shell->scopes == NULL && shell->pending_exports == NULL && shell->interactive.input == ASH_STARTUP_COMMAND_STRING &&
           shell->interactive.mode == ASH_INTERACTIVE_DISABLED && shell->interactive.terminal_attachments == ASH_TERMINAL_DETACHED && shell->shopt.enabled == 0u && shell->aliases == NULL &&
           shell->functions == NULL && shell->traps == NULL && shell->exit_trap_defer_depth == 0u && shell->jobs == NULL && shell->input_stack == NULL &&
           shell->source_names == NULL && shell->source_identities == NULL && shell->execution_frames == NULL && ash_source_location_is_none(&shell->execution_location) &&
           shell->active_parser == NULL && shell->history == NULL && shell->completion == NULL && shell->cwd.physical == NULL && shell->cwd.logical == NULL && shell->cwd.old_logical == NULL &&
           shell->redirections.active == NULL && shell->redirections.entries == NULL && shell->redirections.entry_count == 0u && shell->redirections.entry_capacity == 0u &&
           !shell->owns_self_executable_fd && shell->shell_pid == 0 && !shell->forked_execution && !shell->errexit_suppressed && !shell->errexit_diagnostics_suppressed &&
           shell->command_substitution == NULL;
}
#endif

bool ash_shell_context_init(
    struct ash_shell* shell,
    const struct ash_shell_context_config* config
) {
    bool standalone_applets = config != NULL &&
        ash_shell_policy_has(
            &config->policy,
            ASH_SHELL_POLICY_STANDALONE_APPLETS
        );
    bool interactive = config != NULL &&
        ash_shell_policy_has(
            &config->policy,
            ASH_SHELL_POLICY_INTERACTIVE
        );
    if (shell == NULL || config == NULL ||
        config->progname == NULL || config->argv0 == NULL ||
        config->positional_count < 0 ||
        (config->positional_count > 0 &&
            config->positional_values == NULL) ||
        !ash_shell_policy_valid(&config->policy) ||
        !ash_shell_options_valid_for_personality(
            config->options,
            config->policy.personality
        ) ||
        !ash_shopt_state_valid_for_personality(
            &config->shopt,
            config->policy.personality
        ) ||
        !ash_interactive_state_valid(&config->interactive) ||
        interactive !=
            ash_interactive_state_enabled(&config->interactive) ||
        standalone_applets != config->take_self_executable_fd ||
        (config->take_self_executable_fd &&
            config->self_executable_fd < 0) ||
        config->shell_pid <= 0 ||
        config->command_substitution == NULL) {
        return false;
    }

    struct ash_shell candidate = {
        .progname = config->progname,
        .options = config->options,
        .shopt = config->shopt,
        .policy = config->policy,
        .interactive = config->interactive,
        .owns_self_executable_fd = config->take_self_executable_fd,
        .self_executable_fd = config->take_self_executable_fd ?
            config->self_executable_fd :
            -1,
        .shell_pid = config->shell_pid,
        .next_job_id = 1u,
        .last_async_pid = -1,
        .command_substitution = config->command_substitution,
    };
    if (!ash_scope_stack_init(
            &candidate,
            config->argv0,
            config->positional_values,
            (size_t)config->positional_count
        )) {
        return false;
    }
    bx_fd_transaction_stack_init(&candidate.redirections);
    assert(ash_shell_context_invariants(&candidate));
    *shell = candidate;
    return true;
}

struct ash_lexer_options ash_shell_expansion_lexer_options(const struct ash_shell* shell) {
    uint32_t flags = 0u;
    if (ash_shell_policy_is_bash(&shell->policy)) {
        flags |= ASH_LEXER_BRACED_HEX_ESCAPE;
        if (!ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX))
            flags |= ASH_LEXER_BASH_EXPANSION_QUOTES;
    }
    return (struct ash_lexer_options){.lexical_locale = ash_locale_lexical(shell), .flags = flags};
}

static struct ash_parser_config ash_shell_context_parser_config(const struct ash_shell* shell) {
    struct ash_lexer_options lexer = ash_shell_expansion_lexer_options(shell);
    if (ash_shell_policy_is_bash(&shell->policy))
        lexer.flags |= ASH_LEXER_COMBINED_REDIRECTION | ASH_LEXER_STDERR_PIPE | ASH_LEXER_HERE_STRING | ASH_LEXER_PROCESS_SUBSTITUTION | ASH_LEXER_CASE_TEST_NEXT | ASH_LEXER_BASH_MATCHED_EOF;
    if (ash_shopt_enabled(&shell->shopt, ASH_SHOPT_EXTGLOB))
        lexer.flags |= ASH_LEXER_EXTGLOB;
    return (struct ash_parser_config){
        .extended_pipeline_negation = ash_shell_policy_is_bash(&shell->policy),
        .bash_command_keywords = ash_shell_policy_is_bash(&shell->policy),
        .aliases = ash_shell_active_aliases(shell),
        .lexer = lexer,
    };
}

struct ash_parser* ash_shell_context_begin_parse(
    struct ash_shell* shell,
    struct ash_parser* parser,
    struct ash_source_location origin,
    const char* input,
    size_t length
) {
    if (shell == NULL || parser == NULL || !ash_source_location_valid(&origin) ||
        input == NULL || origin.offset > SIZE_MAX - length ||
        shell->active_parser != NULL ||
        (shell->input_stack != NULL &&
         (origin.source != shell->input_stack->name ||
          origin.identity != shell->input_stack->identity))) {
        return NULL;
    }
    assert(ash_shell_context_invariants(shell));
    const struct ash_parser_config parser_config = ash_shell_context_parser_config(shell);
    ash_parser_init_at_with_config(
        parser,
        origin,
        input,
        length,
        &parser_config
    );
    shell->active_parser = parser;
    assert(ash_shell_context_invariants(shell));
    return parser;
}

void ash_shell_context_end_parse(struct ash_shell* shell) {
    if (shell == NULL || shell->active_parser == NULL) {
        return;
    }
    assert(ash_shell_context_invariants(shell));
    ash_parser_destroy(shell->active_parser);
    *shell->active_parser = (struct ash_parser){0};
    shell->active_parser = NULL;
    assert(ash_shell_context_invariants(shell));
}

static bool ash_parser_suspendable(const struct ash_parser* parser) {
    bool boundary = parser != NULL && parser->complete_command_boundary && parser->result == ASH_PARSER_COMPLETE && parser->alias_frames != NULL && parser->pending_here_document_count == 0u &&
                    (!parser->has_lookahead || parser->lookahead.kind == ASH_TOKEN_EOF) && !ash_lexer_ended_with_line_continuation(&parser->lexer);
    if (!boundary) {
        return false;
    }
    for (size_t i = 0u; i < parser->alias_frame_count; i++) {
        if (ash_lexer_ended_with_line_continuation(&parser->alias_frames[i].lexer)) {
            return false;
        }
    }
    return true;
}

struct ash_parser* ash_shell_context_suspend_parse(struct ash_shell* shell) {
    if (shell == NULL || !ash_parser_storage_invariants(shell->active_parser) || !ash_parser_suspendable(shell->active_parser)) {
        return NULL;
    }
    assert(ash_shell_context_invariants(shell));
    struct ash_parser* parser = shell->active_parser;
    parser->aliases = NULL;
    shell->active_parser = NULL;
    assert(ash_shell_context_invariants(shell));
    return parser;
}

bool ash_shell_context_resume_parse(struct ash_shell* shell, struct ash_parser* parser) {
    if (shell == NULL || shell->active_parser != NULL || !ash_parser_storage_invariants(parser) || !ash_parser_suspendable(parser) || parser->aliases != NULL ||
        (shell->input_stack != NULL && (parser->lexer.source_name != shell->input_stack->name || parser->lexer.source_identity != shell->input_stack->identity))) {
        return false;
    }
    assert(ash_shell_context_invariants(shell));
    const struct ash_parser_config config = ash_shell_context_parser_config(shell);
    parser->aliases = config.aliases;
    parser->lexer.options = config.lexer;
    parser->extended_pipeline_negation = config.extended_pipeline_negation;
    parser->bash_command_keywords = config.bash_command_keywords;
    for (size_t i = 0u; i < parser->alias_frame_count; i++) {
        parser->alias_frames[i].lexer.options = config.lexer;
    }
    shell->active_parser = parser;
    assert(ash_shell_context_invariants(shell));
    return true;
}

void ash_shell_context_detach_after_fork(struct ash_shell* shell) {
    if (shell == NULL) {
        return;
    }
    assert(ash_shell_context_invariants(shell));
    ash_jobs_detach_after_fork(shell);
    ash_traps_detach_after_fork(shell);
    shell->exit_trap_defer_depth = 0u;
    bx_fd_transaction_stack_discard(&shell->redirections);
    shell->forked_execution = ASH_PROCESS_FORKED_SHELL;
    assert(ash_shell_context_invariants(shell));
}

void ash_shell_option_letters(const struct ash_shell* shell, char* output, size_t output_size) {
    ash_shell_options_format_letters(
        shell->options,
        ash_shell_policy_has(
            &shell->policy,
            ASH_SHELL_POLICY_INTERACTIVE
        ),
        ash_shell_policy_has(
            &shell->policy,
            ASH_SHELL_POLICY_PRIVILEGED
        ),
        output,
        output_size
    );
}

void ash_shell_context_release_owned(struct ash_shell* shell) {
    if (shell == NULL) {
        return;
    }
    if (shell->progname == NULL) {
        assert(ash_shell_context_empty(shell));
        return;
    }
    assert(ash_shell_context_invariants(shell));
    ash_shell_context_end_parse(shell);
    ash_input_release_all(shell);
    ash_aliases_destroy(&shell->aliases);
    ash_functions_destroy(shell);
    ash_jobs_destroy(shell);
    ash_traps_destroy(shell);
    bx_fd_transaction_stack_discard(&shell->redirections);
    ash_input_source_registry_destroy(shell);
    ash_scope_stack_destroy(shell);
    if (shell->owns_self_executable_fd) {
        close(shell->self_executable_fd);
    }
    free(shell->cwd.physical);
    free(shell->cwd.logical);
    free(shell->cwd.old_logical);
    memset(shell, 0, sizeof(*shell));
    assert(ash_shell_context_empty(shell));
}
