#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "applets/shell/ash/ast.h"
#include "applets/shell/ash/control.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/executor.h"
#include "applets/shell/ash/expansion.h"
#include "applets/shell/ash/input.h"
#include "applets/shell/ash/input_execution.h"
#include "applets/shell/ash/lexer.h"
#include "applets/shell/ash/parser.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/traps.h"
#include "applets/shell/ash/variables.h"
#include "bx/diag.h"
#include "lib/text_buffer.h"
#include "lib/fd_ops.h"

enum ash_input_boundary {
    ASH_INPUT_BOUNDARY_PHYSICAL_LINE = 0,
    ASH_INPUT_BOUNDARY_SOURCE_END,
};

enum ash_input_unit_state {
    ASH_INPUT_UNIT_EXECUTED = 0,
    ASH_INPUT_UNIT_NEEDS_MORE,
    ASH_INPUT_UNIT_PARSE_ERROR,
};

struct ash_input_unit_result {
    enum ash_input_unit_state state;
    int status;
};

static const char* ash_input_parser_diagnostic(const char* diagnostic) {
    if (diagnostic == NULL) {
        return "syntax error";
    }
    if (strcmp(diagnostic, "unterminated parameter expansion") == 0) {
        return "bad substitution";
    }
    if (strcmp(diagnostic, "command expected after pipe") == 0) {
        return "syntax error near unexpected token '|'";
    }
    if (strcmp(diagnostic, "redirection target expected") == 0 ||
        strcmp(diagnostic, "redirection target must be a word") == 0) {
        return "redirection requires a target";
    }
    return diagnostic;
}

struct ash_input_parser {
    struct ash_parser storage[2];
    struct ash_parser* checkpoint;
};

static void ash_input_parser_clear(struct ash_input_parser* state) {
    if (state->checkpoint != NULL) {
        ash_parser_destroy(state->checkpoint);
        *state->checkpoint = (struct ash_parser){0};
        state->checkpoint = NULL;
    }
}

static bool ash_input_primary_stream(enum ash_input_kind kind) {
    switch (kind) {
        case ASH_INPUT_STDIN:
        case ASH_INPUT_INTERACTIVE:
        case ASH_INPUT_SCRIPT_FILE:
            return true;
        case ASH_INPUT_INVALID:
        case ASH_INPUT_COMMAND_STRING:
        case ASH_INPUT_SOURCED_FILE:
        case ASH_INPUT_EVAL:
        case ASH_INPUT_TRAP:
        case ASH_INPUT_COMMAND_SUBSTITUTION:
        case ASH_INPUT_PROMPT_COMMAND:
        case ASH_INPUT_COMPLETION_HOOK:
            return false;
    }
    return false;
}

static bool ash_input_onecmd_boundary(const struct ash_shell* shell) {
    return (shell->options & ASH_SHELL_OPTION_ONECMD) != 0u && ash_input_primary_stream(ash_input_source_kind(shell));
}

static struct ash_input_unit_result ash_input_parse_error(struct ash_shell* shell) {
    shell->last_status = 2;
    if (ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution)) {
        shell->should_exit = true;
        shell->requested_exit_status = 2;
        if (ash_input_source_kind(shell) != ASH_INPUT_TRAP) {
            ash_trap_exit_override_status(shell);
        }
    }
    return (struct ash_input_unit_result){.state = ASH_INPUT_UNIT_PARSE_ERROR, .status = 2};
}

static struct ash_input_unit_result
ash_input_execute_buffer(struct ash_shell* shell, struct ash_input_parser* state, struct ash_source_location origin, const char* input, size_t length, enum ash_input_boundary boundary, int status) {
    while (!shell->should_exit && !ash_control_pending(shell)) {
        struct ash_parser* parser = state->checkpoint == &state->storage[0] ? &state->storage[1] : &state->storage[0];
        if (state->checkpoint == NULL) {
            if (ash_shell_context_begin_parse(shell, parser, origin, input, length) == NULL) {
                ash_diag(shell, "parser state is already active");
                return ash_input_parse_error(shell);
            }
        }
        else {
            if (!ash_parser_clone_boundary(parser, state->checkpoint)) {
                ash_exec_error(shell, "parser checkpoint", errno);
                return ash_input_parse_error(shell);
            }
            if (!ash_shell_context_resume_parse(shell, parser)) {
                ash_parser_destroy(parser);
                *parser = (struct ash_parser){0};
                ash_diag(shell, "invalid parser checkpoint binding");
                return ash_input_parse_error(shell);
            }
        }
        struct ash_ast* command = NULL;
        enum ash_parser_result result = ash_parser_parse_complete_command(parser, &command);
        struct ash_source_location parser_position = ash_lexer_current_location(&parser->lexer);
        bool line_continuation = ash_lexer_ended_with_line_continuation(&parser->lexer);
        for (size_t i = 0u; i < parser->alias_frame_count; i++) {
            line_continuation |= ash_lexer_ended_with_line_continuation(&parser->alias_frames[i].lexer);
        }
        if (!ash_input_note_parse(shell, origin, parser_position.offset)) {
            ash_diag(shell, "invalid parser source position");
            ash_shell_context_end_parse(shell);
            ash_ast_destroy(command);
            return ash_input_parse_error(shell);
        }
        if ((result == ASH_PARSER_INCOMPLETE || (result == ASH_PARSER_COMPLETE && line_continuation)) && boundary == ASH_INPUT_BOUNDARY_PHYSICAL_LINE) {
            ash_shell_context_end_parse(shell);
            ash_ast_destroy(command);
            return (struct ash_input_unit_result){.state = ASH_INPUT_UNIT_NEEDS_MORE, .status = status};
        }
        if (result != ASH_PARSER_COMPLETE) {
            if (ash_shell_policy_is_bash(&shell->policy) && parser->has_lookahead && parser->lookahead.kind > ASH_TOKEN_NEWLINE && parser->error != NULL &&
                strcmp(parser->error, "command separator expected") == 0)
                ash_diag_unexpected_operator(shell, ash_parser_token_site(parser, &parser->lookahead), ash_token_kind_name(parser->lookahead.kind), origin, input, length);
            else
                ash_diag_parse(shell, parser->error_location, "%s", ash_input_parser_diagnostic(parser->error));
            ash_shell_context_end_parse(shell);
            ash_ast_destroy(command);
            return ash_input_parse_error(shell);
        }
        if (command == NULL) {
            ash_shell_context_end_parse(shell);
            break;
        }
        if (line_continuation) {
            ash_shell_context_end_parse(shell);
            ash_input_parser_clear(state);
        }
        else {
            if (ash_shell_context_suspend_parse(shell) == NULL) {
                ash_diag(shell, "invalid parser command boundary");
                ash_shell_context_end_parse(shell);
                ash_ast_destroy(command);
                return ash_input_parse_error(shell);
            }
            ash_input_parser_clear(state);
            state->checkpoint = parser;
        }
        status = ash_execute_ast(shell, command);
        ash_ast_destroy(command);
        /* Nested eval/source input consumes its own unit discard. */
        bool discard = ash_control_consume_unit_discard(shell, &status);
        ash_control_publish_status(shell, status);
        if (discard || line_continuation || ash_input_onecmd_boundary(shell)) {
            break;
        }
    }
    return (struct ash_input_unit_result){.state = ASH_INPUT_UNIT_EXECUTED, .status = status};
}

const char* ash_input_default_prompt(void) {
    return geteuid() == 0 ? "# " : "$ ";
}

static bool ash_input_print_prompt(struct ash_shell* shell, bool continuation) {
    const char* name = continuation ? "PS2" : "PS1";
    const char* prompt = ash_var_get(shell, name);
    if (prompt == NULL) {
        prompt = continuation ? "> " : ash_input_default_prompt();
    }
    char* expanded = NULL;
    if (!ash_expand_prompt(shell, name, prompt, ASH_EXPANSION_PROMPT, &expanded)) {
        return false;
    }
    if (expanded != NULL) {
        prompt = expanded;
    }
    fputs(prompt, stderr);
    fflush(stderr);
    free(expanded);
    return true;
}

static void ash_input_print_verbose(
    struct ash_shell* shell,
    const struct bx_text_buffer* line
) {
    if ((shell->options & ASH_SHELL_OPTION_VERBOSE) == 0u) {
        return;
    }
    bool needs_newline =
        line->length == 0u ||
        line->data[line->length - 1u] != '\n';
    if ((line->length != 0u &&
         fwrite(line->data, 1u, line->length, stderr) != line->length) ||
        (needs_newline && fputc('\n', stderr) == EOF) ||
        fflush(stderr) == EOF) {
        /* Failed echo does not discard input or determine command status. */
        clearerr(stderr);
    }
}

static int ash_input_execute_current(
    struct ash_shell* shell,
    bool prompt
) {
    int status = 0;
    struct bx_text_buffer logical_input;
    struct bx_text_buffer physical_line;
    bx_text_buffer_init(&logical_input);
    bx_text_buffer_init(&physical_line);
    struct ash_source_location pending_origin = {0};
    struct ash_input_parser parser = {0};

    while (!shell->should_exit && !ash_control_pending(shell)) {
        bool awaiting_more_input = logical_input.length != 0u;
        if (prompt && !awaiting_more_input && ash_shell_policy_runs_prompt_command(&shell->policy)) {
            const char* prompt_command = ash_var_get(
                shell,
                "PROMPT_COMMAND"
            );
            if (prompt_command != NULL && prompt_command[0] != '\0') {
                status = ash_input_execute_hook(
                    shell,
                    ASH_INPUT_PROMPT_COMMAND,
                    prompt_command
                );
                if (shell->should_exit) {
                    break;
                }
            }
        }
        if (prompt && !ash_input_print_prompt(shell, awaiting_more_input)) {
            status = 1;
            (void)ash_control_consume_unit_discard(shell, &status);
            ash_control_publish_status(shell, status);
            if (shell->should_exit || ash_control_pending(shell)) {
                break;
            }
        }

        struct ash_source_location line_origin =
            ash_input_next_location(shell);
        bool extending_logical_input = logical_input.length != 0u;
        struct bx_text_buffer* read_buffer =
            extending_logical_input ?
                &physical_line :
                &logical_input;
        if (prompt && ash_trap_signal_wait_readable(shell, fileno(shell->input_stack->source.file.stream), NULL) < 0) {
            if (errno == EINTR) {
                char* action = NULL;
                if (ash_trap_signal_prepare(shell, &action, true)) {
                    /* Top-level interactive signal traps are not user-installable. */
                    assert(action == NULL);
                    if (ash_control_consume_unit_discard(shell, &status)) {
                        ash_control_publish_status(shell, status);
                        ash_input_parser_clear(&parser);
                        bx_text_buffer_clear(&logical_input);
                        pending_origin = (struct ash_source_location){0};
                        fputc('\n', stderr);
                    }
                    continue;
                }
            }
            ash_exec_error(shell, "input wait", errno);
            status = 1;
            break;
        }
        ssize_t read_length = ash_input_read_line(
            shell,
            read_buffer
        );
        if (read_length < 0) {
            bool stream_error = ash_input_source_has_error(shell);
            if (stream_error || errno != 0) {
                ash_exec_error(shell, "getline", errno != 0 ? errno : EIO);
                status = stream_error && ash_input_primary_stream(ash_input_source_kind(shell)) && ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX) ? 128 : 1;
            }
            else if (logical_input.length != 0u) {
                struct ash_input_unit_result result = ash_input_execute_buffer(shell, &parser, pending_origin, logical_input.data, logical_input.length, ASH_INPUT_BOUNDARY_SOURCE_END, status);
                assert(result.state != ASH_INPUT_UNIT_NEEDS_MORE);
                status = result.status;
            }
            break;
        }

        if (!ash_source_location_valid(&line_origin)) {
            ash_diag(shell, "input source position overflow");
            status = 2;
            break;
        }
        ash_input_print_verbose(shell, read_buffer);
        if (!extending_logical_input) {
            pending_origin = line_origin;
        }
        else {
            assert((size_t)read_length == physical_line.length);
            struct bx_text_buffer grown;
            bx_text_buffer_init(&grown);
            struct bx_text_buffer* target = parser.checkpoint != NULL ? &grown : &logical_input;
            bool appended = (parser.checkpoint == NULL || bx_text_buffer_append_span(target, logical_input.data, logical_input.length)) &&
                            bx_text_buffer_append_span(target, physical_line.data, physical_line.length);
            if (appended && parser.checkpoint != NULL) {
                appended = ash_parser_extend_input(parser.checkpoint, target->data, target->length);
            }
            if (!appended) {
                int error = errno;
                bx_text_buffer_destroy(&grown);
                if (error == EOVERFLOW || error == EINVAL) {
                    ash_exec_error(shell, "logical input", error);
                }
                else {
                    ash_diag_oom(shell);
                }
                status = 2;
                break;
            }
            if (parser.checkpoint != NULL) {
                bx_text_buffer_destroy(&logical_input);
                logical_input = grown;
            }
        }

        struct ash_input_unit_result result = ash_input_execute_buffer(shell, &parser, pending_origin, logical_input.data, logical_input.length, ASH_INPUT_BOUNDARY_PHYSICAL_LINE, status);
        status = result.status;
        if (result.state == ASH_INPUT_UNIT_NEEDS_MORE) {
            continue;
        }

        bool onecmd_boundary = ash_input_onecmd_boundary(shell);
        ash_input_parser_clear(&parser);
        bx_text_buffer_clear(&logical_input);
        pending_origin = (struct ash_source_location){0};
        if (result.state == ASH_INPUT_UNIT_PARSE_ERROR &&
            !ash_shell_policy_has(
                &shell->policy,
                ASH_SHELL_POLICY_INTERACTIVE
            )) {
            break;
        }
        if (onecmd_boundary) {
            break;
        }
    }

    ash_input_parser_clear(&parser);
    bx_text_buffer_destroy(&physical_line);
    bx_text_buffer_destroy(&logical_input);
    if (ash_input_source_kind(shell) == ASH_INPUT_SOURCED_FILE) {
        (void)ash_control_consume_return(shell, &status);
    }
    return status;
}

int ash_input_execute_string(
    struct ash_shell* shell,
    enum ash_input_kind kind,
    const char* name,
    const char* text,
    size_t length
) {
    if (!ash_input_push_string_span(
            shell,
            kind,
            name,
            text,
            length
        )) {
        ash_diag_oom(shell);
        return 2;
    }
    bool sourced = kind == ASH_INPUT_SOURCED_FILE;
    shell->exit_trap_defer_depth += sourced ? 1u : 0u;
    int status = ash_input_execute_current(shell, false);
    ash_input_pop(shell);
    shell->exit_trap_defer_depth -= sourced ? 1u : 0u;
    return status;
}

FILE* ash_input_open_script(const char* path) {
    int fd = bx_fd_open_cloexec(path, O_RDONLY, 0);
    if (fd < 0)
        return NULL;
    /* Leave the portable shell redirection range (0..9) to the script. */
    if (fd < 10) {
        int moved = bx_fd_dup_cloexec_min(fd, 10);
        int error = errno;
        close(fd);
        if (moved < 0) {
            errno = error;
            return NULL;
        }
        fd = moved;
    }
    FILE* stream = fdopen(fd, "r");
    if (!stream) {
        int error = errno;
        close(fd);
        errno = error;
    }
    return stream;
}

/* Bash samples the first line, or two lines when the file starts with #!.
 * This is a bounded format check, not validation of the entire script. */
static bool ash_binary_prefix(const unsigned char* sample, size_t n) {
    if (n >= 4 && memcmp(sample, "\177ELF", 4) == 0)
        return true;
    unsigned lines = n >= 2 && sample[0] == '#' && sample[1] == '!' ? 2 : 1;
    for (size_t i = 0; i < n; ++i) {
        if (sample[i] == '\0')
            return true;
        if (sample[i] == '\n' && --lines == 0)
            break;
    }
    return false;
}

int ash_input_open_main_script(struct ash_shell* shell, const char* path, FILE** stream) {
    *stream = ash_input_open_script(path);
    bool bash = ash_shell_policy_is_bash(&shell->policy);
    if (*stream == NULL) {
        int error = errno;
        ash_exec_error(shell, path, error);
        if (bash)
            return error == ENOENT ? 127 : 126;
        return (error == ENOENT || error == ENOTDIR) && ash_shell_policy_noninteractive_posix(&shell->policy, false) ? 127 : 1;
    }
    if (!bash)
        return 0;

    int fd = fileno(*stream);
    struct stat st;
    const char* problem;
    if (fstat(fd, &st) != 0)
        problem = bx_strerror(errno);
    else if (S_ISDIR(st.st_mode))
        problem = bx_strerror(EISDIR);
    else if (S_ISREG(st.st_mode)) {
        unsigned char sample[80];
        ssize_t n;
        do {
            n = pread(fd, sample, sizeof(sample), 0);
        } while (n < 0 && errno == EINTR);
        if (n < 0 && errno != ESPIPE)
            problem = bx_strerror(errno);
        else if (n > 0 && ash_binary_prefix(sample, (size_t)n))
            problem = "cannot execute binary file";
        else
            return 0;
    }
    else
        return 0; /* Don't consume bytes from a FIFO, terminal or device. */

    /* At this point Bash identifies the opened script as both the diagnostic
     * source and the rejected operand. No parser frame has been pushed. */
    fprintf(stderr, "%s: %s: %s\n", path, path, problem);
    fclose(*stream);
    *stream = NULL;
    return 126;
}

int ash_input_execute_stream(
    struct ash_shell* shell,
    enum ash_input_kind kind,
    const char* name,
    FILE* stream,
    enum ash_input_stream_ownership ownership,
    bool prompt
) {
    if (stream != NULL && ash_input_primary_stream(kind)) {
        /* Main input must leave bytes after the current line for commands. */
        errno = 0;
        if (setvbuf(stream, NULL, _IONBF, 0u) != 0) {
            int error = errno != 0 ? errno : EIO;
            if (ownership == ASH_INPUT_TAKE_STREAM) {
                fclose(stream);
            }
            ash_exec_error(shell, "input buffering", error);
            return 2;
        }
    }
    if (!ash_input_push_file(
            shell,
            kind,
            name,
            stream,
            ownership
        )) {
        if (ownership == ASH_INPUT_TAKE_STREAM && stream != NULL) {
            fclose(stream);
        }
        ash_diag_oom(shell);
        return 2;
    }
    bool sourced = kind == ASH_INPUT_SOURCED_FILE;
    shell->exit_trap_defer_depth += sourced ? 1u : 0u;
    int status = ash_input_execute_current(shell, prompt);
    ash_input_pop(shell);
    shell->exit_trap_defer_depth -= sourced ? 1u : 0u;
    return status;
}

int ash_input_execute_hook(
    struct ash_shell* shell,
    enum ash_input_kind kind,
    const char* command
) {
    if ((kind != ASH_INPUT_PROMPT_COMMAND &&
         kind != ASH_INPUT_COMPLETION_HOOK) ||
        command == NULL) {
        errno = EINVAL;
        return 2;
    }
    return ash_input_execute_string(
        shell,
        kind,
        NULL,
        command,
        strlen(command)
    );
}
