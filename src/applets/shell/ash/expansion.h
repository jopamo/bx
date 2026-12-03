#ifndef BX_APPLETS_SHELL_ASH_EXPANSION_H
#define BX_APPLETS_SHELL_ASH_EXPANSION_H

#include <stdbool.h>
#include <stddef.h>

struct ash_shell;
struct ash_positional_frame;
struct ash_word;
struct ash_source_location;
struct bx_text_buffer;

bool ash_expansion_unbound_parameter(struct ash_shell* shell, const char* name, size_t name_length);

enum ash_expansion_context {
    ASH_EXPANSION_WORD = 0,
    /* Scalar prompt; optional substitutions follow the privilege policy. */
    ASH_EXPANSION_PROMPT,
    /* Trace prefixes expand parameters but never execute substitutions. */
    ASH_EXPANSION_TRACE,
    /* Scalar case subject or conditional operand, not here-string data. */
    ASH_EXPANSION_COMPARISON,
    ASH_EXPANSION_HERE_STRING,
    ASH_EXPANSION_PATTERN,
    ASH_EXPANSION_REGEX,
    ASH_EXPANSION_CONDITIONAL_PATTERN,
    /* Full assignment word, with tilde positions after '=' and unquoted ':'. */
    ASH_EXPANSION_ASSIGNMENT,
    /* Assignment operand of a resolved declaration utility. */
    ASH_EXPANSION_DECLARATION,
};

struct ash_expanded_fields {
    /* Owns the values array and every NUL-terminated field. */
    char** values;
    size_t count;
    size_t capacity;
};

enum ash_redirection_expansion_result {
    ASH_REDIRECTION_EXPANSION_ERROR = 0,
    ASH_REDIRECTION_EXPANSION_OK,
    ASH_REDIRECTION_EXPANSION_AMBIGUOUS,
};

void ash_expanded_fields_init(struct ash_expanded_fields* fields);
void ash_expanded_fields_destroy(struct ash_expanded_fields* fields);
/*
 * Produces ordinary argument fields through quote-aware splitting and
 * pathname expansion. Noglob suppresses only the final pathname stage.
 */
bool ash_expand_argument(
    struct ash_shell* shell,
    const struct ash_word* word,
    struct ash_expanded_fields* fields,
    int* substitution_status
);
/* Expand one word and append its owned fields; leave earlier fields on failure. */
bool ash_expand_argument_append(struct ash_shell* shell, const struct ash_word* word, struct ash_expanded_fields* fields);

/* Snapshot the implicit for list, equivalent to expanding "$@". */
bool ash_expand_positional_snapshot(struct ash_shell* shell, struct ash_positional_frame* output);

/*
 * Expands one structured word without field splitting or pathname expansion.
 * The caller owns the returned string. Context-specific field production is
 * added here rather than in the lexer or executor.
 * Every expansion entry accepts an optional substitution_status accumulator.
 * Successful substitutions replace it; words without substitutions retain it.
 */
bool ash_expand(
    struct ash_shell* shell,
    const struct ash_word* word,
    enum ash_expansion_context context,
    char** output,
    int* substitution_status
);
/* On success, NULL output means the caller can print the literal input. */
bool ash_expand_prompt(struct ash_shell* shell, const char* name, const char* prompt, enum ash_expansion_context context, char** output);
bool ash_expand_word(
    struct ash_shell* shell,
    const struct ash_word* word,
    char** output,
    int* substitution_status
);
/* Expand and match one case pattern; failures retain no compiled storage. */
bool ash_expand_conditional_pattern(struct ash_shell* shell, const struct ash_word* word, const char* value, bool* matched);
bool ash_expand_case_pattern(
    struct ash_shell* shell,
    const struct ash_word* word,
    const char* value,
    bool* matched
);
/* Initialize an owned byte buffer; destroy it on success or failure. */
bool ash_expand_here_document(
    struct ash_shell* shell,
    const char* body,
    size_t length,
    const struct ash_source_location* location,
    bool strip_tabs,
    struct bx_text_buffer* output,
    int* substitution_status
);
/*
 * Redirection words do not field-split. Noninteractive POSIX policy suppresses
 * pathname expansion. Otherwise zero matches preserve the literal operand,
 * one selects that path, and multiple matches are ambiguous.
 */
enum ash_redirection_expansion_result ash_expand_redirection(
    struct ash_shell* shell,
    const struct ash_word* word,
    char** output,
    int* substitution_status
);

#endif /* BX_APPLETS_SHELL_ASH_EXPANSION_H */
