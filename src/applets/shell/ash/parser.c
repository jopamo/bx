#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "applets/shell/ash/parser.h"
#include "applets/shell/ash/parser_internal.h"
#include "applets/shell/ash/variables.h"

struct ash_parse_stop {
    enum ash_token_kind token;
    enum ash_reserved_word words[4];
    bool require_separator;
    bool case_clause;
    bool complete_command;
};

/*
 * The lexer deliberately emits every spelling as ASH_TOKEN_WORD. Classify a
 * word only when the parser is at a grammar position that admits reserved
 * words. The bounded copy scans structured word provenance once and allocates
 * nothing on the parse hot path.
 */
static enum ash_reserved_word ash_parser_reserved_word(
    const struct ash_token* token
) {
    if (token == NULL || token->kind != ASH_TOKEN_WORD) {
        return ASH_RESERVED_NONE;
    }

    char spelling[sizeof("until")];
    size_t length = 0u;
    for (size_t i = 0u; i < token->word.count; i++) {
        const struct ash_word_part* part = &token->word.parts[i];
        if (part->kind != ASH_WORD_TEXT ||
            ash_word_part_is_quoted(part) ||
            part->length > sizeof(spelling) - 1u - length) {
            return ASH_RESERVED_NONE;
        }
        memcpy(spelling + length, part->text, part->length);
        length += part->length;
    }
    return ash_reserved_word_from_span(spelling, length);
}

enum ash_parser_result ash_parser_fail(
    struct ash_parser* parser,
    enum ash_parser_result result,
    struct ash_source_location location,
    const char* error
) {
    if (parser->result == ASH_PARSER_COMPLETE) {
        parser->result = result;
        parser->error_location = location;
        parser->error = error;
        ash_parser_discard_pending_here_documents(parser);
    }
    return parser->result;
}

static bool ash_parser_token_is_reserved(
    const struct ash_token* token
) {
    return ash_parser_reserved_word(token) != ASH_RESERVED_NONE;
}

static bool ash_parser_case_terminator(const struct ash_token* token, enum ash_case_terminator* result) {
    enum ash_case_terminator terminator;
    switch (token->kind) {
        case ASH_TOKEN_DSEMI:
            terminator = ASH_CASE_TERMINATE;
            break;
        case ASH_TOKEN_SEMI_AND:
            terminator = ASH_CASE_FALL_THROUGH;
            break;
        case ASH_TOKEN_DSEMI_AND:
            terminator = ASH_CASE_TEST_NEXT;
            break;
        default:
            return false;
    }
    if (result != NULL)
        *result = terminator;
    return true;
}

static bool ash_parser_at_stop(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
) {
    if (!ash_parser_prepare_command_alias(
            parser,
            ash_parser_token_is_reserved
        )) {
        return false;
    }
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return false;
    }
    enum ash_reserved_word word = ash_parser_reserved_word(token);
    if (word != ASH_RESERVED_NONE) {
        for (size_t i = 0u;
             i < sizeof(stop->words) / sizeof(stop->words[0]);
             i++) {
            if (stop->words[i] == word) {
                return true;
            }
        }
    }
    return (stop->token != ASH_TOKEN_EOF && token->kind == stop->token) || (stop->case_clause && ash_parser_case_terminator(token, NULL));
}

static bool ash_parser_at_end(struct ash_parser* parser) {
    struct ash_token* token = ash_parser_peek(parser);
    return token != NULL && token->kind == ASH_TOKEN_EOF;
}

/*
 * A token required before an unescaped newline is normally a fatal omission.
 * A terminal backslash-newline has already been removed by the lexer, so its
 * apparent EOF or partial word is only a physical-line boundary and may still
 * supply the required token.
 */
static enum ash_parser_result ash_parser_required_token_result(
    const struct ash_parser* parser,
    const struct ash_token* token
) {
    return token != NULL &&
        (token->kind == ASH_TOKEN_EOF || token->kind == ASH_TOKEN_WORD) &&
        ash_lexer_ended_with_line_continuation(&parser->lexer) ?
            ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR;
}

static void ash_parser_skip_newlines(struct ash_parser* parser) {
    while (true) {
        struct ash_token* token = ash_parser_peek(parser);
        if (token == NULL || token->kind != ASH_TOKEN_NEWLINE) {
            return;
        }
        struct ash_token consumed;
        (void)ash_parser_take(parser, &consumed);
        ash_token_destroy(&consumed);
    }
}

static struct ash_ast* ash_parse_list(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
);
static bool ash_token_spelling(const struct ash_token* token, const char* spelling) {
    if (token == NULL || token->kind != ASH_TOKEN_WORD)
        return false;
    size_t length = strlen(spelling);
    for (size_t i = 0; i < token->word.count; i++) {
        const struct ash_word_part* part = &token->word.parts[i];
        if (part->kind != ASH_WORD_TEXT || ash_word_part_is_quoted(part) ||
            part->length > length || memcmp(part->text, spelling, part->length) != 0)
            return false;
        spelling += part->length;
        length -= part->length;
    }
    return length == 0;
}

enum ash_command_keyword ash_parser_command_keyword(const struct ash_parser* parser, const struct ash_token* token) {
    if (parser->bash_command_keywords) {
        if (ash_token_spelling(token, "[["))
            return ASH_COMMAND_KEYWORD_CONDITIONAL;
        if (ash_token_spelling(token, "function"))
            return ASH_COMMAND_KEYWORD_FUNCTION;
    }
    return ASH_COMMAND_KEYWORD_NONE;
}

static void ash_parser_discard_token(struct ash_parser* parser) {
    struct ash_token token;
    (void)ash_parser_take(parser, &token);
    ash_token_destroy(&token);
}

static bool ash_condition_operand(struct ash_parser* parser, struct ash_token* operand) {
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL)
        return false;
    if (token->kind != ASH_TOKEN_WORD || ash_token_spelling(token, "]]")) {
        ash_parser_fail(parser, token->kind == ASH_TOKEN_EOF ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
                        token->location, "conditional operand expected");
        return false;
    }
    return ash_parser_take(parser, operand);
}

struct ash_conditional_parse {
    struct ash_parser* parser;
    unsigned nodes;
};

static struct ash_condition* ash_parse_condition_or(struct ash_conditional_parse*, unsigned);

static struct ash_condition* ash_condition_new(struct ash_conditional_parse* state,
                                               enum ash_condition_kind kind,
                                               struct ash_source_location location) {
    if (++state->nodes > 256u) {
        ash_parser_fail(state->parser, ASH_PARSER_ERROR, location, "conditional expression is too large");
        return NULL;
    }
    struct ash_condition* result = ash_condition_create(kind, location);
    if (result == NULL)
        ash_parser_fail(state->parser, ASH_PARSER_ERROR, location, "out of memory");
    return result;
}

static struct ash_condition* ash_condition_join(struct ash_conditional_parse* state,
                                                enum ash_condition_kind kind,
                                                struct ash_source_location location,
                                                struct ash_condition* left,
                                                struct ash_condition* right) {
    struct ash_condition* node = left != NULL &&
        (right != NULL || kind == ASH_CONDITION_NOT || kind == ASH_CONDITION_GROUP) ?
        ash_condition_new(state, kind, location) : NULL;
    if (node != NULL) {
        node->value.branches.left = left;
        node->value.branches.right = right;
    }
    else {
        ash_condition_destroy(left);
        ash_condition_destroy(right);
    }
    return node;
}

static struct ash_condition* ash_parse_condition_atom(struct ash_conditional_parse* state, unsigned depth) {
    struct ash_parser* parser = state->parser;
    ash_parser_skip_newlines(parser);
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL)
        return NULL;
    struct ash_source_location location = token->location;
    if (depth == 32u) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "conditional nesting limit reached");
        return NULL;
    }
    if (ash_token_spelling(token, "!")) {
        ash_parser_discard_token(parser);
        return ash_condition_join(state, ASH_CONDITION_NOT, location,
                                  ash_parse_condition_atom(state, depth + 1u), NULL);
    }
    if (token->kind == ASH_TOKEN_LPAREN) {
        ash_parser_discard_token(parser);
        struct ash_condition* nested = ash_parse_condition_or(state, depth + 1u);
        if (nested == NULL)
            return NULL;
        token = ash_parser_peek(parser);
        if (token == NULL || token->kind != ASH_TOKEN_RPAREN) {
            ash_parser_fail(parser, ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR, location,
                            "')' expected in conditional");
            ash_condition_destroy(nested);
            return NULL;
        }
        ash_parser_discard_token(parser);
        return ash_condition_join(state, ASH_CONDITION_GROUP, location, nested, NULL);
    }

    bool empty = ash_token_spelling(token, "-z");
    if (empty || ash_token_spelling(token, "-n")) {
        ash_parser_discard_token(parser);
        struct ash_token operand;
        if (!ash_condition_operand(parser, &operand))
            return NULL;
        struct ash_condition* node = ash_condition_new(state, ASH_CONDITION_UNARY, location);
        if (node != NULL)
            (void)ash_condition_take_unary(node, empty ? ASH_CONDITION_STRING_EMPTY :
                ASH_CONDITION_STRING_NONEMPTY, &operand.word);
        ash_token_destroy(&operand);
        return node;
    }

    struct ash_token left;
    if (!ash_condition_operand(parser, &left))
        return NULL;
    token = ash_parser_peek(parser);
    struct ash_condition* node = NULL;
    bool unequal = ash_token_spelling(token, "!=");
    bool regex = ash_token_spelling(token, "=~");
    if (regex || unequal || ash_token_spelling(token, "=") || ash_token_spelling(token, "==")) {
        ash_parser_discard_token(parser);
        struct ash_token right;
        parser->regex_operand = regex;
        bool have_right = ash_condition_operand(parser, &right);
        parser->regex_operand = false;
        if (have_right) {
            node = ash_condition_new(state, ASH_CONDITION_BINARY, location);
            if (node != NULL)
                (void)ash_condition_take_binary(node, regex ? ASH_CONDITION_STRING_REGEX :
                    unequal ? ASH_CONDITION_STRING_NOT_PATTERN :
                    ASH_CONDITION_STRING_PATTERN, &left.word, &right.word);
            ash_token_destroy(&right);
        }
    }
    else if (token != NULL) {
        node = ash_condition_new(state, ASH_CONDITION_WORD, location);
        if (node != NULL)
            (void)ash_condition_take_word(node, &left.word);
    }
    ash_token_destroy(&left);
    return node;
}

static struct ash_condition* ash_parse_condition_chain(struct ash_conditional_parse* state, unsigned depth,
                                                       bool conjunction) {
    struct ash_parser* parser = state->parser;
    struct ash_condition* left = conjunction ? ash_parse_condition_atom(state, depth) :
        ash_parse_condition_chain(state, depth, true);
    while (left != NULL) {
        ash_parser_skip_newlines(parser);
        struct ash_token* token = ash_parser_peek(parser);
        if (token == NULL || token->kind != (conjunction ? ASH_TOKEN_AND_IF : ASH_TOKEN_OR_IF))
            break;
        struct ash_source_location location = token->location;
        ash_parser_discard_token(parser);
        struct ash_condition* right = conjunction ? ash_parse_condition_atom(state, depth) :
            ash_parse_condition_chain(state, depth, true);
        left = ash_condition_join(state, conjunction ? ASH_CONDITION_AND : ASH_CONDITION_OR,
                                  location, left, right);
    }
    return left;
}

static struct ash_condition* ash_parse_condition_or(struct ash_conditional_parse* state, unsigned depth) {
    return ash_parse_condition_chain(state, depth, false);
}

static bool ash_parser_take_trailing_redirections(struct ash_parser*, struct ash_ast*);

static struct ash_ast* ash_parse_conditional_command(struct ash_parser* parser,
                                                    struct ash_source_location location) {
    ash_parser_discard_token(parser);
    struct ash_condition* root = ash_parse_condition_or(&(struct ash_conditional_parse){.parser = parser}, 0);
    if (root == NULL)
        return NULL;
    struct ash_token* next = ash_parser_peek(parser);
    if (!ash_token_spelling(next, "]]")) {
        ash_parser_fail(parser, ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
                        next != NULL ? next->location : location, "unsupported conditional operator or missing ']]'");
        ash_condition_destroy(root);
        return NULL;
    }
    ash_parser_discard_token(parser);
    struct ash_ast* node = ash_ast_create(ASH_AST_CONDITIONAL_COMMAND, location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        ash_condition_destroy(root);
        return NULL;
    }
    node->value.conditional_command.root = root;
    if (!ash_parser_take_trailing_redirections(parser, node)) {
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

static struct ash_ast* ash_parse_command(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
);

static bool ash_parser_consume_reserved(
    struct ash_parser* parser,
    enum ash_reserved_word expected,
    const char* error
) {
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return false;
    }
    if (ash_parser_reserved_word(token) != expected) {
        ash_parser_fail(
            parser,
            ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE :
                ash_parser_required_token_result(parser, token),
            token->location,
            error
        );
        return false;
    }
    struct ash_token consumed;
    (void)ash_parser_take(parser, &consumed);
    ash_token_destroy(&consumed);
    return true;
}

static bool ash_parser_take_redirection(
    struct ash_parser* parser,
    struct ash_redirection* redirection
) {
    *redirection = (struct ash_redirection){0};
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return false;
    }

    if (ash_token_is_redirection_prefix(token->kind)) {
        struct ash_token io;
        (void)ash_parser_take(parser, &io);
        struct ash_source_location io_location = io.location;
        redirection->prefix = (struct ash_redirection_prefix){
            .kind = io.kind == ASH_TOKEN_IO_NUMBER ?
                ASH_REDIRECTION_PREFIX_NUMBER :
                ASH_REDIRECTION_PREFIX_VARIABLE,
            .text = io.io_redirect,
            .location = io_location,
        };
        io.io_redirect = NULL;
        ash_token_destroy(&io);

        if (redirection->prefix.kind ==
            ASH_REDIRECTION_PREFIX_NUMBER) {
            char* end = NULL;
            errno = 0;
            long parsed = strtol(
                redirection->prefix.text,
                &end,
                10
            );
            if (errno != 0 ||
                end == redirection->prefix.text ||
                *end != '\0' ||
                parsed < 0 ||
                parsed > INT_MAX) {
                ash_parser_fail(
                    parser,
                    ASH_PARSER_ERROR,
                    io_location,
                    "invalid redirection fd"
                );
                ash_redirection_destroy(redirection);
                return false;
            }
        }

        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_redirection_destroy(redirection);
            return false;
        }
        if (!ash_token_is_redirection(token->kind)) {
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                token->location,
                "redirection operator expected after IO prefix"
            );
            ash_redirection_destroy(redirection);
            return false;
        }
    }
    else if (!ash_token_is_redirection(token->kind)) {
        return false;
    }

    struct ash_token operator;
    (void)ash_parser_take(parser, &operator);
    redirection->operator = operator.kind;
    redirection->location = operator.location;
    ash_token_destroy(&operator);

    token = ash_parser_peek(parser);
    if (token == NULL) {
        ash_redirection_destroy(redirection);
        return false;
    }
    if (token->kind == ASH_TOKEN_EOF || token->kind == ASH_TOKEN_NEWLINE) {
        ash_parser_fail(
            parser,
            ash_parser_required_token_result(parser, token),
            redirection->location,
            "redirection target expected"
        );
        ash_redirection_destroy(redirection);
        return false;
    }
    if (token->kind != ASH_TOKEN_WORD) {
        ash_parser_fail(
            parser,
            ASH_PARSER_ERROR,
            token->location,
            "redirection target must be a word"
        );
        ash_redirection_destroy(redirection);
        return false;
    }

    struct ash_token target;
    (void)ash_parser_take(parser, &target);
    if (ash_ast_word_take_syntax(
            &redirection->target,
            &target.word
        ) != 0) {
        ash_parser_fail(
            parser,
            ASH_PARSER_ERROR,
            target.location,
            "out of memory"
        );
        ash_token_destroy(&target);
        ash_redirection_destroy(redirection);
        return false;
    }
    ash_token_destroy(&target);
    if (!ash_parser_register_here_document(parser, redirection)) {
        ash_redirection_destroy(redirection);
        return false;
    }
    return true;
}

static bool ash_parser_take_trailing_redirections(
    struct ash_parser* parser,
    struct ash_ast* node
) {
    while (true) {
        struct ash_token* token = ash_parser_peek(parser);
        if (token == NULL) {
            return false;
        }
        if (!ash_token_is_redirection_prefix(token->kind) &&
            !ash_token_is_redirection(token->kind)) {
            return true;
        }

        struct ash_redirection redirection;
        if (!ash_parser_take_redirection(parser, &redirection)) {
            return false;
        }
        if (ash_ast_take_trailing_redirection(node, &redirection) != 0) {
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                redirection.location,
                "out of memory"
            );
            ash_redirection_destroy(&redirection);
            return false;
        }
    }
}

static char* ash_parser_word_name(struct ash_parser* parser, const struct ash_word* word) {
    size_t length = 0u;
    for (size_t i = 0u; i < word->count; i++) {
        const struct ash_word_part* part = &word->parts[i];
        if (part->kind != ASH_WORD_TEXT || ash_word_part_is_quoted(part)) {
            return NULL;
        }
        if (part->length > SIZE_MAX - length) {
            ash_parser_fail(parser, ASH_PARSER_ERROR, word->location, "out of memory");
            return NULL;
        }
        length += part->length;
    }
    if (length == SIZE_MAX) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, word->location, "out of memory");
        return NULL;
    }
    char* name = malloc(length + 1u);
    if (name == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, word->location, "out of memory");
        return NULL;
    }
    size_t offset = 0u;
    for (size_t i = 0u; i < word->count; i++) {
        memcpy(name + offset, word->parts[i].text, word->parts[i].length);
        offset += word->parts[i].length;
    }
    name[offset] = '\0';
    if (!ash_is_valid_name_span(name, length)) {
        free(name);
        return NULL;
    }
    return name;
}

static struct ash_ast* ash_parse_function_tail(struct ash_parser* parser, const struct ash_parse_stop* stop, struct ash_source_location location, char* name, enum ash_function_syntax syntax);

static struct ash_ast* ash_parse_simple(struct ash_parser* parser, const struct ash_parse_stop* stop, const struct ash_token* first) {
    struct ash_ast* node = ash_ast_create(ASH_AST_SIMPLE, first->location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, first->location, "out of memory");
        return NULL;
    }

    bool command_word_seen = false;
    while (true) {
        if (!ash_parser_prepare_alias(
                parser,
                !command_word_seen,
                false,
                NULL
            )) {
            ash_ast_destroy(node);
            return NULL;
        }
        struct ash_token* token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
        if (ash_token_is_redirection_prefix(token->kind) ||
            ash_token_is_redirection(token->kind)) {
            struct ash_redirection redirection;
            if (!ash_parser_take_redirection(parser, &redirection)) {
                ash_ast_destroy(node);
                return NULL;
            }
            if (ash_ast_simple_take_redirection(node, &redirection) != 0) {
                ash_parser_fail(
                    parser,
                    ASH_PARSER_ERROR,
                    redirection.location,
                    "out of memory"
                );
                ash_redirection_destroy(&redirection);
                ash_ast_destroy(node);
                return NULL;
            }
            continue;
        }
        if (token->kind != ASH_TOKEN_WORD) {
            break;
        }

        struct ash_token word_token;
        (void)ash_parser_take(parser, &word_token);
        bool assignment = !command_word_seen &&
            ash_word_is_assignment(&word_token.word);
        if (!assignment) {
            command_word_seen = true;
        }
        if (ash_ast_simple_take_word(
                node,
                &word_token.word,
                assignment
            ) != 0) {
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                word_token.location,
                "out of memory"
            );
            ash_token_destroy(&word_token);
            ash_ast_destroy(node);
            return NULL;
        }
        ash_token_destroy(&word_token);
        if (node->value.simple.count == 1u && parser->alias_frame_count == 0u && parser->lexer.line > node->location.line)
            node->value.simple.first_word_end = ash_lexer_current_location(&parser->lexer);

        token = ash_parser_peek(parser);
        if (node->value.simple.count == 1u && !assignment &&
            token != NULL && token->kind == ASH_TOKEN_LPAREN) {
            char* function_name = ash_parser_word_name(parser, &node->value.simple.items[0].value.word.syntax);
            if (function_name == NULL) {
                if (parser->result != ASH_PARSER_COMPLETE) {
                    ash_ast_destroy(node);
                    return NULL;
                }
                continue;
            }

            struct ash_source_location location = node->location;
            ash_ast_destroy(node);
            return ash_parse_function_tail(parser, stop, location, function_name, ASH_FUNCTION_POSIX);
        }
    }

    if (node->value.simple.count == 0u) {
        struct ash_token* token = ash_parser_peek(parser);
        const char* error = "command expected";
        if (token != NULL && token->kind != ASH_TOKEN_EOF) {
            error = "syntax error near unexpected token";
        }
        ash_parser_fail(
            parser,
            ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
            (token != NULL) ? token->location : node->location,
            error
        );
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

static bool ash_parser_take_case_pattern(
    struct ash_parser* parser,
    struct ash_case_clause* clause
) {
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return false;
    }
    if (token->kind != ASH_TOKEN_WORD) {
        ash_parser_fail(
            parser,
            ash_parser_required_token_result(parser, token),
            token->location,
            "case pattern expected"
        );
        return false;
    }

    struct ash_token pattern;
    (void)ash_parser_take(parser, &pattern);
    if (ash_case_clause_take_pattern(clause, &pattern.word) != 0) {
        ash_parser_fail(
            parser,
            ASH_PARSER_ERROR,
            pattern.location,
            "out of memory"
        );
        ash_token_destroy(&pattern);
        return false;
    }
    ash_token_destroy(&pattern);
    return true;
}

static struct ash_ast* ash_parser_empty_list(
    struct ash_parser* parser,
    struct ash_source_location location
) {
    struct ash_ast* list = ash_ast_create(ASH_AST_LIST, location);
    if (list == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
    }
    return list;
}

static struct ash_ast* ash_parse_case_after_keyword(
    struct ash_parser* parser,
    struct ash_source_location location
) {
    struct ash_ast* node = ash_ast_create(ASH_AST_CASE, location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        return NULL;
    }

    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        ash_ast_destroy(node);
        return NULL;
    }
    if (token->kind != ASH_TOKEN_WORD) {
        ash_parser_fail(
            parser,
            ash_parser_required_token_result(parser, token),
            token->location,
            "word expected after 'case'"
        );
        ash_ast_destroy(node);
        return NULL;
    }
    struct ash_token subject;
    (void)ash_parser_take(parser, &subject);
    if (ash_ast_case_take_subject(node, &subject.word) != 0) {
        ash_parser_fail(
            parser,
            ASH_PARSER_ERROR,
            subject.location,
            "out of memory"
        );
        ash_token_destroy(&subject);
        ash_ast_destroy(node);
        return NULL;
    }
    ash_token_destroy(&subject);

    ash_parser_skip_newlines(parser);
    if (!ash_parser_consume_reserved(
            parser,
            ASH_RESERVED_IN,
            "'in' expected"
        )) {
        ash_ast_destroy(node);
        return NULL;
    }
    ash_parser_skip_newlines(parser);

    while (true) {
        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
        if (ash_parser_reserved_word(token) == ASH_RESERVED_ESAC) {
            struct ash_token keyword;
            (void)ash_parser_take(parser, &keyword);
            ash_token_destroy(&keyword);
            break;
        }
        if (token->kind == ASH_TOKEN_EOF) {
            ash_parser_fail(
                parser,
                ASH_PARSER_INCOMPLETE,
                token->location,
                "'esac' expected"
            );
            ash_ast_destroy(node);
            return NULL;
        }

        struct ash_case_clause clause = {0};
        if (token->kind == ASH_TOKEN_LPAREN) {
            struct ash_token opening;
            (void)ash_parser_take(parser, &opening);
            ash_token_destroy(&opening);
        }
        if (!ash_parser_take_case_pattern(parser, &clause)) {
            ash_case_clause_destroy(&clause);
            ash_ast_destroy(node);
            return NULL;
        }
        while (true) {
            token = ash_parser_peek(parser);
            if (token == NULL) {
                ash_case_clause_destroy(&clause);
                ash_ast_destroy(node);
                return NULL;
            }
            if (token->kind != ASH_TOKEN_PIPE) {
                break;
            }
            struct ash_token separator;
            (void)ash_parser_take(parser, &separator);
            ash_token_destroy(&separator);
            if (!ash_parser_take_case_pattern(parser, &clause)) {
                ash_case_clause_destroy(&clause);
                ash_ast_destroy(node);
                return NULL;
            }
        }
        token = ash_parser_peek(parser);
        if (token == NULL || token->kind != ASH_TOKEN_RPAREN) {
            ash_parser_fail(
                parser,
                ash_parser_required_token_result(parser, token),
                token != NULL ? token->location : location,
                "')' expected after case pattern"
            );
            ash_case_clause_destroy(&clause);
            ash_ast_destroy(node);
            return NULL;
        }
        struct ash_token closing;
        (void)ash_parser_take(parser, &closing);
        struct ash_source_location body_location = closing.location;
        ash_token_destroy(&closing);
        ash_parser_skip_newlines(parser);

        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_case_clause_destroy(&clause);
            ash_ast_destroy(node);
            return NULL;
        }
        bool empty = ash_parser_case_terminator(token, NULL) || ash_parser_reserved_word(token) == ASH_RESERVED_ESAC;
        clause.body = empty ? ash_parser_empty_list(parser, body_location)
                            : ash_parse_list(parser, &(struct ash_parse_stop){
                                                         .words = {ASH_RESERVED_ESAC},
                                                         .case_clause = true,
                                                     });
        if (clause.body == NULL) {
            ash_case_clause_destroy(&clause);
            ash_ast_destroy(node);
            return NULL;
        }

        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_case_clause_destroy(&clause);
            ash_ast_destroy(node);
            return NULL;
        }
        if (ash_parser_case_terminator(token, &clause.terminator)) {
            struct ash_token terminator;
            (void)ash_parser_take(parser, &terminator);
            ash_token_destroy(&terminator);
            ash_parser_skip_newlines(parser);
        }
        if (ash_ast_case_take_clause(node, &clause) != 0) {
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                body_location,
                "out of memory"
            );
            ash_case_clause_destroy(&clause);
            ash_ast_destroy(node);
            return NULL;
        }
    }

    if (!ash_parser_take_trailing_redirections(parser, node)) {
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

static struct ash_ast* ash_parse_group(
    struct ash_parser* parser,
    enum ash_ast_kind kind,
    struct ash_source_location location,
    struct ash_parse_stop stop
) {
    ash_parser_skip_newlines(parser);
    struct ash_ast* body = ash_parse_list(parser, &stop);
    if (body == NULL) {
        return NULL;
    }

    struct ash_token* closing = ash_parser_peek(parser);
    if (closing == NULL) {
        ash_ast_destroy(body);
        return NULL;
    }
    if (!ash_parser_at_stop(parser, &stop)) {
        ash_parser_fail(
            parser,
            ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
            closing->location,
            (kind == ASH_AST_SUBSHELL) ?
                "closing parenthesis expected" : "closing brace expected"
        );
        ash_ast_destroy(body);
        return NULL;
    }

    struct ash_token consumed;
    (void)ash_parser_take(parser, &consumed);
    ash_token_destroy(&consumed);

    struct ash_ast* node = ash_ast_create(kind, location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        ash_ast_destroy(body);
        return NULL;
    }
    node->value.group.body = body;
    if (!ash_parser_take_trailing_redirections(parser, node)) {
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

static struct ash_ast* ash_parse_if_after_keyword(
    struct ash_parser* parser,
    struct ash_source_location location
) {
    struct ash_ast* root = NULL;
    struct ash_ast** branch = &root;
    while (true) {
        struct ash_ast* node = ash_ast_create(ASH_AST_IF, location);
        if (node == NULL) {
            ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
            goto fail;
        }
        *branch = node;
        node->value.conditional.condition = ash_parse_list(parser, &(struct ash_parse_stop){
                                                                       .words = {ASH_RESERVED_THEN},
                                                                       .require_separator = true,
                                                                   });
        if (node->value.conditional.condition == NULL || !ash_parser_consume_reserved(parser, ASH_RESERVED_THEN, "'then' expected")) {
            goto fail;
        }
        node->value.conditional.then_branch = ash_parse_list(parser, &(struct ash_parse_stop){
                                                                         .words =
                                                                             {
                                                                                 ASH_RESERVED_ELIF,
                                                                                 ASH_RESERVED_ELSE,
                                                                                 ASH_RESERVED_FI,
                                                                             },
                                                                         .require_separator = true,
                                                                     });
        if (node->value.conditional.then_branch == NULL) {
            goto fail;
        }
        struct ash_token* ending = ash_parser_peek(parser);
        if (ending == NULL) {
            goto fail;
        }
        enum ash_reserved_word ending_word = ash_parser_reserved_word(ending);
        if (ending_word == ASH_RESERVED_ELIF) {
            location = ending->location;
            struct ash_token keyword;
            (void)ash_parser_take(parser, &keyword);
            ash_token_destroy(&keyword);
            branch = &node->value.conditional.else_branch;
            continue;
        }
        if (ending_word == ASH_RESERVED_ELSE) {
            struct ash_token keyword;
            (void)ash_parser_take(parser, &keyword);
            ash_token_destroy(&keyword);
            node->value.conditional.else_branch = ash_parse_list(parser, &(struct ash_parse_stop){
                                                                             .words = {ASH_RESERVED_FI},
                                                                             .require_separator = true,
                                                                         });
            if (node->value.conditional.else_branch == NULL) {
                goto fail;
            }
        }
        if (!ash_parser_consume_reserved(parser, ASH_RESERVED_FI, "'fi' expected")) {
            goto fail;
        }
        return root;
    }

fail:
    ash_ast_destroy(root);
    return NULL;
}

static struct ash_ast* ash_parse_loop_after_keyword(
    struct ash_parser* parser,
    struct ash_source_location location,
    enum ash_ast_kind kind
) {
    struct ash_ast* condition = ash_parse_list(
        parser,
        &(struct ash_parse_stop){
            .words = {ASH_RESERVED_DO},
            .require_separator = true,
        }
    );
    if (condition == NULL ||
        !ash_parser_consume_reserved(
            parser,
            ASH_RESERVED_DO,
            "'do' expected"
        )) {
        ash_ast_destroy(condition);
        return NULL;
    }
    struct ash_ast* body = ash_parse_list(
        parser,
        &(struct ash_parse_stop){
            .words = {ASH_RESERVED_DONE},
            .require_separator = true,
        }
    );
    if (body == NULL ||
        !ash_parser_consume_reserved(
            parser,
            ASH_RESERVED_DONE,
            "'done' expected"
        )) {
        ash_ast_destroy(condition);
        ash_ast_destroy(body);
        return NULL;
    }

    struct ash_ast* node = ash_ast_create(kind, location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        ash_ast_destroy(condition);
        ash_ast_destroy(body);
        return NULL;
    }
    node->value.loop.condition = condition;
    node->value.loop.body = body;
    if (!ash_parser_take_trailing_redirections(parser, node)) {
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

static char* ash_parser_take_name(
    struct ash_parser* parser,
    const char* error
) {
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return NULL;
    }
    if (token->kind != ASH_TOKEN_WORD) {
        ash_parser_fail(
            parser,
            ash_parser_required_token_result(parser, token),
            token->location,
            error
        );
        return NULL;
    }

    char* name = ash_parser_word_name(parser, &token->word);
    if (name == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, token->location, error);
        return NULL;
    }

    struct ash_token consumed;
    (void)ash_parser_take(parser, &consumed);
    ash_token_destroy(&consumed);
    return name;
}

static struct ash_ast* ash_parse_for_after_keyword(
    struct ash_parser* parser,
    struct ash_source_location location
) {
    struct ash_ast* node = ash_ast_create(ASH_AST_FOR, location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        return NULL;
    }
    char* name = ash_parser_take_name(
        parser,
        "valid name expected after 'for'"
    );
    if (name == NULL ||
        ash_ast_for_take_name(node, &name) != 0) {
        free(name);
        ash_ast_destroy(node);
        return NULL;
    }

    bool explicit_words = false;
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        ash_ast_destroy(node);
        return NULL;
    }
    bool header_linebreak = token->kind == ASH_TOKEN_NEWLINE;
    if (header_linebreak) {
        ash_parser_skip_newlines(parser);
        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
    }
    if (ash_parser_reserved_word(token) == ASH_RESERVED_IN) {
        struct ash_token keyword;
        (void)ash_parser_take(parser, &keyword);
        ash_token_destroy(&keyword);
        explicit_words = true;

        while (true) {
            token = ash_parser_peek(parser);
            if (token == NULL) {
                ash_ast_destroy(node);
                return NULL;
            }
            if (token->kind == ASH_TOKEN_SEMI ||
                token->kind == ASH_TOKEN_NEWLINE) {
                break;
            }
            if (token->kind != ASH_TOKEN_WORD) {
                ash_parser_fail(parser, token->kind == ASH_TOKEN_EOF ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR, token->location, "word or separator expected in for list");
                ash_ast_destroy(node);
                return NULL;
            }
            struct ash_token word;
            (void)ash_parser_take(parser, &word);
            if (ash_ast_for_take_word(node, &word.word) != 0) {
                ash_parser_fail(
                    parser,
                    ASH_PARSER_ERROR,
                    word.location,
                    "out of memory"
                );
                ash_token_destroy(&word);
                ash_ast_destroy(node);
                return NULL;
            }
            ash_token_destroy(&word);
        }
    }

    token = ash_parser_peek(parser);
    if (token == NULL) {
        ash_ast_destroy(node);
        return NULL;
    }
    bool separated = !explicit_words && header_linebreak;
    if (!separated && token->kind != ASH_TOKEN_SEMI && token->kind != ASH_TOKEN_NEWLINE && (explicit_words || ash_parser_reserved_word(token) != ASH_RESERVED_DO)) {
        ash_parser_fail(
            parser,
            ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
            token->location,
            "separator expected before 'do'"
        );
        ash_ast_destroy(node);
        return NULL;
    }
    if (!separated && token->kind == ASH_TOKEN_SEMI) {
        struct ash_token separator;
        (void)ash_parser_take(parser, &separator);
        ash_token_destroy(&separator);
    }
    ash_parser_skip_newlines(parser);

    if (!ash_parser_consume_reserved(
            parser,
            ASH_RESERVED_DO,
            "'do' expected"
        )) {
        ash_ast_destroy(node);
        return NULL;
    }
    struct ash_ast* body = ash_parse_list(
        parser,
        &(struct ash_parse_stop){
            .words = {ASH_RESERVED_DONE},
            .require_separator = true,
        }
    );
    if (body == NULL ||
        !ash_parser_consume_reserved(
            parser,
            ASH_RESERVED_DONE,
            "'done' expected"
        )) {
        ash_ast_destroy(body);
        ash_ast_destroy(node);
        return NULL;
    }
    if (ash_ast_for_take_body(node, &body, explicit_words) != 0) {
        ash_parser_fail(
            parser,
            ASH_PARSER_ERROR,
            location,
            "out of memory"
        );
        ash_ast_destroy(body);
        ash_ast_destroy(node);
        return NULL;
    }
    if (!ash_parser_take_trailing_redirections(parser, node)) {
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

/* Takes ownership of name. Both header forms install the same deferred body. */
static struct ash_ast* ash_parse_function_tail(struct ash_parser* parser, const struct ash_parse_stop* stop, struct ash_source_location location, char* name, enum ash_function_syntax syntax) {
    struct ash_ast* body = NULL;
    struct ash_ast* function = NULL;
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL)
        goto fail;
    if (token->kind == ASH_TOKEN_LPAREN) {
        struct ash_source_location opening = token->location;
        ash_parser_discard_token(parser);
        token = ash_parser_peek(parser);
        if (token == NULL)
            goto fail;
        if (token->kind == ASH_TOKEN_RPAREN) {
            ash_parser_discard_token(parser);
            if (syntax == ASH_FUNCTION_KEYWORD)
                syntax = ASH_FUNCTION_KEYWORD_WITH_PARENS;
        }
        else if (syntax == ASH_FUNCTION_KEYWORD) {
            /* In `function f (command)`, the parentheses are the body. */
            body = ash_parse_group(parser, ASH_AST_SUBSHELL, opening, (struct ash_parse_stop){.token = ASH_TOKEN_RPAREN});
            if (body == NULL)
                goto fail;
        }
        else {
            ash_parser_fail(parser, ash_parser_required_token_result(parser, token), token->location, "')' expected in function definition");
            goto fail;
        }
    }
    if (body == NULL) {
        ash_parser_skip_newlines(parser);
        body = ash_parse_command(parser, stop);
        if (body == NULL)
            goto fail;
        if (body->kind == ASH_AST_SIMPLE || body->kind == ASH_AST_FUNCTION) {
            ash_parser_fail(parser, ASH_PARSER_ERROR, body->location, "compound command expected after function name");
            goto fail;
        }
    }
    function = ash_ast_create(ASH_AST_FUNCTION, location);
    if (function == NULL || ash_ast_function_take(function, &name, syntax, &body) != 0) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        goto fail;
    }
    return function;

fail:
    free(name);
    ash_ast_destroy(body);
    ash_ast_destroy(function);
    return NULL;
}

static struct ash_ast* ash_parse_command(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
) {
    if (!ash_parser_prepare_command_alias(
            parser,
            ash_parser_token_is_reserved
        )) {
        return NULL;
    }
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return NULL;
    }
    enum ash_command_keyword command_keyword = ash_parser_command_keyword(parser, token);
    if (command_keyword == ASH_COMMAND_KEYWORD_CONDITIONAL)
        return ash_parse_conditional_command(parser, token->location);
    if (command_keyword == ASH_COMMAND_KEYWORD_FUNCTION) {
        struct ash_source_location location = token->location;
        ash_parser_discard_token(parser);
        token = ash_parser_peek(parser);
        if (token == NULL)
            return NULL;
        char* name = token->kind == ASH_TOKEN_WORD ? ash_parser_word_name(parser, &token->word) : NULL;
        if (name == NULL) {
            ash_parser_fail(parser, ash_parser_required_token_result(parser, token), token->location, "function name expected");
            return NULL;
        }
        ash_parser_discard_token(parser);
        return ash_parse_function_tail(parser, stop, location, name, ASH_FUNCTION_KEYWORD);
    }
    if (token->kind == ASH_TOKEN_LPAREN) {
        struct ash_source_location location = token->location;
        ash_parser_discard_token(parser);
        return ash_parse_group(
            parser,
            ASH_AST_SUBSHELL,
            location,
            (struct ash_parse_stop){
                .token = ASH_TOKEN_RPAREN,
                .require_separator = false,
            }
        );
    }
    enum ash_reserved_word word = ash_parser_reserved_word(token);
    switch (word) {
        case ASH_RESERVED_LBRACE: {
            struct ash_source_location location = token->location;
            ash_parser_discard_token(parser);
            return ash_parse_group(
                parser,
                ASH_AST_BRACE_GROUP,
                location,
                (struct ash_parse_stop){
                    .token = ASH_TOKEN_EOF,
                    .words = {ASH_RESERVED_RBRACE},
                    .require_separator = true,
                }
            );
        }
        case ASH_RESERVED_IF: {
            struct ash_source_location location = token->location;
            ash_parser_discard_token(parser);
            struct ash_ast* node =
                ash_parse_if_after_keyword(parser, location);
            if (node != NULL &&
                !ash_parser_take_trailing_redirections(parser, node)) {
                ash_ast_destroy(node);
                return NULL;
            }
            return node;
        }
        case ASH_RESERVED_WHILE:
        case ASH_RESERVED_UNTIL: {
            enum ash_ast_kind kind =
                word == ASH_RESERVED_WHILE ?
                    ASH_AST_WHILE : ASH_AST_UNTIL;
            struct ash_source_location location = token->location;
            ash_parser_discard_token(parser);
            return ash_parse_loop_after_keyword(
                parser,
                location,
                kind
            );
        }
        case ASH_RESERVED_FOR: {
            struct ash_source_location location = token->location;
            ash_parser_discard_token(parser);
            return ash_parse_for_after_keyword(parser, location);
        }
        case ASH_RESERVED_CASE: {
            struct ash_source_location location = token->location;
            ash_parser_discard_token(parser);
            return ash_parse_case_after_keyword(parser, location);
        }
        case ASH_RESERVED_NONE:
            return ash_parse_simple(parser, stop, token);
        case ASH_RESERVED_BANG:
        case ASH_RESERVED_RBRACE:
        case ASH_RESERVED_DO:
        case ASH_RESERVED_DONE:
        case ASH_RESERVED_ELIF:
        case ASH_RESERVED_ELSE:
        case ASH_RESERVED_ESAC:
        case ASH_RESERVED_FI:
        case ASH_RESERVED_IN:
        case ASH_RESERVED_THEN:
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                token->location,
                "syntax error near unexpected token"
            );
            return NULL;
    }
    return NULL;
}

static struct ash_ast* ash_parse_pipeline(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
) {
    if (!ash_parser_prepare_command_alias(
            parser,
            ash_parser_token_is_reserved
        )) {
        return NULL;
    }
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return NULL;
    }
    struct ash_source_location location = token->location;
    bool negated = false;
    while (ash_parser_reserved_word(token) == ASH_RESERVED_BANG) {
        struct ash_token bang;
        (void)ash_parser_take(parser, &bang);
        ash_token_destroy(&bang);
        negated = !negated;
        if (parser->extended_pipeline_negation) {
            ash_parser_skip_newlines(parser);
        }
        bool prepared =
            parser->extended_pipeline_negation ? ash_parser_prepare_command_alias(parser, ash_parser_token_is_reserved) : ash_parser_prepare_alias(parser, true, true, ash_parser_token_is_reserved);
        if (!prepared) {
            return NULL;
        }
        token = ash_parser_peek(parser);
        if (token == NULL) {
            return NULL;
        }
        if (!parser->extended_pipeline_negation) {
            if (token->kind == ASH_TOKEN_NEWLINE) {
                ash_parser_fail(parser, ASH_PARSER_ERROR, token->location, "syntax error near unexpected token");
                return NULL;
            }
            break;
        }
    }

    struct ash_ast* node = ash_ast_create(ASH_AST_PIPELINE, location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        return NULL;
    }
    node->value.pipeline.negated = negated;

    struct ash_ast* command = ash_parse_command(parser, stop);
    if (command == NULL ||
        ash_ast_pipeline_take(node, &command, ASH_PIPE_STDOUT) != 0) {
        ash_ast_destroy(command);
        if (parser->result == ASH_PARSER_COMPLETE) {
            ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
        }
        ash_ast_destroy(node);
        return NULL;
    }

    while (true) {
        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
        if (token->kind != ASH_TOKEN_PIPE &&
            token->kind != ASH_TOKEN_PIPE_AND) {
            break;
        }
        enum ash_pipe_operator operator_before =
            (token->kind == ASH_TOKEN_PIPE_AND) ?
                ASH_PIPE_STDOUT_STDERR : ASH_PIPE_STDOUT;
        struct ash_source_location operator_location = token->location;
        struct ash_token operator;
        (void)ash_parser_take(parser, &operator);
        ash_token_destroy(&operator);
        ash_parser_skip_newlines(parser);

        command = ash_parse_command(parser, stop);
        if (command == NULL) {
            if (parser->result == ASH_PARSER_COMPLETE) {
                ash_parser_fail(
                    parser,
                    ash_parser_at_end(parser) ?
                        ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
                    operator_location,
                    "command expected after pipe"
                );
            }
            else if (parser->result == ASH_PARSER_INCOMPLETE) {
                parser->error_location = operator_location;
                parser->error = "command expected after pipe";
            }
            else if (parser->error != NULL &&
                     strcmp(
                         parser->error,
                         "syntax error near unexpected token"
                     ) == 0) {
                parser->error_location = operator_location;
                parser->error = "command expected after pipe";
            }
            ash_ast_destroy(node);
            return NULL;
        }
        if (ash_ast_pipeline_take(
                node,
                &command,
                operator_before
            ) != 0) {
            ash_ast_destroy(command);
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                operator_location,
                "out of memory"
            );
            ash_ast_destroy(node);
            return NULL;
        }
    }
    return node;
}

static struct ash_ast* ash_parse_and_or(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
) {
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return NULL;
    }
    struct ash_ast* node = ash_ast_create(ASH_AST_AND_OR, token->location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, token->location, "out of memory");
        return NULL;
    }

    struct ash_ast* pipeline = ash_parse_pipeline(parser, stop);
    if (pipeline == NULL ||
        ash_ast_and_or_take(node, &pipeline, ASH_AND_IF) != 0) {
        if (parser->result == ASH_PARSER_COMPLETE) {
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                node->location,
                "out of memory"
            );
        }
        ash_ast_destroy(pipeline);
        ash_ast_destroy(node);
        return NULL;
    }

    while (true) {
        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
        if (token->kind != ASH_TOKEN_AND_IF &&
            token->kind != ASH_TOKEN_OR_IF) {
            break;
        }
        enum ash_and_or_operator operator_before =
            (token->kind == ASH_TOKEN_AND_IF) ? ASH_AND_IF : ASH_OR_IF;
        struct ash_source_location operator_location = token->location;
        struct ash_token operator;
        (void)ash_parser_take(parser, &operator);
        ash_token_destroy(&operator);
        ash_parser_skip_newlines(parser);

        pipeline = ash_parse_pipeline(parser, stop);
        if (pipeline == NULL) {
            if (parser->result == ASH_PARSER_COMPLETE) {
                ash_parser_fail(
                    parser,
                    ash_parser_at_end(parser) ?
                        ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
                    operator_location,
                    "pipeline expected after AND-OR operator"
                );
            }
            else if (parser->result == ASH_PARSER_INCOMPLETE) {
                parser->error_location = operator_location;
                parser->error = "pipeline expected after AND-OR operator";
            }
            ash_ast_destroy(node);
            return NULL;
        }
        if (ash_ast_and_or_take(
                node,
                &pipeline,
                operator_before
            ) != 0) {
            ash_ast_destroy(pipeline);
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                operator_location,
                "out of memory"
            );
            ash_ast_destroy(node);
            return NULL;
        }
    }
    return node;
}

static struct ash_ast* ash_parse_list(
    struct ash_parser* parser,
    const struct ash_parse_stop* stop
) {
    ash_parser_skip_newlines(parser);
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL) {
        return NULL;
    }
    struct ash_ast* node = ash_ast_create(ASH_AST_LIST, token->location);
    if (node == NULL) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, token->location, "out of memory");
        return NULL;
    }

    while (!ash_parser_at_end(parser) && !ash_parser_at_stop(parser, stop)) {
        struct ash_ast* command = ash_parse_and_or(parser, stop);
        if (command == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
        if (ash_ast_list_take(node, &command) != 0) {
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                command->location,
                "out of memory"
            );
            ash_ast_destroy(command);
            ash_ast_destroy(node);
            return NULL;
        }

        token = ash_parser_peek(parser);
        if (token == NULL) {
            ash_ast_destroy(node);
            return NULL;
        }
        bool had_separator = token->kind == ASH_TOKEN_AMP ||
            token->kind == ASH_TOKEN_SEMI || token->kind == ASH_TOKEN_NEWLINE;
        if (had_separator) {
            if (token->kind == ASH_TOKEN_AMP) {
                node->value.list.entries[node->value.list.count - 1u].asynchronous = true;
            }
            struct ash_token separator;
            bool taken = ash_parser_take(parser, &separator);
            bool newline = separator.kind == ASH_TOKEN_NEWLINE;
            ash_token_destroy(&separator);
            if (!taken) {
                ash_ast_destroy(node);
                return NULL;
            }
            if (stop->complete_command) {
                if (newline) {
                    break;
                }
                if (!ash_parser_prepare_alias(parser, true, true, ash_parser_token_is_reserved)) {
                    ash_ast_destroy(node);
                    return NULL;
                }
                token = ash_parser_peek(parser);
                if (token == NULL) {
                    ash_ast_destroy(node);
                    return NULL;
                }
                if (token->kind == ASH_TOKEN_NEWLINE) {
                    struct ash_token closing_newline;
                    taken = ash_parser_take(parser, &closing_newline);
                    ash_token_destroy(&closing_newline);
                    if (!taken) {
                        ash_ast_destroy(node);
                        return NULL;
                    }
                    break;
                }
            }
            ash_parser_skip_newlines(parser);
        }

        if (ash_parser_at_end(parser) || ash_parser_at_stop(parser, stop)) {
            if (stop->require_separator && !had_separator) {
                token = ash_parser_peek(parser);
                ash_parser_fail(
                    parser,
                    ash_parser_required_token_result(parser, token),
                    (token != NULL) ? token->location : node->location,
                    "separator expected before closing token"
                );
                ash_ast_destroy(node);
                return NULL;
            }
            break;
        }
        if (!had_separator) {
            token = ash_parser_peek(parser);
            ash_parser_fail(
                parser,
                ASH_PARSER_ERROR,
                (token != NULL) ? token->location : node->location,
                "command separator expected"
            );
            ash_ast_destroy(node);
            return NULL;
        }
    }

    if (node->value.list.count == 0u) {
        token = ash_parser_peek(parser);
        ash_parser_fail(
            parser,
            ash_parser_at_end(parser) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
            (token != NULL) ? token->location : node->location,
            "command expected"
        );
        ash_ast_destroy(node);
        return NULL;
    }
    return node;
}

void ash_parser_init_at_with_config(
    struct ash_parser* parser,
    struct ash_source_location origin,
    const char* input,
    size_t length,
    const struct ash_parser_config* config
) {
    assert(config != NULL);
    assert(ash_lexer_options_valid(&config->lexer));
    *parser = (struct ash_parser){
        .result = ASH_PARSER_COMPLETE,
        .extended_pipeline_negation = config->extended_pipeline_negation,
        .bash_command_keywords = config->bash_command_keywords,
    };
    ash_parser_alias_state_init(parser, config->aliases);
    ash_lexer_init_at_with_options(
        &parser->lexer,
        origin,
        input,
        length,
        &config->lexer
    );
}

void ash_parser_init_at(
    struct ash_parser* parser,
    struct ash_source_location origin,
    const char* input,
    size_t length
) {
    ash_parser_init_at_with_config(
        parser,
        origin,
        input,
        length,
        &(const struct ash_parser_config){0}
    );
}

void ash_parser_init(
    struct ash_parser* parser,
    const char* source_name,
    const char* input,
    size_t length
) {
    ash_parser_init_at(
        parser,
        (struct ash_source_location){
            .source = source_name != NULL ? source_name : "<input>",
            .line = 1u,
            .column = 1u,
        },
        input,
        length
    );
}

void ash_parser_destroy(struct ash_parser* parser) {
    ash_parser_here_document_state_destroy(parser);
    ash_parser_alias_state_destroy(parser);
    parser->complete_command_boundary = false;
}

enum ash_parser_result ash_parser_parse_complete_command(struct ash_parser* parser, struct ash_ast** command) {
    *command = NULL;
    parser->complete_command_boundary = false;
    ash_parser_skip_newlines(parser);
    if (!ash_parser_prepare_command_alias(
            parser,
            ash_parser_token_is_reserved
        )) {
        return parser->result;
    }
    struct ash_token* first = ash_parser_peek(parser);
    if (first == NULL) {
        return parser->result;
    }
    if (first->kind == ASH_TOKEN_EOF) {
        parser->complete_command_boundary = true;
        return ASH_PARSER_COMPLETE;
    }

    struct ash_parse_stop stop = {
        .token = ASH_TOKEN_EOF,
        .complete_command = true,
    };
    struct ash_ast* node = ash_parse_list(parser, &stop);
    if (node == NULL) {
        return parser->result;
    }
    if (ash_parser_has_pending_here_documents(parser)) {
        struct ash_here_document* document =
            parser->pending_here_documents[0];
        ash_parser_fail(
            parser,
            ASH_PARSER_INCOMPLETE,
            document->operator_location,
            "here-document delimited by end-of-file"
        );
        ash_ast_destroy(node);
        return parser->result;
    }

    *command = node;
    parser->complete_command_boundary = true;
    return ASH_PARSER_COMPLETE;
}

enum ash_parser_result ash_parser_parse_program(struct ash_parser* parser, struct ash_ast** program) {
    *program = NULL;
    struct ash_ast* accumulated = NULL;
    while (true) {
        struct ash_ast* command = NULL;
        enum ash_parser_result result = ash_parser_parse_complete_command(parser, &command);
        if (result != ASH_PARSER_COMPLETE) {
            ash_ast_destroy(accumulated);
            return result;
        }
        if (command == NULL) {
            if (accumulated == NULL) {
                accumulated = ash_ast_create(ASH_AST_LIST, parser->lookahead.location);
                if (accumulated == NULL) {
                    return ash_parser_fail(parser, ASH_PARSER_ERROR, parser->lookahead.location, "out of memory");
                }
            }
            *program = accumulated;
            return ASH_PARSER_COMPLETE;
        }
        if (accumulated == NULL) {
            accumulated = command;
            continue;
        }
        for (size_t i = 0u; i < command->value.list.count; i++) {
            struct ash_list_entry* entry = &command->value.list.entries[i];
            struct ash_source_location location = entry->command->location;
            if (ash_ast_list_take(accumulated, &entry->command) != 0) {
                ash_parser_fail(parser, ASH_PARSER_ERROR, location, "out of memory");
                ash_ast_destroy(command);
                ash_ast_destroy(accumulated);
                return parser->result;
            }
            accumulated->value.list.entries[accumulated->value.list.count - 1u].asynchronous = entry->asynchronous;
        }
        ash_ast_destroy(command);
    }
}
