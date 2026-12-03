#ifndef BX_APPLETS_SHELL_ASH_LEXER_H
#define BX_APPLETS_SHELL_ASH_LEXER_H

#include <locale.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "applets/shell/ash/syntax.h"
#include "applets/shell/ash/here_document.h"

enum ash_token_kind {
    ASH_TOKEN_EOF = 0,
    ASH_TOKEN_WORD,
    ASH_TOKEN_IO_NUMBER,
    ASH_TOKEN_IO_VARIABLE,
    ASH_TOKEN_NEWLINE,
    ASH_TOKEN_AND_IF,
    ASH_TOKEN_OR_IF,
    ASH_TOKEN_DSEMI,
    ASH_TOKEN_SEMI_AND,
    ASH_TOKEN_DSEMI_AND,
    ASH_TOKEN_PIPE,
    ASH_TOKEN_PIPE_AND,
    ASH_TOKEN_AMP,
    ASH_TOKEN_SEMI,
    ASH_TOKEN_LPAREN,
    ASH_TOKEN_RPAREN,
    ASH_TOKEN_LESS,
    ASH_TOKEN_GREAT,
    ASH_TOKEN_DLESS,
    ASH_TOKEN_DLESS_DASH,
    ASH_TOKEN_TLESS,
    ASH_TOKEN_DGREAT,
    ASH_TOKEN_LESS_AND,
    ASH_TOKEN_GREAT_AND,
    ASH_TOKEN_LESS_GREAT,
    ASH_TOKEN_CLOBBER,
    ASH_TOKEN_AND_GREAT,
    ASH_TOKEN_AND_DGREAT,
    ASH_TOKEN_COUNT,
};

struct ash_token {
    enum ash_token_kind kind;
    struct ash_source_location location;
    struct ash_word word;
    /* Owned number text or variable name for an IO-prefix token. */
    char* io_redirect;
};

enum ash_lexer_result {
    ASH_LEXER_TOKEN = 0,
    ASH_LEXER_END,
    ASH_LEXER_INCOMPLETE,
    ASH_LEXER_ERROR,
};

enum ash_lexer_fragment_result {
    ASH_LEXER_FRAGMENT_SELF_CONTAINED = 0,
    ASH_LEXER_FRAGMENT_NEEDS_TAIL,
    ASH_LEXER_FRAGMENT_ERROR,
};

enum ash_lexer_flag {
    ASH_LEXER_EXTGLOB = 1u << 0,
    ASH_LEXER_COMBINED_REDIRECTION = 1u << 1,
    ASH_LEXER_STDERR_PIPE = 1u << 2,
    ASH_LEXER_HERE_STRING = 1u << 3,
    ASH_LEXER_PROCESS_SUBSTITUTION = 1u << 4,
    ASH_LEXER_CASE_TEST_NEXT = 1u << 5,
    ASH_LEXER_BASH_EXPANSION_QUOTES = 1u << 6,
    ASH_LEXER_BRACED_HEX_ESCAPE = 1u << 7,
    ASH_LEXER_BASH_MATCHED_EOF = 1u << 8,
    ASH_LEXER_FLAG_ALL = ASH_LEXER_EXTGLOB | ASH_LEXER_COMBINED_REDIRECTION | ASH_LEXER_STDERR_PIPE | ASH_LEXER_HERE_STRING | ASH_LEXER_PROCESS_SUBSTITUTION | ASH_LEXER_CASE_TEST_NEXT |
        ASH_LEXER_BASH_EXPANSION_QUOTES | ASH_LEXER_BRACED_HEX_ESCAPE | ASH_LEXER_BASH_MATCHED_EOF,
};

struct ash_lexer_options {
    uint32_t flags;
    /* Borrow the invocation's immutable startup locale; zero is byte syntax. */
    locale_t lexical_locale;
};

/* Transient grammar context for the next [[ binary RHS, not a shopt. */
enum ash_operand_lex_mode { ASH_LEX_NORMAL, ASH_LEX_PATTERN_RHS, ASH_LEX_REGEX_RHS };

struct ash_lexer {
    const char* source_name;
    struct ash_source_identity* source_identity;
    const char* input;
    size_t length;
    size_t offset;
    size_t source_offset;
    size_t line;
    size_t column;
    struct ash_lexer_options options;
    enum ash_word_source word_source;
    bool here_document_strip_tabs;
    struct ash_here_document_read_state here_document_read;
    bool ended_with_line_continuation;
    bool discarded_comment;
    bool ended_in_comment;
    bool position_overflow;
    enum ash_operand_lex_mode operand_mode;
    struct ash_source_location error_location;
    const char* error;
};

void ash_lexer_init(
    struct ash_lexer* lexer,
    const char* source_name,
    const char* input,
    size_t length
);
void ash_lexer_init_at(
    struct ash_lexer* lexer,
    struct ash_source_location origin,
    const char* input,
    size_t length
);
void ash_lexer_init_at_with_options(
    struct ash_lexer* lexer,
    struct ash_source_location origin,
    const char* input,
    size_t length,
    const struct ash_lexer_options* options
);
bool ash_lexer_options_valid(
    const struct ash_lexer_options* options
);
struct ash_source_location ash_lexer_current_location(
    const struct ash_lexer* lexer
);
bool ash_lexer_ended_with_line_continuation(
    const struct ash_lexer* lexer
);
bool ash_lexer_ended_in_comment(const struct ash_lexer* lexer);
bool ash_lexer_discarded_comment(const struct ash_lexer* lexer);
bool ash_lexer_discard_comment_tail(struct ash_lexer* lexer);
bool ash_lexer_discard_remaining(struct ash_lexer* lexer);
enum ash_lexer_fragment_result ash_lexer_classify_fragment(
    const char* input,
    size_t length
);
enum ash_lexer_fragment_result ash_lexer_classify_fragment_with_options(
    const char* input,
    size_t length,
    const struct ash_lexer_options* options
);
enum ash_lexer_result ash_lexer_next(struct ash_lexer* lexer, struct ash_token* token);
/*
 * Initialize an owned word from an expansion-only string.
 * Whitespace stays literal; substitutions and quoted escapes retain their
 * structure. DOUBLE selects arithmetic preprocessing: default Bash removes
 * source double quotes there. Root quotes stay literal in other contexts.
 * Destroy the word on success or failure.
 */
enum ash_lexer_result ash_lexer_scan_expansion_string(struct ash_lexer* lexer, struct ash_word* word, enum ash_quote_kind quote);
enum ash_lexer_result ash_lexer_scan_here_document(
    struct ash_lexer* lexer,
    struct ash_word* word,
    bool strip_tabs
);
enum ash_operand_quote_mode {
    ASH_OPERAND_UNQUOTED,
    ASH_OPERAND_DOUBLE_QUOTED,
    ASH_OPERAND_DOUBLE_QUOTED_BACKQUOTES,
    ASH_OPERAND_BASH_DOUBLE_QUOTED,
    /* The physical reference matcher already established this word's bounds. */
    ASH_OPERAND_BASH_MATCHED_SCALAR,
    /* Outer quote removal exposes an unquoted pattern or diagnostic word. */
    ASH_OPERAND_BASH_DOCUMENT_UNQUOTED,
    /* In expansion-only input a diagnostic has ordinary quotes, not dollar-quotes. */
    ASH_OPERAND_EXPANSION_MESSAGE,
};
/*
 * Scan a bounded parameter-operator operand, preserving internal quotes.
 * Removal ignores enclosing quotes. In an inherited double-quote context,
 * Bash quote removal can join an unbraced name. A quote-formed document
 * reference supplies the quote states at its operator and closing brace;
 * ordinary operands start and finish outside inner quotes (NULL).
 */
enum ash_lexer_result ash_lexer_scan_parameter_operand(struct ash_lexer* lexer, struct ash_word* word, enum ash_operand_quote_mode mode, const struct ash_operand_quotes* quotes);
void ash_token_destroy(struct ash_token* token);
const char* ash_token_kind_name(enum ash_token_kind kind);
bool ash_token_kind_valid(enum ash_token_kind kind);
bool ash_token_is_redirection_prefix(enum ash_token_kind kind);
bool ash_token_is_redirection(enum ash_token_kind kind);

#endif /* BX_APPLETS_SHELL_ASH_LEXER_H */
