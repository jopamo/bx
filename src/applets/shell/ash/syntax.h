#ifndef BX_APPLETS_SHELL_ASH_SYNTAX_H
#define BX_APPLETS_SHELL_ASH_SYNTAX_H

#include <stdbool.h>
#include <stddef.h>

struct ash_source_identity;

/* At the start of ${#...}, distinguish the count from a length operator. */
bool ash_count_parameter_has_operator(char next, char following);

/* Shell names use portable characters, independently of LC_CTYPE. */
static inline bool ash_is_name_start(unsigned char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
}

static inline bool ash_is_name_char(unsigned char ch) {
    return ash_is_name_start(ch) || (ch >= '0' && ch <= '9');
}

struct ash_source_location {
    /*
     * Borrowed source-invocation identity. Persistent location owners retain
     * that identity; standalone lexer/parser locations may leave it NULL.
     */
    const char* source;
    struct ash_source_identity* identity;
    size_t line;
    size_t column;
    size_t offset;
};

bool ash_source_location_valid(const struct ash_source_location* location);
bool ash_source_location_is_none(const struct ash_source_location* location);

enum ash_reserved_word {
    ASH_RESERVED_NONE = 0,
    ASH_RESERVED_BANG,
    ASH_RESERVED_LBRACE,
    ASH_RESERVED_RBRACE,
    ASH_RESERVED_CASE,
    ASH_RESERVED_DO,
    ASH_RESERVED_DONE,
    ASH_RESERVED_ELIF,
    ASH_RESERVED_ELSE,
    ASH_RESERVED_ESAC,
    ASH_RESERVED_FI,
    ASH_RESERVED_FOR,
    ASH_RESERVED_IF,
    ASH_RESERVED_IN,
    ASH_RESERVED_THEN,
    ASH_RESERVED_UNTIL,
    ASH_RESERVED_WHILE,
};

enum ash_reserved_word ash_reserved_word_from_span(const char* text, size_t length);

enum ash_quote_kind {
    ASH_QUOTE_NONE = 0,
    ASH_QUOTE_BACKSLASH,
    ASH_QUOTE_SINGLE,
    ASH_QUOTE_DOUBLE,
    ASH_QUOTE_DOLLAR_SINGLE,
    ASH_QUOTE_LOCALE,
    ASH_QUOTE_COUNT,
};

enum ash_word_part_kind {
    ASH_WORD_TEXT = 0,
    ASH_WORD_PARAMETER,
    ASH_WORD_COMMAND_SUBSTITUTION,
    ASH_WORD_ARITHMETIC,
    ASH_WORD_BACKQUOTE,
    /* Quote removal exposed an unterminated ${... in a bounded operand.
     * Report it only when expansion reaches this part. */
    ASH_WORD_UNCLOSED_PARAMETER,
    /*
     * The AST layer attaches a parsed command and direction to this
     * placeholder; syntax retains its exact source span.
     */
    ASH_WORD_PROCESS_SUBSTITUTION,
};

/* Physical boundaries of a quote-formed document operator word. */
struct ash_operand_quotes {
    bool start;
    bool end;
    bool escaped_brace; /* The closing delimiter occupies two source bytes. */
};

enum ash_word_source {
    ASH_WORD_SOURCE_COMMAND = 0,
    ASH_WORD_SOURCE_STRING,
    ASH_WORD_SOURCE_DOCUMENT,
};

struct ash_word_part {
    enum ash_word_part_kind kind;
    enum ash_quote_kind quote;
    struct ash_source_location location;
    /* Owned, NUL-terminated storage; length excludes the terminator. */
    char* text;
    size_t length;
    size_t capacity;
    /* Owned original spelling when normalization removes bytes. */
    char* raw_source;
    size_t raw_length;
    /* Retain the input context when re-lexing nested operands. */
    enum ash_word_source word_source;
    bool here_document_strip_tabs;
    struct ash_operand_quotes operand_quotes;
    /* This physical double-quoted segment also contains $@ or ${@}. */
    bool shares_quoted_at;
    /* Outer double-quote escape context for backquotes or parameter operands. */
    bool backquote_escape_double_quote;
};

struct ash_word {
    /* Owns the part array and every part's text and raw_source. */
    struct ash_word_part* parts;
    size_t count;
    size_t capacity;
    struct ash_source_location location;
};

void ash_word_init(struct ash_word* word, struct ash_source_location location);
void ash_word_destroy(struct ash_word* word);
/* Deep clone: destination owns an independent word on success. */
int ash_word_clone(struct ash_word* destination, const struct ash_word* source);
bool ash_word_part_is_quoted(const struct ash_word_part* part);
bool ash_word_part_is_parameter(const struct ash_word_part* part, char parameter);
bool ash_word_part_is_expansion(const struct ash_word_part* part);
/*
 * Add one semantic segment. Adjacent segments are never coalesced: expansion
 * boundaries and quote provenance must survive parsing and cloning.
 */
int ash_word_add_part(
    struct ash_word* word,
    enum ash_word_part_kind kind,
    enum ash_quote_kind quote,
    struct ash_source_location location,
    const char* text,
    size_t length
);
/*
 * Extend only the segment currently under construction. The expected kind
 * and quote make accidental cross-segment extension fail closed.
 */
int ash_word_extend_last_part(
    struct ash_word* word,
    enum ash_word_part_kind expected_kind,
    enum ash_quote_kind expected_quote,
    const char* text,
    size_t length
);

#endif /* BX_APPLETS_SHELL_ASH_SYNTAX_H */
