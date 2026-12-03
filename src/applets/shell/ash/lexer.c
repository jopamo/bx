#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

#include "applets/shell/ash/character.h"
#include "applets/shell/ash/lexer.h"
#include "applets/shell/ash/here_document.h"
#include "applets/shell/ash/quote.h"
#include "lib/text_buffer.h"

struct ash_operator {
    const char* text;
    size_t length;
    enum ash_token_kind kind;
    uint32_t required_flags;
};

#define ASH_OPERATOR_FLAGS(text, kind, flags) {text, sizeof(text) - 1u, kind, flags}
#define ASH_OPERATOR(text, kind) ASH_OPERATOR_FLAGS(text, kind, 0u)
static const struct ash_operator ash_operators[] = {
    ASH_OPERATOR("\n", ASH_TOKEN_NEWLINE),
    ASH_OPERATOR("&&", ASH_TOKEN_AND_IF),
    ASH_OPERATOR("||", ASH_TOKEN_OR_IF),
    ASH_OPERATOR("|", ASH_TOKEN_PIPE),
    ASH_OPERATOR_FLAGS("|&", ASH_TOKEN_PIPE_AND, ASH_LEXER_STDERR_PIPE),
    ASH_OPERATOR("&", ASH_TOKEN_AMP),
    ASH_OPERATOR_FLAGS("&>", ASH_TOKEN_AND_GREAT, ASH_LEXER_COMBINED_REDIRECTION),
    ASH_OPERATOR_FLAGS("&>>", ASH_TOKEN_AND_DGREAT, ASH_LEXER_COMBINED_REDIRECTION),
    ASH_OPERATOR(";", ASH_TOKEN_SEMI),
    ASH_OPERATOR(";;", ASH_TOKEN_DSEMI),
    ASH_OPERATOR(";&", ASH_TOKEN_SEMI_AND),
    ASH_OPERATOR_FLAGS(";;&", ASH_TOKEN_DSEMI_AND, ASH_LEXER_CASE_TEST_NEXT),
    ASH_OPERATOR("(", ASH_TOKEN_LPAREN),
    ASH_OPERATOR(")", ASH_TOKEN_RPAREN),
    ASH_OPERATOR("<", ASH_TOKEN_LESS),
    ASH_OPERATOR("<<", ASH_TOKEN_DLESS),
    ASH_OPERATOR("<<-", ASH_TOKEN_DLESS_DASH),
    ASH_OPERATOR_FLAGS("<<<", ASH_TOKEN_TLESS, ASH_LEXER_HERE_STRING),
    ASH_OPERATOR("<&", ASH_TOKEN_LESS_AND),
    ASH_OPERATOR("<>", ASH_TOKEN_LESS_GREAT),
    ASH_OPERATOR(">", ASH_TOKEN_GREAT),
    ASH_OPERATOR(">>", ASH_TOKEN_DGREAT),
    ASH_OPERATOR(">&", ASH_TOKEN_GREAT_AND),
    ASH_OPERATOR(">|", ASH_TOKEN_CLOBBER),
};
#undef ASH_OPERATOR
#undef ASH_OPERATOR_FLAGS

struct ash_source_location ash_lexer_current_location(
    const struct ash_lexer* lexer
) {
    return (struct ash_source_location){
        .source = lexer->source_name,
        .identity = lexer->source_identity,
        .line = lexer->line,
        .column = lexer->column,
        .offset = lexer->source_offset + lexer->offset,
    };
}

bool ash_lexer_options_valid(
    const struct ash_lexer_options* options
) {
    return options != NULL && options->lexical_locale != LC_GLOBAL_LOCALE &&
        (options->flags & ~(uint32_t)ASH_LEXER_FLAG_ALL) == 0u;
}

void ash_lexer_init_at_with_options(
    struct ash_lexer* lexer,
    struct ash_source_location origin,
    const char* input,
    size_t length,
    const struct ash_lexer_options* options
) {
    assert(lexer != NULL);
    assert(ash_source_location_valid(&origin));
    assert(input != NULL);
    assert(origin.offset <= SIZE_MAX - length);
    assert(ash_lexer_options_valid(options));
    *lexer = (struct ash_lexer){
        .source_name = origin.source,
        .source_identity = origin.identity,
        .input = input,
        .length = length,
        .source_offset = origin.offset,
        .line = origin.line,
        .column = origin.column,
        .options = *options,
    };
}

void ash_lexer_init_at(
    struct ash_lexer* lexer,
    struct ash_source_location origin,
    const char* input,
    size_t length
) {
    ash_lexer_init_at_with_options(
        lexer,
        origin,
        input,
        length,
        &(const struct ash_lexer_options){0}
    );
}

void ash_lexer_init(
    struct ash_lexer* lexer,
    const char* source_name,
    const char* input,
    size_t length
) {
    ash_lexer_init_at(
        lexer,
        (struct ash_source_location){
            .source = source_name != NULL ? source_name : "<input>",
            .line = 1u,
            .column = 1u,
        },
        input,
        length
    );
}

void ash_token_destroy(struct ash_token* token) {
    if (token == NULL) {
        return;
    }
    ash_word_destroy(&token->word);
    free(token->io_redirect);
    *token = (struct ash_token){0};
}

static bool ash_lexer_at_end(const struct ash_lexer* lexer) {
    return lexer->offset == lexer->length;
}

static bool ash_is_line_continuation_at(
    const char* input,
    size_t length,
    size_t position
) {
    return position < length &&
        input[position] == '\\' &&
        position + 1u < length &&
        input[position + 1u] == '\n';
}

static char ash_lexer_peek(const struct ash_lexer* lexer, size_t distance) {
    if (distance > lexer->length - lexer->offset) {
        return '\0';
    }
    size_t position = lexer->offset + distance;
    return (position < lexer->length) ? lexer->input[position] : '\0';
}

static char ash_lexer_peek_logical_at(
    const struct ash_lexer* lexer,
    size_t* position
) {
    while (*position < lexer->length &&
           ash_is_line_continuation_at(
               lexer->input,
               lexer->length,
               *position
           )) {
        *position += 2u;
    }
    return *position < lexer->length ?
        lexer->input[*position] :
        '\0';
}

/*
 * Outside quote modes that preserve backslashes, a backslash-newline pair is
 * not a shell character. Logical lookahead must therefore see through the
 * pair before token, operator, or name recognition makes a decision.
 */
static char ash_lexer_peek_logical(
    const struct ash_lexer* lexer,
    size_t distance
) {
    size_t position = lexer->offset;
    for (size_t logical_offset = 0u;
         logical_offset <= distance;
         logical_offset++) {
        char ch = ash_lexer_peek_logical_at(lexer, &position);
        if (logical_offset == distance || ch == '\0') {
            return ch;
        }
        position++;
    }
    return '\0';
}

static char ash_lexer_advance(struct ash_lexer* lexer) {
    if (ash_lexer_at_end(lexer)) {
        return '\0';
    }

    char ch = lexer->input[lexer->offset];
    if ((ch == '\n' ? lexer->line : lexer->column) == SIZE_MAX) {
        lexer->error_location = ash_lexer_current_location(lexer);
        lexer->error = "source position overflow";
        errno = EOVERFLOW;
        lexer->position_overflow = true;
        /* Stop inner scans; the latched error forbids token/EOF publication. */
        lexer->offset = lexer->length;
        return '\0';
    }
    lexer->offset++;
    if (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT) {
        ash_here_document_read_advance(&lexer->here_document_read, ch, false);
    }
    if (ch == '\n') {
        lexer->line++;
        lexer->column = 1u;
    }
    else {
        lexer->column++;
    }
    return ch;
}

static bool ash_lexer_starts_with(const struct ash_lexer* lexer, const char* text) {
    for (size_t i = 0u; text[i] != '\0'; i++) {
        if (ash_lexer_peek_logical(lexer, i) != text[i]) {
            return false;
        }
    }
    return true;
}

static void ash_lexer_advance_count(struct ash_lexer* lexer, size_t count) {
    for (size_t i = 0u; i < count; i++) {
        (void)ash_lexer_advance(lexer);
    }
}

static void ash_lexer_skip_line_continuations(struct ash_lexer* lexer) {
    while (true) {
        if (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT && lexer->here_document_strip_tabs && lexer->here_document_read.line_start && !lexer->here_document_read.escaped &&
            ash_lexer_peek(lexer, 0u) == '\t') {
            (void)ash_lexer_advance(lexer);
            continue;
        }
        if (!ash_is_line_continuation_at(lexer->input, lexer->length, lexer->offset)) {
            return;
        }
        ash_lexer_advance_count(lexer, 2u);
        if (ash_lexer_at_end(lexer)) {
            lexer->ended_with_line_continuation = true;
        }
    }
}

enum ash_comment_source {
    ASH_COMMENT_COMMAND,
    ASH_COMMENT_BACKQUOTE_BODY,
    ASH_COMMENT_BACKQUOTE_NESTED_COMMAND,
};

static void ash_lexer_skip_comment(struct ash_lexer* lexer, enum ash_comment_source source) {
    assert(ash_lexer_peek(lexer, 0u) == '#');
    bool fold_continuations = source != ASH_COMMENT_COMMAND || lexer->word_source == ASH_WORD_SOURCE_DOCUMENT;
    while (!ash_lexer_at_end(lexer)) {
        char ch = ash_lexer_peek(lexer, 0u);
        if (ch == '\n' || (source == ASH_COMMENT_BACKQUOTE_BODY && ch == '`'))
            break;
        /* A containing document or backquote removes continuations before
         * the child reads its comment. Ordinary command input does not. */
        if (fold_continuations && ch == '\\' && ash_lexer_peek(lexer, 1u) != '\0')
            ash_lexer_advance_count(lexer, 2u);
        else
            (void)ash_lexer_advance(lexer);
    }
    if (source != ASH_COMMENT_BACKQUOTE_BODY) {
        lexer->discarded_comment = true;
        lexer->ended_in_comment = ash_lexer_at_end(lexer);
    }
}

static char ash_lexer_advance_logical(struct ash_lexer* lexer) {
    ash_lexer_skip_line_continuations(lexer);
    return ash_lexer_advance(lexer);
}

bool ash_lexer_ended_with_line_continuation(
    const struct ash_lexer* lexer
) {
    return lexer != NULL && lexer->ended_with_line_continuation;
}

bool ash_lexer_ended_in_comment(const struct ash_lexer* lexer) {
    return lexer != NULL && lexer->ended_in_comment;
}

bool ash_lexer_discarded_comment(const struct ash_lexer* lexer) {
    return lexer != NULL && lexer->discarded_comment;
}

bool ash_lexer_discard_comment_tail(struct ash_lexer* lexer) {
    if (lexer == NULL) {
        return false;
    }
    while (!ash_lexer_at_end(lexer) &&
           ash_lexer_peek(lexer, 0u) != '\n') {
        (void)ash_lexer_advance(lexer);
    }
    return ash_lexer_at_end(lexer);
}

bool ash_lexer_discard_remaining(struct ash_lexer* lexer) {
    if (lexer == NULL) {
        errno = EINVAL;
        return false;
    }
    while (!ash_lexer_at_end(lexer)) {
        (void)ash_lexer_advance(lexer);
    }
    if (lexer->position_overflow) {
        errno = EOVERFLOW;
        return false;
    }
    return true;
}

static enum ash_lexer_result ash_lexer_fail(
    struct ash_lexer* lexer,
    enum ash_lexer_result result,
    struct ash_source_location location,
    const char* message
) {
    if (lexer->position_overflow) {
        lexer->error = "source position overflow";
        errno = EOVERFLOW;
        return ASH_LEXER_ERROR;
    }
    lexer->error_location = location;
    lexer->error = message;
    return result;
}

static size_t ash_lexer_blank_width(const struct ash_lexer* lexer, size_t distance) {
    size_t position = lexer->offset;
    for (size_t i = 0u; i < distance; i++) {
        if (ash_lexer_peek_logical_at(lexer, &position) == '\0') {
            return 0u;
        }
        position++;
    }
    unsigned char first = (unsigned char)ash_lexer_peek_logical_at(lexer, &position);
    if (first < 0x80u || lexer->options.lexical_locale == (locale_t)0) {
        return first == ' ' || first == '\t' ? 1u : 0u;
    }
    char bytes[MB_LEN_MAX];
    size_t count = 0u;
    while (count < sizeof(bytes)) {
        char ch = ash_lexer_peek_logical_at(lexer, &position);
        if (ch == '\0') {
            break;
        }
        bytes[count++] = ch;
        position++;
    }
    mbstate_t state = {0};
    wint_t character;
    int error = errno;
    size_t width = ash_character_decode(bytes, count, &state, &character);
    bool blank = character != WEOF && iswblank(character);
    errno = error;
    return blank ? width : 0u;
}

static void ash_lexer_advance_logical_count(struct ash_lexer* lexer, size_t count) {
    for (size_t i = 0u; i < count; i++) {
        (void)ash_lexer_advance_logical(lexer);
    }
}

static bool ash_lexer_locale_enter(struct ash_lexer* lexer, locale_t* previous) {
    *previous = (locale_t)0;
    if (lexer->options.lexical_locale == (locale_t)0) {
        return true;
    }
    *previous = uselocale(lexer->options.lexical_locale);
    if (*previous == (locale_t)0) {
        ash_lexer_fail(lexer, ASH_LEXER_ERROR, ash_lexer_current_location(lexer), "cannot activate lexical locale");
        return false;
    }
    return true;
}

static enum ash_lexer_result ash_lexer_locale_leave(struct ash_lexer* lexer, locale_t previous, enum ash_lexer_result result) {
    int error = errno;
    if (previous != (locale_t)0 && uselocale(previous) == (locale_t)0) {
        return ash_lexer_fail(lexer, ASH_LEXER_ERROR, ash_lexer_current_location(lexer), "cannot restore lexical locale");
    }
    errno = error;
    return result;
}

/* Look through both continuation layers without committing the cursor. Two
 * source backslashes leave one child backslash, whose newline can itself
 * follow continuations removed by the outer backquote. */
static char ash_matched_peek_joined_at(const struct ash_lexer* lexer, size_t* position, bool backquote) {
    bool strip_tabs = false;
    for (;;) {
        char byte = ash_lexer_peek_logical_at(lexer, position);
        if (strip_tabs && byte == '\t') {
            ++*position;
            continue;
        }
        if (!backquote || byte != '\\' || lexer->length - *position < 2u || lexer->input[*position + 1u] != '\\')
            return byte;
        size_t next = *position + 2u;
        if (ash_lexer_peek_logical_at(lexer, &next) != '\n')
            return byte;
        *position = next + 1u;
        strip_tabs = lexer->word_source == ASH_WORD_SOURCE_DOCUMENT && lexer->here_document_strip_tabs;
    }
}

static bool ash_operator_start(char byte) {
    switch (byte) {
        case '\n':
        case '&':
        case '|':
        case ';':
        case '(':
        case ')':
        case '<':
        case '>':
            return true;
        default:
            return false;
    }
}

static const struct ash_operator* ash_lexer_match_operator(const struct ash_lexer* lexer, bool backquote, size_t* end) {
    size_t start = lexer->offset;
    char first = ash_matched_peek_joined_at(lexer, &start, backquote);
    if (!ash_operator_start(first))
        return NULL;
    const struct ash_operator* longest = NULL;
    for (size_t i = 0u;
         i < sizeof(ash_operators) / sizeof(ash_operators[0]);
         i++) {
        const struct ash_operator* candidate = &ash_operators[i];
        if (candidate->text[0] != first || (lexer->options.flags & candidate->required_flags) != candidate->required_flags) {
            continue;
        }
        if (longest != NULL && candidate->length <= longest->length) {
            continue;
        }
        bool matches = true;
        size_t position = start + 1u;
        for (size_t j = 1u; j < candidate->length; j++) {
            if (ash_matched_peek_joined_at(lexer, &position, backquote) != candidate->text[j]) {
                matches = false;
                break;
            }
            position++;
        }
        if (matches) {
            longest = candidate;
            if (end != NULL)
                *end = position;
        }
    }
    return longest;
}

static const struct ash_operator* ash_lexer_operator(const struct ash_lexer* lexer) {
    return ash_lexer_match_operator(lexer, false, NULL);
}

static bool ash_operator_kind_can_extend(enum ash_token_kind kind, const struct ash_lexer_options* options) {
    const struct ash_operator* token_operator = NULL;
    for (size_t i = 0u;
         i < sizeof(ash_operators) / sizeof(ash_operators[0]);
         i++) {
        if (ash_operators[i].kind == kind) {
            token_operator = &ash_operators[i];
            break;
        }
    }
    if (token_operator == NULL) {
        return false;
    }
    for (size_t i = 0u;
         i < sizeof(ash_operators) / sizeof(ash_operators[0]);
         i++) {
        const struct ash_operator* candidate = &ash_operators[i];
        if ((options->flags & candidate->required_flags) == candidate->required_flags && candidate->length > token_operator->length &&
            memcmp(candidate->text, token_operator->text, token_operator->length) == 0) {
            return true;
        }
    }
    return false;
}

bool ash_token_is_redirection(enum ash_token_kind kind) {
    return kind >= ASH_TOKEN_LESS && kind <= ASH_TOKEN_AND_DGREAT;
}

bool ash_token_kind_valid(enum ash_token_kind kind) {
    return kind >= ASH_TOKEN_EOF && kind < ASH_TOKEN_COUNT;
}

bool ash_token_is_redirection_prefix(enum ash_token_kind kind) {
    return kind == ASH_TOKEN_IO_NUMBER || kind == ASH_TOKEN_IO_VARIABLE;
}

static int ash_word_append_span(struct ash_word* word, enum ash_word_part_kind kind, enum ash_quote_kind quote, struct ash_source_location location, const char* text, size_t length) {
    int result;
    if (kind == ASH_WORD_TEXT && word->count != 0u && word->parts[word->count - 1u].kind == kind && word->parts[word->count - 1u].quote == quote && word->parts[word->count - 1u].raw_source == NULL) {
        result = ash_word_extend_last_part(
            word,
            kind,
            quote,
            text,
            length
        );
    }
    else {
        result = ash_word_add_part(
            word,
            kind,
            quote,
            location,
            text,
            length
        );
    }
    if (result != 0) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

static int ash_word_extend_span(
    struct ash_word* word,
    enum ash_word_part_kind kind,
    enum ash_quote_kind quote,
    const char* text,
    size_t length
) {
    if (ash_word_extend_last_part(
            word,
            kind,
            quote,
            text,
            length
        ) != 0) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

/* The destination may be the same owned span as the source. */
static size_t ash_parameter_normalize(char* normalized, const char* text, size_t length, size_t joined_prefix, bool escaped_brace) {
    size_t output_length = 0u;
    enum ash_quote_kind nested_quote = ASH_QUOTE_NONE;
    for (size_t i = 0u; i < length;) {
        char ch = text[i];
        if (nested_quote != ASH_QUOTE_SINGLE &&
            ash_is_line_continuation_at(text, length, i)) {
            i += 2u;
            continue;
        }
        /* The parameter scanner includes these bytes only when their
         * removal exposes a parameter byte. Keep the source spelling below. */
        if ((i < joined_prefix && (ch == '"' || ch == '\\')) || (escaped_brace && length - i == 2u)) {
            i++;
            continue;
        }

        normalized[output_length++] = ch;
        i++;
        if (nested_quote == ASH_QUOTE_SINGLE) {
            if (ch == '\'') {
                nested_quote = ASH_QUOTE_NONE;
            }
            continue;
        }
        if (ch == '\\' && i < length) {
            normalized[output_length++] = text[i++];
            continue;
        }
        if (nested_quote == ASH_QUOTE_DOUBLE) {
            if (ch == '"') {
                nested_quote = ASH_QUOTE_NONE;
            }
            continue;
        }
        if (ch == '\'') {
            nested_quote = ASH_QUOTE_SINGLE;
        }
        else if (ch == '"') {
            nested_quote = ASH_QUOTE_DOUBLE;
        }
    }
    normalized[output_length] = '\0';
    return output_length;
}

static int
ash_word_append_parameter_span(struct ash_word* word, enum ash_quote_kind quote, struct ash_source_location location, const char* text, size_t length, size_t joined_prefix, bool escaped_brace) {
    if (length == SIZE_MAX) {
        errno = ENOMEM;
        return -1;
    }
    if (joined_prefix == 0u && memchr(text, '\\', length) == NULL) {
        return ash_word_append_span(word, ASH_WORD_PARAMETER, quote, location, text, length);
    }
    char* normalized = malloc(length + 1u);
    if (normalized == NULL) {
        errno = ENOMEM;
        return -1;
    }

    size_t output_length = ash_parameter_normalize(normalized, text, length, joined_prefix, escaped_brace);

    int result = ash_word_append_span(
        word,
        ASH_WORD_PARAMETER,
        quote,
        location,
        normalized,
        output_length
    );
    if (result == 0 && output_length != length) {
        struct ash_word_part* part = &word->parts[word->count - 1u];
        memcpy(normalized, text, length);
        normalized[length] = '\0';
        part->raw_source = normalized;
        part->raw_length = length;
    }
    else {
        free(normalized);
    }
    return result;
}

enum ash_matched_frame_kind {
    ASH_MATCH_PARAMETER = 0,
    ASH_MATCH_COMMAND,
    ASH_MATCH_ARITHMETIC,
    ASH_MATCH_PROCESS,
    ASH_MATCH_PAREN,
    ASH_MATCH_BACKQUOTE,
    ASH_MATCH_SINGLE_QUOTE,
    ASH_MATCH_DOUBLE_QUOTE,
    ASH_MATCH_ANSI_C_QUOTE,
    ASH_MATCH_LOCALE_QUOTE,
    ASH_MATCH_CASE,
    ASH_MATCH_DELIMITER,
    ASH_MATCH_COUNT,
};

enum ash_matched_case_phase {
    ASH_MATCH_CASE_SUBJECT = 0,
    ASH_MATCH_CASE_IN,
    ASH_MATCH_CASE_PATTERN,
    ASH_MATCH_CASE_BODY,
};

enum ash_matched_for_phase {
    ASH_MATCH_FOR_NONE = 0,
    ASH_MATCH_FOR_NAME,
    ASH_MATCH_FOR_AFTER_NAME,
    ASH_MATCH_FOR_WORDLIST,
    ASH_MATCH_FOR_DO,
};

struct ash_matched_document {
    struct ash_matched_document* next;
    struct bx_text_buffer delimiter;
    struct ash_source_location location;
    bool quoted;
    bool strip_tabs;
    bool word_started;
};

#define ASH_MATCH_INLINE_FRAMES 8u
struct ash_matched_frame {
    enum ash_matched_frame_kind kind;
    bool comments_enabled;
    bool comment_eligible;
    enum ash_quote_kind backquote_quote;
    bool backquote_escape_double_quote;
    enum ash_operand_quote_mode parameter_mode;
    bool arithmetic_context;
    bool commands_enabled;
    bool word_start;
    bool command_start;
    bool case_subject_seen;
    bool case_pattern_start;
    enum ash_matched_case_phase case_phase;
    enum ash_matched_for_phase for_phase;
    struct ash_matched_document* documents;
    struct ash_matched_document* last_document;
    struct ash_matched_document* delimiter;
    /* Indices survive frame-array relocation; delimiter frames borrow queue entries. */
    size_t input_owner;
    size_t backquote_owner;
    size_t delimiter_owner;
    size_t capture_start;
    size_t capture_body_start;
    size_t capture_end;
    bool capture_raw;
};

struct ash_matched_stack {
    struct ash_matched_frame* frames;
    size_t count;
    size_t capacity;
    struct ash_matched_frame inline_frames[ASH_MATCH_INLINE_FRAMES];
};
#undef ASH_MATCH_INLINE_FRAMES

static void ash_matched_stack_init(struct ash_matched_stack* stack) {
    *stack = (struct ash_matched_stack){
        .frames = stack->inline_frames,
        .capacity = sizeof(stack->inline_frames) /
            sizeof(stack->inline_frames[0]),
    };
}

static void ash_matched_stack_destroy(struct ash_matched_stack* stack) {
    for (size_t i = 0u; i < stack->count; i++) {
        struct ash_matched_document* document = stack->frames[i].documents;
        while (document != NULL) {
            struct ash_matched_document* next = document->next;
            bx_text_buffer_destroy(&document->delimiter);
            free(document);
            document = next;
        }
    }
    if (stack->frames != stack->inline_frames) {
        free(stack->frames);
    }
    *stack = (struct ash_matched_stack){0};
}

static int ash_matched_stack_push(
    struct ash_matched_stack* stack,
    enum ash_matched_frame_kind kind
) {
    assert(kind >= ASH_MATCH_PARAMETER && kind < ASH_MATCH_COUNT);
    bool owns_input = kind == ASH_MATCH_COMMAND || kind == ASH_MATCH_PROCESS || kind == ASH_MATCH_BACKQUOTE;
    size_t input_owner = owns_input ? stack->count : SIZE_MAX;
    size_t backquote_owner = kind == ASH_MATCH_BACKQUOTE ? stack->count : SIZE_MAX;
    bool comments_enabled = owns_input || kind == ASH_MATCH_CASE;
    bool arithmetic_context = kind == ASH_MATCH_ARITHMETIC;
    bool commands_enabled = kind == ASH_MATCH_COMMAND ||
        kind == ASH_MATCH_PROCESS || kind == ASH_MATCH_CASE;
    if (stack->count != 0u) {
        struct ash_matched_frame* parent =
            &stack->frames[stack->count - 1u];
        if (!owns_input)
            input_owner = parent->input_owner;
        if (kind != ASH_MATCH_BACKQUOTE)
            backquote_owner = parent->backquote_owner;
        if (kind == ASH_MATCH_PAREN) {
            arithmetic_context = parent->arithmetic_context;
            comments_enabled = parent->comments_enabled;
            parent->comment_eligible = parent->comments_enabled;
            commands_enabled = parent->commands_enabled &&
                !(parent->kind == ASH_MATCH_CASE &&
                  parent->case_phase == ASH_MATCH_CASE_PATTERN);
        }
        else if (parent->comments_enabled) {
            parent->comment_eligible = false;
        }
    }
    if (stack->count == stack->capacity) {
        if (stack->capacity > SIZE_MAX / 2u ||
            stack->capacity * 2u >
                SIZE_MAX / sizeof(*stack->frames)) {
            errno = ENOMEM;
            return -1;
        }
        size_t capacity = stack->capacity * 2u;
        struct ash_matched_frame* replacement;
        if (stack->frames == stack->inline_frames) {
            replacement = malloc(capacity * sizeof(*replacement));
            if (replacement != NULL) {
                memcpy(
                    replacement,
                    stack->inline_frames,
                    stack->count * sizeof(*replacement)
                );
            }
        }
        else {
            replacement = realloc(
                stack->frames,
                capacity * sizeof(*replacement)
            );
        }
        if (replacement == NULL) {
            errno = ENOMEM;
            return -1;
        }
        stack->frames = replacement;
        stack->capacity = capacity;
    }
    stack->frames[stack->count++] = (struct ash_matched_frame){
        .kind = kind,
        .comments_enabled = comments_enabled,
        .comment_eligible = comments_enabled,
        .commands_enabled = commands_enabled,
        .arithmetic_context = arithmetic_context,
        .word_start = true,
        .command_start = true,
        .input_owner = input_owner,
        .backquote_owner = backquote_owner,
        .delimiter_owner = SIZE_MAX,
    };
    return 0;
}

static size_t ash_matched_opener_length(
    enum ash_matched_frame_kind frame
) {
    switch (frame) {
        case ASH_MATCH_PARAMETER:
        case ASH_MATCH_COMMAND:
        case ASH_MATCH_PROCESS:
        case ASH_MATCH_ANSI_C_QUOTE:
        case ASH_MATCH_LOCALE_QUOTE:
            return 2u;
        case ASH_MATCH_ARITHMETIC:
            return 3u;
        case ASH_MATCH_PAREN:
        case ASH_MATCH_BACKQUOTE:
        case ASH_MATCH_SINGLE_QUOTE:
        case ASH_MATCH_DOUBLE_QUOTE:
            return 1u;
        case ASH_MATCH_COUNT:
        case ASH_MATCH_CASE:
        case ASH_MATCH_DELIMITER:
            break;
    }
    return 0u;
}

static enum ash_operand_quote_mode ash_lexer_parameter_mode(const struct ash_lexer* lexer, bool quoted, bool expansion_only) {
    if (!quoted && !expansion_only)
        return ASH_OPERAND_UNQUOTED;
    size_t position = lexer->offset;
    for (size_t i = 0u; i < 2u; i++) {
        (void)ash_lexer_peek_logical_at(lexer, &position);
        position++;
    }
    char ch = ash_lexer_peek_logical_at(lexer, &position);
    if (ash_is_name_start((unsigned char)ch)) {
        do {
            position++;
            ch = ash_lexer_peek_logical_at(lexer, &position);
        } while (ash_is_name_char((unsigned char)ch));
    }
    else if (ch >= '0' && ch <= '9') {
        do {
            position++;
            ch = ash_lexer_peek_logical_at(lexer, &position);
        } while (ch >= '0' && ch <= '9');
    }
    else if (ch != '\0' && strchr("?$#-!@*", ch) != NULL) {
        position++;
        ch = ash_lexer_peek_logical_at(lexer, &position);
    }
    if (ch == '#' || ch == '%')
        return ASH_OPERAND_UNQUOTED;
    if (ch == ':') {
        position++;
        ch = ash_lexer_peek_logical_at(lexer, &position);
    }
    if (ch == '?' && (lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES))
        return expansion_only ? ASH_OPERAND_EXPANSION_MESSAGE : ASH_OPERAND_UNQUOTED;
    return quoted ? ASH_OPERAND_DOUBLE_QUOTED : ASH_OPERAND_UNQUOTED;
}

static int ash_lexer_push_matched_frame(
    struct ash_lexer* lexer,
    struct ash_matched_stack* stack,
    enum ash_matched_frame_kind frame
) {
    enum ash_operand_quote_mode parameter_mode = ASH_OPERAND_UNQUOTED;
    bool escape_double_quote = false;
    if ((frame == ASH_MATCH_PARAMETER || frame == ASH_MATCH_BACKQUOTE) && stack->count != 0u) {
        const struct ash_matched_frame* parent = &stack->frames[stack->count - 1u];
        bool physical_quote = parent->kind == ASH_MATCH_DOUBLE_QUOTE || parent->kind == ASH_MATCH_LOCALE_QUOTE || parent->backquote_quote == ASH_QUOTE_DOUBLE;
        bool quoted_operand = parent->parameter_mode == ASH_OPERAND_DOUBLE_QUOTED;
        escape_double_quote = physical_quote || (quoted_operand && parent->backquote_escape_double_quote);
        if (frame == ASH_MATCH_PARAMETER) {
            bool quoted = physical_quote || quoted_operand || parent->arithmetic_context;
            parameter_mode = ash_lexer_parameter_mode(lexer, quoted, lexer->word_source != ASH_WORD_SOURCE_COMMAND && parent->input_owner == SIZE_MAX);
        }
    }
    if (ash_matched_stack_push(stack, frame) != 0) {
        return -1;
    }
    stack->frames[stack->count - 1u].parameter_mode = parameter_mode;
    stack->frames[stack->count - 1u].backquote_escape_double_quote = escape_double_quote;
    for (size_t i = 0u; i < ash_matched_opener_length(frame); i++) {
        (void)ash_lexer_advance_logical(lexer);
    }
    return 0;
}

/* Skip an outer escape prefix without losing the physical source position. */
static size_t ash_matched_backquote_byte_position(const struct ash_lexer* lexer, size_t pos, bool double_quote) {
    if (pos < lexer->length && lexer->input[pos] == '\\' && pos + 1u < lexer->length && ash_backquote_escape(lexer->input[pos + 1u], double_quote))
        return pos + 1u;
    return pos;
}

/* For PID lookahead, a backquote removes one escape before a dollar.
 * Keep the offset in physical bytes; the child still owns the actual decode. */
static bool ash_matched_dollar_at(const struct ash_lexer* lexer, size_t* pos, bool backquote) {
    char ch = ash_lexer_peek_logical_at(lexer, pos);
    if (backquote && ch == '\\' && *pos + 1u < lexer->length && lexer->input[*pos + 1u] == '$')
        ++*pos;
    else if (ch != '$')
        return false;
    ++*pos;
    return true;
}

/* A pair of source backslashes has left one backslash for the child.
 * Match its operand without consuming an outer backquote terminator. */
static bool ash_matched_backquote_child_escape(struct ash_lexer* lexer, bool child_double_quote, bool outer_double_quote) {
    size_t pos = lexer->offset;
    char next = ash_lexer_peek_logical_at(lexer, &pos);
    if (next == '\\') {
        /* Before an ordinary byte this slash survives too: only the slash
         * is quoted, not the following operator or word separator. */
        pos = ash_matched_backquote_byte_position(lexer, pos, outer_double_quote) + 1u;
    }
    else if (next == '\n') {
        ash_lexer_advance_count(lexer, pos + 1u - lexer->offset);
        return false; /* A line continuation does not contribute a quoted byte. */
    }
    else if (next != '\0' && next != '`' && (!child_double_quote || next == '$' || next == '"'))
        pos++;
    ash_lexer_advance_count(lexer, pos - lexer->offset);
    return true;
}

/* The Bash quote matcher can balance a braced or parenthesized span even
 * after a PID. In other contexts the second dollar never opens a frame. */
static bool ash_matched_take_pid(struct ash_lexer* lexer, bool balance_span, bool backquote) {
    size_t pos = lexer->offset;
    if (!ash_matched_dollar_at(lexer, &pos, backquote) || !ash_matched_dollar_at(lexer, &pos, backquote))
        return false;
    size_t after = pos;
    char next = balance_span ? ash_lexer_peek_logical_at(lexer, &after) : '\0';
    if (next == '{' || next == '(')
        return false;
    ash_lexer_advance_count(lexer, pos - lexer->offset);
    return true;
}

static bool ash_lexer_dollar_frame(
    const struct ash_lexer* lexer,
    bool quote_forms,
    enum ash_matched_frame_kind* frame
) {
    if (ash_lexer_starts_with(lexer, "$((")) {
        *frame = ASH_MATCH_ARITHMETIC;
        return true;
    }
    if (ash_lexer_starts_with(lexer, "${")) {
        *frame = ASH_MATCH_PARAMETER;
        return true;
    }
    if (ash_lexer_starts_with(lexer, "$(")) {
        *frame = ASH_MATCH_COMMAND;
        return true;
    }
    if (quote_forms && ash_lexer_starts_with(lexer, "$'")) {
        *frame = ASH_MATCH_ANSI_C_QUOTE;
        return true;
    }
    if (quote_forms && ash_lexer_starts_with(lexer, "$\"")) {
        *frame = ASH_MATCH_LOCALE_QUOTE;
        return true;
    }
    return false;
}

static bool ash_lexer_process_substitution_at(
    const struct ash_lexer* lexer,
    size_t position
) {
    if ((lexer->options.flags & ASH_LEXER_PROCESS_SUBSTITUTION) == 0u) {
        return false;
    }
    char direction = ash_lexer_peek_logical_at(lexer, &position);
    if (direction != '<' && direction != '>') {
        return false;
    }
    position++;
    return ash_lexer_peek_logical_at(lexer, &position) == '(';
}

static bool ash_lexer_starts_process_substitution(
    const struct ash_lexer* lexer
) {
    return ash_lexer_process_substitution_at(lexer, lexer->offset);
}

static bool ash_lexer_starts_extglob(
    const struct ash_lexer* lexer
) {
    if (lexer->operand_mode != ASH_LEX_PATTERN_RHS && (lexer->options.flags & ASH_LEXER_EXTGLOB) == 0u) {
        return false;
    }
    char operator = ash_lexer_peek_logical(lexer, 0u);
    return operator != '\0' &&
        strchr("?*+@!", operator) != NULL &&
        ash_lexer_peek_logical(lexer, 1u) == '(';
}

static const char* ash_matched_error(
    enum ash_matched_frame_kind root
) {
    switch (root) {
        case ASH_MATCH_PARAMETER:
            return "unterminated parameter expansion";
        case ASH_MATCH_COMMAND:
            return "unterminated command substitution";
        case ASH_MATCH_ARITHMETIC:
            return "unterminated arithmetic expansion";
        case ASH_MATCH_PROCESS:
            return "unterminated process substitution";
        case ASH_MATCH_BACKQUOTE:
            return "unterminated backquote substitution";
        case ASH_MATCH_PAREN:
        case ASH_MATCH_SINGLE_QUOTE:
        case ASH_MATCH_DOUBLE_QUOTE:
        case ASH_MATCH_ANSI_C_QUOTE:
        case ASH_MATCH_LOCALE_QUOTE:
        case ASH_MATCH_COUNT:
        case ASH_MATCH_CASE:
        case ASH_MATCH_DELIMITER:
            break;
    }
    return "unterminated shell construct";
}

static int ash_word_save_raw_span(struct ash_word_part* part, const char* text, size_t length) {
    if (length == SIZE_MAX) {
        errno = ENOMEM;
        return -1;
    }
    char* source = malloc(length + 1u);
    if (source == NULL) {
        errno = ENOMEM;
        return -1;
    }
    memcpy(source, text, length);
    source[length] = '\0';
    part->raw_source = source;
    part->raw_length = length;
    return 0;
}

static int ash_word_fold_here_document_span(struct ash_word* word, const struct ash_lexer* lexer, size_t start) {
    struct ash_word_part* part = &word->parts[word->count - 1u];
    if (lexer->word_source != ASH_WORD_SOURCE_DOCUMENT || !ash_here_document_needs_normalization(part->text, part->length, false, lexer->here_document_strip_tabs, false)) {
        return 0;
    }
    size_t length = lexer->offset - start;
    if (ash_word_save_raw_span(part, lexer->input + start, length) != 0)
        return -1;
    part->length = ash_here_document_normalize_span(part->text, part->length, false, lexer->here_document_strip_tabs, false);
    return 0;
}

static bool ash_matched_substitution_spelling(enum ash_matched_frame_kind root, char opener, enum ash_word_part_kind* kind, const char** prefix, const char** suffix) {
    switch (root) {
        case ASH_MATCH_COMMAND:
            *kind = ASH_WORD_COMMAND_SUBSTITUTION;
            *prefix = "$(";
            *suffix = ")";
            break;
        case ASH_MATCH_ARITHMETIC:
            *kind = ASH_WORD_ARITHMETIC;
            *prefix = "$((";
            *suffix = "))";
            break;
        case ASH_MATCH_PROCESS:
            *kind = ASH_WORD_PROCESS_SUBSTITUTION;
            *prefix = opener == '<' ? "<(" : ">(";
            *suffix = ")";
            break;
        case ASH_MATCH_PARAMETER:
        case ASH_MATCH_PAREN:
        case ASH_MATCH_BACKQUOTE:
        case ASH_MATCH_SINGLE_QUOTE:
        case ASH_MATCH_DOUBLE_QUOTE:
        case ASH_MATCH_ANSI_C_QUOTE:
        case ASH_MATCH_LOCALE_QUOTE:
        case ASH_MATCH_COUNT:
        case ASH_MATCH_CASE:
        case ASH_MATCH_DELIMITER:
        default:
            errno = EINVAL;
            return false;
    }
    return true;
}

static int ash_word_append_matched_span(struct ash_word* word,
                                        enum ash_quote_kind quote,
                                        enum ash_matched_frame_kind root,
                                        struct ash_source_location location,
                                        const struct ash_lexer* lexer,
                                        size_t start,
                                        size_t body_start,
                                        size_t body_end) {
    if (root == ASH_MATCH_PARAMETER) {
        int result = ash_word_append_parameter_span(word, quote, location, lexer->input + start, lexer->offset - start, 0u, false);
        if (result == 0) {
            word->parts[word->count - 1u].word_source = lexer->word_source;
            word->parts[word->count - 1u].here_document_strip_tabs = lexer->here_document_strip_tabs;
        }
        return result;
    }
    if (root == ASH_MATCH_BACKQUOTE) {
        int result = ash_word_append_span(word, ASH_WORD_BACKQUOTE, quote, location, lexer->input + start, lexer->offset - start);
        return result == 0 ? ash_word_fold_here_document_span(word, lexer, start) : result;
    }

    enum ash_word_part_kind kind;
    const char* prefix;
    const char* suffix;
    if (!ash_matched_substitution_spelling(root, lexer->input[start], &kind, &prefix, &suffix))
        return -1;

    int result = ash_word_append_span(word, kind, quote, location, prefix, strlen(prefix)) != 0 || ash_word_extend_span(word, kind, quote, lexer->input + body_start, body_end - body_start) != 0 ||
                         ash_word_extend_span(word, kind, quote, suffix, strlen(suffix)) != 0
                     ? -1
                     : 0;
    if (result == 0 && root == ASH_MATCH_ARITHMETIC && (body_start - start != strlen(prefix) || lexer->offset - body_end != strlen(suffix))) {
        size_t length = lexer->offset - start;
        if (length == SIZE_MAX) {
            errno = ENOMEM;
            return -1;
        }
        char* source = malloc(length + 1u);
        if (source == NULL) {
            return -1;
        }
        memcpy(source, lexer->input + start, length);
        source[length] = '\0';
        struct ash_word_part* part = &word->parts[word->count - 1u];
        part->raw_source = source;
        part->raw_length = length;
    }
    if (result == 0 && root == ASH_MATCH_ARITHMETIC) {
        word->parts[word->count - 1u].word_source = lexer->word_source;
        word->parts[word->count - 1u].here_document_strip_tabs = lexer->here_document_strip_tabs;
    }
    return result == 0 && root == ASH_MATCH_COMMAND ? ash_word_fold_here_document_span(word, lexer, start) : result;
}

static bool ash_matched_comment_separator(const struct ash_lexer* lexer, size_t distance) {
    char ch = ash_lexer_peek_logical(lexer, distance);
    return ash_lexer_blank_width(lexer, distance) != 0u || ch == '\0' || ash_operator_start(ch);
}

static enum ash_reserved_word ash_lexer_matched_reserved_word(const struct ash_lexer* lexer) {
    char spelling[sizeof("until")];
    size_t length = 0u;
    while (length < sizeof(spelling) - 1u) {
        char ch = ash_lexer_peek_logical(lexer, length);
        if (ch == '\0' || ash_matched_comment_separator(lexer, length)) {
            return ash_reserved_word_from_span(spelling, length);
        }
        spelling[length++] = ch;
    }
    char next = ash_lexer_peek_logical(lexer, length);
    return next == '\0' || ash_matched_comment_separator(lexer, length) ? ash_reserved_word_from_span(spelling, length) : ASH_RESERVED_NONE;
}

static bool ash_lexer_word_boundary(const struct ash_lexer* lexer);

static const struct ash_matched_frame* ash_matched_enclosing_backquote(const struct ash_matched_stack* stack, size_t index) {
    size_t owner = stack->frames[index].backquote_owner;
    return owner == SIZE_MAX ? NULL : &stack->frames[owner];
}

static bool ash_matched_append_raw_delimiter(const struct ash_lexer* lexer, const struct ash_matched_stack* stack, const struct ash_matched_frame* frame) {
    struct bx_text_buffer* delimiter = &stack->frames[frame->delimiter_owner].delimiter->delimiter;
    size_t start = frame->capture_start;
    size_t end = lexer->offset;
    const char* suffix = "";
    if (frame->kind != ASH_MATCH_PARAMETER && frame->kind != ASH_MATCH_BACKQUOTE) {
        enum ash_word_part_kind kind;
        const char* prefix;
        if (!ash_matched_substitution_spelling(frame->kind, lexer->input[start], &kind, &prefix, &suffix) || !bx_text_buffer_append_span(delimiter, prefix, strlen(prefix)))
            return false;
        start = frame->capture_body_start;
        end = frame->capture_end;
    }
    size_t offset = delimiter->length;
    size_t length = end - start;
    if (!bx_text_buffer_append_span(delimiter, lexer->input + start, length))
        return false;
    /* The delimiter is never expanded. Apply the source layers before the
     * child's parameter spelling rules, only within this captured segment. */
    char* segment = delimiter->data + offset;
    if (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT)
        length = ash_here_document_normalize_span(segment, length, false, lexer->here_document_strip_tabs, false);
    const struct ash_matched_frame* backquote = ash_matched_enclosing_backquote(stack, frame->delimiter_owner);
    if (backquote != NULL)
        length = ash_backquote_decode(segment, length, 0u, backquote->backquote_escape_double_quote);
    if (frame->kind == ASH_MATCH_PARAMETER)
        length = ash_parameter_normalize(segment, segment, length, 0u, false);
    delimiter->length = offset + length;
    return *suffix == '\0' || bx_text_buffer_append_span(delimiter, suffix, strlen(suffix));
}

static bool ash_matched_pop(struct ash_matched_stack* stack, const struct ash_lexer* lexer) {
    struct ash_matched_frame* frame = &stack->frames[stack->count - 1u];
    if (frame->capture_raw && !ash_matched_append_raw_delimiter(lexer, stack, frame))
        return false;
    assert(frame->documents == NULL);
    stack->count--;
    return true;
}

static int ash_matched_push_delimiter_part(struct ash_lexer* lexer, struct ash_matched_stack* stack, enum ash_matched_frame_kind kind, bool raw) {
    size_t owner = stack->count - 1u;
    if (stack->frames[owner].kind != ASH_MATCH_DELIMITER) {
        owner = stack->frames[owner].delimiter_owner;
    }
    size_t start = lexer->offset;
    if (ash_lexer_push_matched_frame(lexer, stack, kind) != 0) {
        return -1;
    }
    struct ash_matched_frame* child = &stack->frames[stack->count - 1u];
    child->delimiter_owner = owner;
    child->capture_raw = raw;
    child->capture_start = raw ? start : lexer->offset;
    child->capture_body_start = lexer->offset;
    return 0;
}

/* A grave exposed by the outer backquote opens a literal delimiter part.
 * Copy its child spelling, not its value. Only an exposed grave unescaped
 * in the child can close it; a physical unescaped grave belongs to the parent. */
static enum ash_lexer_result ash_matched_delimiter_grave(struct ash_lexer* lexer, struct ash_matched_document* document, bool outer_double_quote) {
    struct ash_source_location location = ash_lexer_current_location(lexer);
    bool escaped = false;
    document->word_started = true;
    if (!bx_text_buffer_append_char(&document->delimiter, ash_lexer_advance(lexer)))
        goto out_of_memory;
    for (;;) {
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_at_end(lexer) || ash_lexer_peek(lexer, 0u) == '`')
            return ash_lexer_fail(lexer, ash_lexer_at_end(lexer) ? ASH_LEXER_INCOMPLETE : ASH_LEXER_ERROR, location, "unterminated backquote in here-document delimiter");
        size_t pos = ash_matched_backquote_byte_position(lexer, lexer->offset, outer_double_quote);
        ash_lexer_advance_count(lexer, pos - lexer->offset);
        char byte = ash_lexer_advance(lexer);
        if (!bx_text_buffer_append_char(&document->delimiter, byte))
            goto out_of_memory;
        if (byte == '`' && !escaped)
            return ASH_LEXER_TOKEN;
        escaped = byte == '\\' && !escaped;
    }
out_of_memory:
    return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
}

static enum ash_lexer_result ash_matched_delimiter_escape(struct ash_lexer* lexer, struct ash_matched_document* document, const struct ash_matched_frame* backquote, bool double_quote) {
    (void)ash_lexer_advance(lexer);
    char next = ash_lexer_peek(lexer, 0u);
    if (backquote != NULL) {
        if (next == '`')
            return ash_matched_delimiter_grave(lexer, document, backquote->backquote_escape_double_quote);
        if (next == '$' || (next == '"' && backquote->backquote_escape_double_quote))
            return ASH_LEXER_TOKEN;
        if (next == '\\') {
            /* The pair leaves one child backslash. Find its decoded operand. */
            (void)ash_lexer_advance(lexer);
            ash_lexer_skip_line_continuations(lexer);
            size_t operand = ash_matched_backquote_byte_position(lexer, lexer->offset, backquote->backquote_escape_double_quote);
            ash_lexer_advance_count(lexer, operand - lexer->offset);
            next = ash_lexer_peek(lexer, 0u);
            if (next == '\n') {
                (void)ash_lexer_advance(lexer);
                return ASH_LEXER_TOKEN;
            }
        }
    }
    if (ash_lexer_at_end(lexer))
        return ASH_LEXER_TOKEN;
    char byte = !double_quote || ash_backquote_escape(next, true) ? ash_lexer_advance(lexer) : '\\';
    document->word_started = true;
    document->quoted = true;
    return bx_text_buffer_append_char(&document->delimiter, byte) ? ASH_LEXER_TOKEN : ash_lexer_fail(lexer, ASH_LEXER_ERROR, document->location, "out of memory");
}

static bool ash_matched_append_delimiter_span(const struct ash_lexer* lexer, const struct ash_matched_stack* stack, const struct ash_matched_frame* part) {
    struct bx_text_buffer* delimiter = &stack->frames[part->delimiter_owner].delimiter->delimiter;
    const struct ash_matched_frame* backquote = ash_matched_enclosing_backquote(stack, part->delimiter_owner);
    const char* source = lexer->input + part->capture_start;
    size_t length = lexer->offset - part->capture_start - 1u; /* exclude closing apostrophe */
    struct bx_text_buffer normalized = {0};
    bool fold_document = lexer->word_source == ASH_WORD_SOURCE_DOCUMENT && ash_here_document_needs_normalization(source, length, false, lexer->here_document_strip_tabs, false);
    if (fold_document || (backquote != NULL && ash_backquote_first_escape(source, length, backquote->backquote_escape_double_quote) != length)) {
        if (!bx_text_buffer_append_span(&normalized, source, length))
            return false;
        if (fold_document)
            length = ash_here_document_normalize_span(normalized.data, length, false, lexer->here_document_strip_tabs, false);
        if (backquote != NULL)
            length = ash_backquote_decode(normalized.data, length, 0u, backquote->backquote_escape_double_quote);
        source = normalized.data;
    }
    bool appended = part->kind == ASH_MATCH_ANSI_C_QUOTE ? ash_quote_append_dollar_single(delimiter, source, length, (lexer->options.flags & ASH_LEXER_BRACED_HEX_ESCAPE) != 0u)
                                                         : bx_text_buffer_append_span(delimiter, source, length);
    bx_text_buffer_destroy(&normalized);
    return appended;
}

static enum ash_lexer_result ash_matched_read_documents(struct ash_lexer* lexer, struct ash_matched_stack* stack, size_t input_owner) {
    struct ash_matched_frame* owner = &stack->frames[input_owner];
    const struct ash_matched_frame* backquote = ash_matched_enclosing_backquote(stack, input_owner);
    struct bx_text_buffer decoded_line = {0};
    struct bx_text_buffer logical_line;
    bx_text_buffer_init(&logical_line);
    struct bx_text_buffer outer_line = {0};
    while (owner->documents != NULL) {
        struct ash_matched_document* document = owner->documents;
        bool matched = false;
        while (!ash_lexer_at_end(lexer)) {
            size_t start = lexer->offset;
            bool line_start = lexer->here_document_read.line_start;
            while (!ash_lexer_at_end(lexer) && ash_lexer_advance(lexer) != '\n') {
            }
            const char* physical = lexer->input + start;
            size_t length = lexer->offset - start;
            if (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT &&
                (outer_line.length != 0u || ash_here_document_needs_normalization(physical, length, false, lexer->here_document_strip_tabs, line_start))) {
                size_t prefix = outer_line.length;
                if (!bx_text_buffer_append_span(&outer_line, physical, length)) {
                    goto out_of_memory;
                }
                outer_line.length = prefix + ash_here_document_normalize_span(outer_line.data + prefix, length, false, lexer->here_document_strip_tabs, line_start);
                if (!ash_lexer_at_end(lexer) && (outer_line.length == 0u || outer_line.data[outer_line.length - 1u] != '\n')) {
                    continue;
                }
                physical = outer_line.data;
                length = outer_line.length;
            }
            /* Match the bytes the child will parse, after any containing
             * document normalization and before the child heredoc's folding. */
            if (backquote != NULL) {
                size_t first = ash_backquote_first_escape(physical, length, backquote->backquote_escape_double_quote);
                if (first != length || decoded_line.length != 0u) {
                    size_t prefix = decoded_line.length;
                    if (!bx_text_buffer_append_span(&decoded_line, physical, length))
                        goto out_of_memory;
                    if (first != length)
                        decoded_line.length = prefix + ash_backquote_decode(decoded_line.data + prefix, length, first, backquote->backquote_escape_double_quote);
                    physical = decoded_line.data;
                    length = decoded_line.length;
                    if (!ash_lexer_at_end(lexer) && (length == 0u || physical[length - 1u] != '\n')) {
                        bx_text_buffer_clear(&outer_line);
                        continue;
                    }
                }
            }
            enum ash_here_document_line_result result =
                ash_here_document_match_line(&logical_line, physical, length, document->delimiter.data, document->delimiter.length, document->quoted, document->strip_tabs);
            bx_text_buffer_clear(&decoded_line);
            bx_text_buffer_clear(&outer_line);
            if (result == ASH_HERE_DOCUMENT_LINE_ERROR) {
                goto out_of_memory;
            }
            if (result == ASH_HERE_DOCUMENT_LINE_DELIMITER) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            bx_text_buffer_destroy(&logical_line);
            bx_text_buffer_destroy(&outer_line);
            bx_text_buffer_destroy(&decoded_line);
            return ash_lexer_fail(lexer, ASH_LEXER_INCOMPLETE, document->location, "here-document delimited by end-of-file");
        }
        owner->documents = document->next;
        if (owner->documents == NULL) {
            owner->last_document = NULL;
        }
        bx_text_buffer_destroy(&document->delimiter);
        free(document);
    }
    bx_text_buffer_destroy(&logical_line);
    bx_text_buffer_destroy(&outer_line);
    bx_text_buffer_destroy(&decoded_line);
    return ASH_LEXER_TOKEN;
out_of_memory:
    bx_text_buffer_destroy(&logical_line);
    bx_text_buffer_destroy(&outer_line);
    bx_text_buffer_destroy(&decoded_line);
    return ash_lexer_fail(lexer, ASH_LEXER_ERROR, owner->documents->location, "out of memory");
}

/*
 * Matched shell constructs share one iterative scanner. The explicit frame
 * stack makes nesting depth input-owned rather than C-stack-owned, while the
 * inline frame storage keeps the ordinary non-nested path allocation-free.
 */
static enum ash_lexer_result ash_lexer_scan_matched(struct ash_lexer* lexer, struct ash_word* word, enum ash_quote_kind quote, enum ash_matched_frame_kind root, bool backquote_escape_double_quote) {
    assert(root == ASH_MATCH_PARAMETER || root == ASH_MATCH_COMMAND || root == ASH_MATCH_ARITHMETIC || root == ASH_MATCH_PROCESS || root == ASH_MATCH_BACKQUOTE ||
           (word == NULL && (root == ASH_MATCH_SINGLE_QUOTE || root == ASH_MATCH_DOUBLE_QUOTE || root == ASH_MATCH_LOCALE_QUOTE || root == ASH_MATCH_ANSI_C_QUOTE)));
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    size_t start = lexer->offset;
    struct ash_matched_stack stack;
    ash_matched_stack_init(&stack);
    enum ash_operand_quote_mode parameter_mode =
        root == ASH_MATCH_PARAMETER ? ash_lexer_parameter_mode(lexer, quote == ASH_QUOTE_DOUBLE || quote == ASH_QUOTE_LOCALE, lexer->word_source != ASH_WORD_SOURCE_COMMAND) : ASH_OPERAND_UNQUOTED;
    if (ash_lexer_push_matched_frame(lexer, &stack, root) != 0) {
        ash_matched_stack_destroy(&stack);
        return ash_lexer_fail(
            lexer,
            ASH_LEXER_ERROR,
            location,
            "out of memory"
        );
    }
    stack.frames[0].parameter_mode = parameter_mode;
    stack.frames[0].backquote_escape_double_quote = backquote_escape_double_quote;
    size_t body_start = lexer->offset;
    size_t body_end = body_start;
    enum ash_lexer_result scanner_result = ASH_LEXER_ERROR;

    while (stack.count != 0u) {
        struct ash_matched_frame* active =
            &stack.frames[stack.count - 1u];
        enum ash_matched_frame_kind frame = active->kind;
        if (ash_lexer_at_end(lexer)) {
            break;
        }

        char ch;
        if (frame == ASH_MATCH_DELIMITER) {
            struct ash_matched_document* document = active->delimiter;
            ash_lexer_skip_line_continuations(lexer);
            if (ash_lexer_at_end(lexer)) {
                break;
            }
            ch = ash_lexer_peek(lexer, 0u);
            size_t blank_width = ash_lexer_blank_width(lexer, 0u);
            if (!document->word_started && blank_width != 0u) {
                ash_lexer_advance_logical_count(lexer, blank_width);
                continue;
            }
            /* Leave the input owner's closing grave for its pending-document check. */
            bool parent_close = ch == '`' && stack.frames[active->input_owner].kind == ASH_MATCH_BACKQUOTE;
            if (parent_close || ash_lexer_word_boundary(lexer) || (!document->word_started && ch == '#')) {
                if (!document->word_started) {
                    ash_lexer_fail(lexer, ASH_LEXER_ERROR, document->location, "expected here-document delimiter");
                    goto scanner_error;
                }
                if (!ash_matched_pop(&stack, lexer)) {
                    goto out_of_memory;
                }
                continue;
            }
            if (ch == '\\') {
                enum ash_lexer_result result = ash_matched_delimiter_escape(lexer, document, ash_matched_enclosing_backquote(&stack, stack.count - 1u), false);
                if (result != ASH_LEXER_TOKEN) {
                    scanner_result = result;
                    goto scanner_error;
                }
                continue;
            }
            document->word_started = true;
            if (ch == '$' && ash_matched_take_pid(lexer, false, active->backquote_owner != SIZE_MAX)) {
                if (!bx_text_buffer_append_span(&document->delimiter, "$$", 2u))
                    goto out_of_memory;
                continue;
            }
            enum ash_matched_frame_kind nested;
            bool raw = false;
            bool push = true;
            if (ch == '\'') {
                nested = ASH_MATCH_SINGLE_QUOTE;
            }
            else if (ch == '"') {
                nested = ASH_MATCH_DOUBLE_QUOTE;
            }
            else if (ch == '$' && ash_lexer_dollar_frame(lexer, true, &nested)) {
                raw = nested != ASH_MATCH_ANSI_C_QUOTE && nested != ASH_MATCH_LOCALE_QUOTE;
            }
            else if (ch == '`') {
                nested = ASH_MATCH_BACKQUOTE;
                raw = true;
            }
            else if (ash_lexer_starts_process_substitution(lexer)) {
                nested = ASH_MATCH_PROCESS;
                raw = true;
            }
            else {
                push = false;
            }
            if (push) {
                document->quoted |= !raw;
                if (ash_matched_push_delimiter_part(lexer, &stack, nested, raw) != 0) {
                    goto out_of_memory;
                }
                continue;
            }
            if (!bx_text_buffer_append_char(&document->delimiter, ch)) {
                goto out_of_memory;
            }
            (void)ash_lexer_advance(lexer);
            continue;
        }
        if (frame == ASH_MATCH_SINGLE_QUOTE || frame == ASH_MATCH_ANSI_C_QUOTE) {
            bool dollar_single = frame == ASH_MATCH_ANSI_C_QUOTE;
            const struct ash_matched_frame* backquote = dollar_single ? ash_matched_enclosing_backquote(&stack, stack.count - 1u) : NULL;
            while (!ash_lexer_at_end(lexer)) {
                ch = ash_lexer_advance(lexer);
                if (ch == '\'') {
                    if (active->delimiter_owner != SIZE_MAX && !ash_matched_append_delimiter_span(lexer, &stack, active))
                        goto out_of_memory;
                    if (!ash_matched_pop(&stack, lexer))
                        goto out_of_memory;
                    break;
                }
                if (dollar_single && ch == '\\' && !ash_lexer_at_end(lexer)) {
                    char escaped = ash_lexer_advance(lexer);
                    if (escaped == '\\' && backquote != NULL)
                        (void)ash_matched_backquote_child_escape(lexer, false, backquote->backquote_escape_double_quote);
                }
            }
            continue;
        }
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_at_end(lexer)) {
            break;
        }
        ch = ash_lexer_peek(lexer, 0u);
        if (active->capture_raw) {
            active->capture_end = lexer->offset;
        }
        /* In default Bash the first unescaped backquote ends the body.
         * Its syntax, including redirections, belongs to the child parser
         * and must not be checked if expansion skips the substitution. */
        if (frame == ASH_MATCH_BACKQUOTE && (lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES) && ch != '`') {
            (void)ash_lexer_advance(lexer);
            if (ch == '\\' && !ash_lexer_at_end(lexer))
                (void)ash_lexer_advance(lexer);
            continue;
        }
        bool input_context = active->commands_enabled || (frame == ASH_MATCH_BACKQUOTE && active->backquote_quote == ASH_QUOTE_NONE);
        bool case_pattern = frame == ASH_MATCH_CASE && active->case_phase != ASH_MATCH_CASE_BODY;
        if (input_context && !case_pattern && (ch == '\n' || ch == '<')) {
            struct ash_matched_frame* owner = active->input_owner == SIZE_MAX ? NULL : &stack.frames[active->input_owner];
            if (ch == '\n' && owner != NULL && owner->documents != NULL) {
                (void)ash_lexer_advance(lexer);
                enum ash_lexer_result result = ash_matched_read_documents(lexer, &stack, active->input_owner);
                if (result != ASH_LEXER_TOKEN) {
                    scanner_result = result;
                    goto scanner_error;
                }
                if (active->for_phase == ASH_MATCH_FOR_WORDLIST) {
                    active->for_phase = ASH_MATCH_FOR_DO;
                }
                active->word_start = true;
                active->command_start = active->for_phase == ASH_MATCH_FOR_NONE;
                active->comment_eligible = true;
                continue;
            }
            size_t operator_end = lexer->offset;
            const struct ash_operator* operator = ch == '<' ? ash_lexer_match_operator(lexer, active->backquote_owner != SIZE_MAX, &operator_end) : NULL;
            if (operator != NULL && operator->kind == ASH_TOKEN_TLESS) {
                ash_lexer_advance_count(lexer, operator_end - lexer->offset);
                continue;
            }
            if (owner != NULL && operator != NULL && (operator->kind == ASH_TOKEN_DLESS || operator->kind == ASH_TOKEN_DLESS_DASH)) {
                struct ash_matched_document* document = calloc(1u, sizeof(*document));
                if (document == NULL) {
                    goto out_of_memory;
                }
                bx_text_buffer_init(&document->delimiter);
                document->location = ash_lexer_current_location(lexer);
                document->strip_tabs = operator->kind == ASH_TOKEN_DLESS_DASH;
                if (owner->last_document == NULL) {
                    owner->documents = document;
                }
                else {
                    owner->last_document->next = document;
                }
                owner->last_document = document;
                ash_lexer_advance_count(lexer, operator_end - lexer->offset);
                if (ash_matched_stack_push(&stack, ASH_MATCH_DELIMITER) != 0) {
                    goto out_of_memory;
                }
                stack.frames[stack.count - 1u].delimiter = document;
                continue;
            }
        }
        if (frame == ASH_MATCH_BACKQUOTE) {
            bool single = active->backquote_quote == ASH_QUOTE_SINGLE || active->backquote_quote == ASH_QUOTE_DOLLAR_SINGLE;
            if (!single && (ch == '$' || (ch == '\\' && ash_lexer_peek(lexer, 1u) == '$'))) {
                active->comment_eligible = false;
                if (ash_matched_take_pid(lexer, false, true))
                    continue;
                if (ch == '\\')
                    (void)ash_lexer_advance(lexer);
                /* Match the child's quote after outer escape removal. The
                 * child parser still owns decoding the dollar-single text. */
                if (active->backquote_quote == ASH_QUOTE_NONE && ash_lexer_starts_with(lexer, "$'")) {
                    ash_lexer_advance_logical_count(lexer, 2u);
                    active->backquote_quote = ASH_QUOTE_DOLLAR_SINGLE;
                    continue;
                }
                enum ash_matched_frame_kind nested;
                if (ash_lexer_dollar_frame(lexer, false, &nested)) {
                    if (ash_lexer_push_matched_frame(lexer, &stack, nested) != 0)
                        goto out_of_memory;
                }
                else
                    (void)ash_lexer_advance(lexer);
                continue;
            }
            if (ch == '\\' && ash_lexer_peek(lexer, 1u) != '\0') {
                char next = ash_lexer_peek(lexer, 1u);
                if (active->backquote_quote == ASH_QUOTE_SINGLE) {
                    /* Only the outer escape layer is active. A retained
                     * backslash cannot quote the child's closing apostrophe. */
                    ash_lexer_advance_count(lexer, ash_backquote_escape(next, active->backquote_escape_double_quote) ? 2u : 1u);
                    continue;
                }
                if (next == '"' && active->backquote_escape_double_quote) {
                    (void)ash_lexer_advance(lexer); /* The quote itself reaches the child. */
                    continue;
                }
                ash_lexer_advance_count(lexer, 2u);
                if (next != '\\' || ash_matched_backquote_child_escape(lexer, active->backquote_quote == ASH_QUOTE_DOUBLE, active->backquote_escape_double_quote))
                    active->comment_eligible = false;
                continue;
            }
            if (ch == '`') {
                if (active->documents != NULL) {
                    ash_lexer_fail(lexer, ASH_LEXER_ERROR, ash_lexer_current_location(lexer), "here-document requires newline before substitution close");
                    goto scanner_error;
                }
                if (stack.count == 1u) {
                    body_end = lexer->offset;
                }
                (void)ash_lexer_advance(lexer);
                if (!ash_matched_pop(&stack, lexer)) {
                    goto out_of_memory;
                }
                continue;
            }

            if (single) {
                (void)ash_lexer_advance(lexer);
                if (ch == '\'') {
                    active->backquote_quote = ASH_QUOTE_NONE;
                }
                continue;
            }
            if (active->backquote_quote == ASH_QUOTE_DOUBLE) {
                if (ch == '"')
                    active->backquote_quote = ASH_QUOTE_NONE;
                (void)ash_lexer_advance(lexer);
                continue;
            }
            if (ch == '#' && active->comment_eligible) {
                ash_lexer_skip_comment(lexer, ASH_COMMENT_BACKQUOTE_BODY);
                continue;
            }
            if (ch == '\'') {
                active->backquote_quote = ASH_QUOTE_SINGLE;
                active->comment_eligible = false;
                (void)ash_lexer_advance(lexer);
                continue;
            }
            if (ch == '"') {
                active->backquote_quote = ASH_QUOTE_DOUBLE;
                active->comment_eligible = false;
                (void)ash_lexer_advance(lexer);
                continue;
            }

            if (ash_lexer_starts_process_substitution(lexer)) {
                if (ash_lexer_push_matched_frame(
                        lexer,
                        &stack,
                        ASH_MATCH_PROCESS
                    ) != 0) {
                    goto out_of_memory;
                }
                continue;
            }
            active->comment_eligible =
                ash_matched_comment_separator(lexer, 0u);
            size_t blank_width = ash_lexer_blank_width(lexer, 0u);
            if (blank_width > 1u) {
                ash_lexer_advance_logical_count(lexer, blank_width);
            }
            else {
                (void)ash_lexer_advance(lexer);
            }
            continue;
        }

        const struct ash_matched_frame* backquote = ash_matched_enclosing_backquote(&stack, stack.count - 1u);
        if (backquote != NULL && ch == '\\') {
            char next = ash_lexer_peek(lexer, 1u);
            if (next == '$' || (next == '"' && backquote->backquote_escape_double_quote)) {
                /* Dispatch the exposed child syntax at its physical offset. */
                (void)ash_lexer_advance(lexer);
                ch = next;
            }
        }
        if (frame == ASH_MATCH_DOUBLE_QUOTE ||
            frame == ASH_MATCH_LOCALE_QUOTE) {
            struct ash_matched_document* delimiter_document = active->delimiter_owner == SIZE_MAX ? NULL : stack.frames[active->delimiter_owner].delimiter;
            if (ch == '\\') {
                if (delimiter_document != NULL) {
                    enum ash_lexer_result result = ash_matched_delimiter_escape(lexer, delimiter_document, backquote, true);
                    if (result != ASH_LEXER_TOKEN) {
                        scanner_result = result;
                        goto scanner_error;
                    }
                }
                else if (backquote != NULL && ash_lexer_peek(lexer, 1u) == '\\') {
                    ash_lexer_advance_count(lexer, 2u);
                    (void)ash_matched_backquote_child_escape(lexer, true, backquote->backquote_escape_double_quote);
                }
                else {
                    char next = ash_lexer_peek(lexer, 1u);
                    ash_lexer_advance_count(lexer, next != '\0' && strchr("$`\"\\", next) != NULL ? 2u : 1u);
                }
                continue;
            }
            if (ch == '"') {
                (void)ash_lexer_advance(lexer);
                if (!ash_matched_pop(&stack, lexer)) {
                    goto out_of_memory;
                }
                continue;
            }

            if (ch == '$' && ash_matched_take_pid(lexer, delimiter_document == NULL && (lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES), backquote != NULL)) {
                if (delimiter_document != NULL && !bx_text_buffer_append_span(&delimiter_document->delimiter, "$$", 2u))
                    goto out_of_memory;
                continue;
            }
            enum ash_matched_frame_kind nested;
            if (ch == '$' &&
                ash_lexer_dollar_frame(lexer, false, &nested)) {
                int pushed = delimiter_document != NULL ? ash_matched_push_delimiter_part(lexer, &stack, nested, true) : ash_lexer_push_matched_frame(lexer, &stack, nested);
                if (pushed != 0) {
                    goto out_of_memory;
                }
                continue;
            }
            if (ch == '`') {
                int pushed = delimiter_document != NULL ? ash_matched_push_delimiter_part(lexer, &stack, ASH_MATCH_BACKQUOTE, true) : ash_lexer_push_matched_frame(lexer, &stack, ASH_MATCH_BACKQUOTE);
                if (pushed != 0) {
                    goto out_of_memory;
                }
                continue;
            }
            if (delimiter_document != NULL && !bx_text_buffer_append_char(&delimiter_document->delimiter, ch)) {
                goto out_of_memory;
            }
            (void)ash_lexer_advance(lexer);
            continue;
        }

        bool literal_arithmetic_quotes = active->arithmetic_context && !(lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES);
        if (ch == '\\') {
            if (backquote != NULL && ash_lexer_peek(lexer, 1u) == '\\') {
                ash_lexer_advance_count(lexer, 2u);
                if (!ash_matched_backquote_child_escape(lexer, literal_arithmetic_quotes, backquote->backquote_escape_double_quote))
                    continue;
            }
            else {
                (void)ash_lexer_advance(lexer);
                if (!ash_lexer_at_end(lexer) && (!literal_arithmetic_quotes || strchr("$`\"\\\n", ash_lexer_peek(lexer, 0u)) != NULL))
                    (void)ash_lexer_advance(lexer);
            }
            if (active->commands_enabled) {
                active->word_start = false;
                active->command_start = false;
                if (frame == ASH_MATCH_CASE &&
                    active->case_phase == ASH_MATCH_CASE_SUBJECT) {
                    active->case_subject_seen = true;
                }
            }
            if (active->comments_enabled) {
                active->comment_eligible = false;
            }
            continue;
        }
        if (ch == '#' &&
            active->comments_enabled &&
            active->comment_eligible) {
            ash_lexer_skip_comment(lexer, backquote != NULL ? ASH_COMMENT_BACKQUOTE_NESTED_COMMAND : ASH_COMMENT_COMMAND);
            continue;
        }

        /* A case pattern's ')' closes its clause, not the substitution. */
        if (active->commands_enabled) {
            bool blank = ash_lexer_blank_width(lexer, 0u) != 0u || ch == '\n';
            enum ash_reserved_word keyword = active->word_start && !blank ?
                ash_lexer_matched_reserved_word(lexer) : ASH_RESERVED_NONE;
            if (frame == ASH_MATCH_CASE) {
                if (active->case_phase == ASH_MATCH_CASE_SUBJECT) {
                    if (blank && active->case_subject_seen) {
                        active->case_phase = ASH_MATCH_CASE_IN;
                    }
                    else if (!blank) {
                        active->case_subject_seen = true;
                    }
                }
                else if (active->case_phase == ASH_MATCH_CASE_IN &&
                         keyword == ASH_RESERVED_IN) {
                    (void)ash_lexer_advance_logical(lexer);
                    (void)ash_lexer_advance_logical(lexer);
                    active->case_phase = ASH_MATCH_CASE_PATTERN;
                    active->case_pattern_start = true;
                    active->word_start = true;
                    continue;
                }
                else if (active->case_phase == ASH_MATCH_CASE_PATTERN) {
                    if (keyword == ASH_RESERVED_ESAC &&
                        active->case_pattern_start) {
                        for (size_t i = 0u; i < 4u; i++) {
                            (void)ash_lexer_advance_logical(lexer);
                        }
                        if (!ash_matched_pop(&stack, lexer)) {
                            goto out_of_memory;
                        }
                        continue;
                    }
                    if (ch == ')') {
                        (void)ash_lexer_advance(lexer);
                        active->case_phase = ASH_MATCH_CASE_BODY;
                        active->command_start = true;
                        active->word_start = true;
                        active->comment_eligible = true;
                        continue;
                    }
                    if (ch == '(' && active->case_pattern_start) {
                        (void)ash_lexer_advance(lexer);
                        active->case_pattern_start = false;
                        continue;
                    }
                    if (!blank && ch != '#') {
                        active->case_pattern_start = false;
                    }
                }
                else if (active->case_phase == ASH_MATCH_CASE_BODY) {
                    if (keyword == ASH_RESERVED_ESAC &&
                        active->command_start) {
                        for (size_t i = 0u; i < 4u; i++) {
                            (void)ash_lexer_advance_logical(lexer);
                        }
                        if (!ash_matched_pop(&stack, lexer)) {
                            goto out_of_memory;
                        }
                        continue;
                    }
                    if (ch == ';' &&
                        (ash_lexer_starts_with(lexer, ";;") ||
                         ash_lexer_starts_with(lexer, ";&"))) {
                        const struct ash_operator* operator = ash_lexer_operator(lexer);
                        for (size_t i = 0u; i < operator->length; i++) {
                            (void)ash_lexer_advance_logical(lexer);
                        }
                        active->case_phase = ASH_MATCH_CASE_PATTERN;
                        active->case_pattern_start = true;
                        active->word_start = true;
                        active->comment_eligible = true;
                        continue;
                    }
                }
            }
            bool command_context = frame != ASH_MATCH_CASE ||
                active->case_phase == ASH_MATCH_CASE_BODY;
            if (command_context && active->word_start && !blank) {
                if (active->for_phase == ASH_MATCH_FOR_NAME) {
                    active->for_phase = ASH_MATCH_FOR_AFTER_NAME;
                }
                else if (active->for_phase == ASH_MATCH_FOR_AFTER_NAME && keyword == ASH_RESERVED_IN) {
                    active->for_phase = ASH_MATCH_FOR_WORDLIST;
                }
                else if ((active->for_phase == ASH_MATCH_FOR_AFTER_NAME || active->for_phase == ASH_MATCH_FOR_DO) && keyword == ASH_RESERVED_DO) {
                    active->for_phase = ASH_MATCH_FOR_NONE;
                    active->command_start = true;
                }
                else if (active->for_phase == ASH_MATCH_FOR_NONE && active->command_start && keyword == ASH_RESERVED_FOR) {
                    active->for_phase = ASH_MATCH_FOR_NAME;
                }
            }
            if (command_context && active->command_start &&
                keyword == ASH_RESERVED_CASE) {
                for (size_t i = 0u; i < 4u; i++) {
                    (void)ash_lexer_advance_logical(lexer);
                }
                active->word_start = false;
                active->command_start = false;
                if (ash_matched_stack_push(&stack, ASH_MATCH_CASE) != 0) {
                    goto out_of_memory;
                }
                continue;
            }
            if (blank || strchr(";|&", ch) != NULL) {
                active->word_start = true;
                if (ch == '\n' || strchr(";|&", ch) != NULL) {
                    active->command_start = true;
                }
            }
            else if (active->word_start) {
                active->word_start = false;
                if (!(command_context && active->command_start &&
                      (keyword == ASH_RESERVED_THEN ||
                       keyword == ASH_RESERVED_DO ||
                       keyword == ASH_RESERVED_ELSE ||
                       keyword == ASH_RESERVED_ELIF ||
                       keyword == ASH_RESERVED_IF ||
                       keyword == ASH_RESERVED_WHILE ||
                       keyword == ASH_RESERVED_UNTIL ||
                       keyword == ASH_RESERVED_BANG ||
                       keyword == ASH_RESERVED_LBRACE))) {
                    active->command_start = false;
                }
            }
            if (active->for_phase != ASH_MATCH_FOR_NONE) {
                if ((active->for_phase == ASH_MATCH_FOR_WORDLIST && (ch == '\n' || ch == ';')) || (active->for_phase == ASH_MATCH_FOR_AFTER_NAME && ch == ';')) {
                    active->for_phase = ASH_MATCH_FOR_DO;
                }
                active->command_start = false;
            }
        }

        enum ash_matched_frame_kind nested;
        /* A pattern owns its quote forms. Arithmetic and diagnostic words
         * in expansion-only input do not introduce dollar quotes. */
        bool expansion_only = lexer->word_source != ASH_WORD_SOURCE_COMMAND && active->input_owner == SIZE_MAX;
        bool bash_parameter = frame == ASH_MATCH_PARAMETER && (lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES);
        if ((active->commands_enabled || frame == ASH_MATCH_PARAMETER) && ch == '$' && ash_matched_take_pid(lexer, bash_parameter, backquote != NULL)) {
            active->comment_eligible = false;
            continue;
        }
        bool parameter_double_quotes = active->parameter_mode == ASH_OPERAND_DOUBLE_QUOTED;
        bool dollar_quotes = active->parameter_mode != ASH_OPERAND_EXPANSION_MESSAGE && (!parameter_double_quotes || (bash_parameter && !expansion_only)) && !literal_arithmetic_quotes &&
                             !(expansion_only && active->arithmetic_context);
        if (ch == '$' && ash_lexer_dollar_frame(lexer, dollar_quotes, &nested)) {
            if (ash_lexer_push_matched_frame(lexer, &stack, nested) != 0) {
                goto out_of_memory;
            }
            continue;
        }
        if (!parameter_double_quotes && !active->arithmetic_context && ash_lexer_starts_process_substitution(lexer)) {
            if (ash_lexer_push_matched_frame(
                    lexer,
                    &stack,
                    ASH_MATCH_PROCESS
                ) != 0) {
                goto out_of_memory;
            }
            continue;
        }
        /* Apostrophes shield braces while matching a Bash parameter operand,
         * but are still data when the selected scalar word expands. */
        if (ch == '\'' && (!parameter_double_quotes || bash_parameter) && !literal_arithmetic_quotes) {
            if (ash_lexer_push_matched_frame(
                    lexer,
                    &stack,
                    ASH_MATCH_SINGLE_QUOTE
                ) != 0) {
                goto out_of_memory;
            }
            continue;
        }
        if (ch == '"' && !literal_arithmetic_quotes) {
            if (ash_lexer_push_matched_frame(
                    lexer,
                    &stack,
                    ASH_MATCH_DOUBLE_QUOTE
                ) != 0) {
                goto out_of_memory;
            }
            continue;
        }
        if (ch == '`') {
            if (ash_lexer_push_matched_frame(
                    lexer,
                    &stack,
                    ASH_MATCH_BACKQUOTE
                ) != 0) {
                goto out_of_memory;
            }
            continue;
        }

        bool root_closing = stack.count == 1u;
        if (frame == ASH_MATCH_PARAMETER && ch == '}') {
            if (root_closing) {
                body_end = lexer->offset;
            }
            (void)ash_lexer_advance(lexer);
            if (!ash_matched_pop(&stack, lexer)) {
                goto out_of_memory;
            }
            continue;
        }
        if (frame == ASH_MATCH_ARITHMETIC &&
            ash_lexer_starts_with(lexer, "))")) {
            if (root_closing) {
                body_end = lexer->offset;
            }
            (void)ash_lexer_advance_logical(lexer);
            (void)ash_lexer_advance_logical(lexer);
            if (!ash_matched_pop(&stack, lexer)) {
                goto out_of_memory;
            }
            continue;
        }
        if ((frame == ASH_MATCH_COMMAND ||
             frame == ASH_MATCH_PROCESS ||
             frame == ASH_MATCH_PAREN) &&
            ch == ')') {
            if (active->documents != NULL) {
                ash_lexer_fail(lexer, ASH_LEXER_ERROR, ash_lexer_current_location(lexer), "here-document requires newline before substitution close");
                goto scanner_error;
            }
            if (root_closing) {
                body_end = lexer->offset;
            }
            (void)ash_lexer_advance(lexer);
            if (!ash_matched_pop(&stack, lexer)) {
                goto out_of_memory;
            }
            if (frame == ASH_MATCH_PAREN && stack.count != 0u &&
                active->commands_enabled) {
                struct ash_matched_frame* parent = &stack.frames[stack.count - 1u];
                parent->word_start = true;
                parent->command_start = true;
            }
            continue;
        }
        if ((frame == ASH_MATCH_COMMAND ||
             frame == ASH_MATCH_ARITHMETIC ||
             frame == ASH_MATCH_PROCESS ||
             frame == ASH_MATCH_PAREN) &&
            ch == '(') {
            if (ash_lexer_push_matched_frame(
                    lexer,
                    &stack,
                    ASH_MATCH_PAREN
                ) != 0) {
                goto out_of_memory;
            }
            continue;
        }
        if (active->comments_enabled) {
            active->comment_eligible =
                ash_matched_comment_separator(lexer, 0u);
        }
        size_t blank_width = active->comments_enabled || active->commands_enabled ? ash_lexer_blank_width(lexer, 0u) : 0u;
        if (blank_width > 1u) {
            ash_lexer_advance_logical_count(lexer, blank_width);
        }
        else {
            (void)ash_lexer_advance(lexer);
        }
    }

    if (stack.count != 0u) {
        /* Only name the brace when the outer parameter itself is waiting.
         * At EOF inside a nested construct its closing token may differ. */
        const char* error =
            root == ASH_MATCH_PARAMETER && stack.count == 1u && (lexer->options.flags & ASH_LEXER_BASH_MATCHED_EOF) ? "unexpected EOF while looking for matching `}'" : ash_matched_error(root);
        ash_matched_stack_destroy(&stack);
        return ash_lexer_fail(lexer, ASH_LEXER_INCOMPLETE, location, error);
    }
    ash_matched_stack_destroy(&stack);
    /* A lookahead needs only the closing boundary, not an owned part. */
    if (word != NULL && ash_word_append_matched_span(word, quote, root, location, lexer, start, body_start, body_end) != 0) {
        return ash_lexer_fail(
            lexer,
            ASH_LEXER_ERROR,
            location,
            "out of memory"
        );
    }
    if (word != NULL && (root == ASH_MATCH_BACKQUOTE || root == ASH_MATCH_PARAMETER))
        word->parts[word->count - 1u].backquote_escape_double_quote = backquote_escape_double_quote;
    return ASH_LEXER_TOKEN;

out_of_memory:
    ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
scanner_error:
    ash_matched_stack_destroy(&stack);
    return scanner_result;
}

static bool ash_single_parameter_byte(char ch) {
    return (ch >= '0' && ch <= '9') || (ch != '\0' && strchr("@*#?-$!", ch) != NULL);
}

/* Probe on a local cursor: a quote may belong to the following part. */
static char ash_lexer_operand_parameter_byte(const struct ash_lexer* lexer, size_t* position, bool* quoted) {
    char ch = ash_lexer_peek_logical_at(lexer, position);
    while (ch == '"') {
        *quoted = !*quoted;
        ++*position;
        ch = ash_lexer_peek_logical_at(lexer, position);
    }
    if (*quoted && ch == '\\' && *position + 1u < lexer->length) {
        ch = lexer->input[++*position];
        if (ch == '$')
            return '\0';
    }
    return ch;
}

static bool ash_lexer_bridge_operand_parameter(struct ash_lexer* lexer, bool* inner_quote, bool first) {
    size_t position = lexer->offset;
    bool quoted = *inner_quote;
    char ch = ash_lexer_operand_parameter_byte(lexer, &position, &quoted);
    if (!(first ? ash_is_name_start((unsigned char)ch) || ash_single_parameter_byte(ch) : ash_is_name_char((unsigned char)ch)))
        return false;
    ash_lexer_advance_count(lexer, position - lexer->offset);
    *inner_quote = quoted;
    return true;
}

static bool ash_quoted_operand_escapes(bool inner_quote, char next) {
    return inner_quote || (next != '\0' && strchr("$`\"\\}", next) != NULL);
}

/* Inside an exposed single quote, a physical substitution is literal, but
 * its spelling survives the enclosing quote removal, including its quotes. */
static enum ash_lexer_result ash_lexer_document_raw_end(struct ash_lexer* lexer, enum ash_quote_kind quote, enum ash_matched_frame_kind nested, size_t* end) {
    struct ash_lexer span = *lexer;
    enum ash_lexer_result result = ash_lexer_scan_matched(&span, NULL, quote, nested, false);
    if (result != ASH_LEXER_TOKEN || span.position_overflow) {
        *lexer = span;
        return span.position_overflow ? ASH_LEXER_ERROR : result;
    }
    *end = span.offset;
    return ASH_LEXER_TOKEN;
}

/* Probe a copy of the cursor. A nonzero joined_end publishes the match;
 * END means the bounded operand ended before the exposed reference did. */
static enum ash_lexer_result ash_lexer_probe_braced_reference(struct ash_lexer* lexer, bool quoted, size_t* joined_end, struct ash_operand_quotes* quotes) {
    size_t position = lexer->offset;
    if (ash_lexer_operand_parameter_byte(lexer, &position, &quoted) != '{')
        return ASH_LEXER_TOKEN;
    position++;
    char ch = ash_lexer_operand_parameter_byte(lexer, &position, &quoted);
    if (ch == '#') {
        size_t next_position = position + 1u;
        bool next_quote = quoted;
        char next = ash_lexer_operand_parameter_byte(lexer, &next_position, &next_quote);
        size_t lookahead = next_position + (next != '\0');
        bool lookahead_quote = next_quote;
        if (next != '}' && !ash_count_parameter_has_operator(next, ash_lexer_operand_parameter_byte(lexer, &lookahead, &lookahead_quote))) {
            position = next_position;
            quoted = next_quote;
            ch = next;
        }
    }
    if (ash_is_name_char((unsigned char)ch)) {
        do {
            position++;
            ch = ash_lexer_operand_parameter_byte(lexer, &position, &quoted);
        } while (ash_is_name_char((unsigned char)ch));
    }
    else if (ash_single_parameter_byte(ch)) {
        position++;
        ch = ash_lexer_operand_parameter_byte(lexer, &position, &quoted);
    }
    bool colon = ch == ':';
    if (colon) {
        position++;
        ch = ash_lexer_operand_parameter_byte(lexer, &position, &quoted);
    }
    if (ch == '\0' && position != lexer->length)
        return ASH_LEXER_TOKEN;
    size_t prefix_end = position + (ch != '\0');
    if (!colon && (ch == '#' || ch == '%')) {
        size_t next = prefix_end;
        bool next_quote = quoted;
        if (ash_lexer_operand_parameter_byte(lexer, &next, &next_quote) == ch) {
            prefix_end = next + 1u;
            quoted = next_quote;
        }
    }
    bool operand_start_quote = quoted;
    bool escaped_brace = false;
    if (ch != '\0' && strchr(colon ? "-+=?" : "-+=?#%", ch) != NULL) {
        enum ash_quote_kind operand_quote = ch == '#' || ch == '%' || ch == '?' ? ASH_QUOTE_NONE : ASH_QUOTE_DOUBLE;
        ash_lexer_advance_count(lexer, prefix_end - lexer->offset);
        /* The enclosing word removes quotes before the exposed reference is
         * matched. Its quote state is independent of delimiters in that
         * reference; neither should quote the eventual scalar expansion. */
        enum ash_quote_kind delimiter_quote = ASH_QUOTE_NONE;
        size_t raw_end = 0u;
        for (;;) {
            ash_lexer_skip_line_continuations(lexer);
            ch = ash_lexer_peek(lexer, 0u);
            if (ch == '\0')
                break;
            bool raw = lexer->offset < raw_end;
            enum ash_matched_frame_kind nested = ASH_MATCH_BACKQUOTE;
            if ((ch == '$' && ash_lexer_dollar_frame(lexer, false, &nested)) || ch == '`') {
                if (delimiter_quote != ASH_QUOTE_SINGLE) {
                    enum ash_lexer_result result = ash_lexer_scan_matched(lexer, NULL, operand_quote, nested, false);
                    if (result != ASH_LEXER_TOKEN)
                        return result;
                    continue;
                }
                if (!raw) {
                    enum ash_lexer_result result = ash_lexer_document_raw_end(lexer, operand_quote, nested, &raw_end);
                    if (result != ASH_LEXER_TOKEN)
                        return result;
                }
            }
            else if (ch == '\'') {
                if (delimiter_quote != ASH_QUOTE_DOUBLE)
                    delimiter_quote = delimiter_quote == ASH_QUOTE_NONE ? ASH_QUOTE_SINGLE : ASH_QUOTE_NONE;
            }
            else if (ch == '"') {
                if (!raw)
                    quoted = !quoted;
                else if (delimiter_quote != ASH_QUOTE_SINGLE)
                    delimiter_quote = delimiter_quote == ASH_QUOTE_NONE ? ASH_QUOTE_DOUBLE : ASH_QUOTE_NONE;
            }
            else if (ch == '\\') {
                char next = ash_lexer_peek(lexer, 1u);
                if (!raw && next == '}' && quoted && delimiter_quote == ASH_QUOTE_NONE) {
                    /* Removing this escape exposes the closing delimiter. */
                    (void)ash_lexer_advance(lexer);
                    escaped_brace = true;
                    continue;
                }
                if (next == '\0')
                    break;
                if (next == '\'') {
                    if (delimiter_quote == ASH_QUOTE_SINGLE)
                        delimiter_quote = ASH_QUOTE_NONE;
                    else if (!raw && quoted && delimiter_quote == ASH_QUOTE_NONE)
                        delimiter_quote = ASH_QUOTE_SINGLE;
                    (void)ash_lexer_advance(lexer);
                }
                else if (raw ? delimiter_quote != ASH_QUOTE_SINGLE : operand_quote == ASH_QUOTE_NONE || ash_quoted_operand_escapes(quoted, next))
                    (void)ash_lexer_advance(lexer);
            }
            else if (delimiter_quote == ASH_QUOTE_NONE && strchr("}({", ch) != NULL) {
                break;
            }
            (void)ash_lexer_advance(lexer);
        }
        position = lexer->offset;
    }
    else if (colon && ch != '\0')
        return ASH_LEXER_TOKEN;
    if (ch == '}' || position == lexer->length) {
        ash_lexer_advance_count(lexer, position + (ch == '}') - lexer->offset);
        *quotes = (struct ash_operand_quotes){.start = operand_start_quote, .end = quoted, .escaped_brace = escaped_brace};
        *joined_end = prefix_end;
        return ch == '}' ? ASH_LEXER_TOKEN : ASH_LEXER_END;
    }
    return ASH_LEXER_TOKEN;
}

static enum ash_lexer_result ash_lexer_scan_dollar(struct ash_lexer* lexer, struct ash_word* word, enum ash_quote_kind quote, bool backquote_escape_double_quote, bool* operand_inner_quote) {
    if (ash_lexer_starts_with(lexer, "${")) {
        return ash_lexer_scan_matched(lexer, word, quote, ASH_MATCH_PARAMETER, backquote_escape_double_quote);
    }
    if (ash_lexer_starts_with(lexer, "$((")) {
        return ash_lexer_scan_matched(lexer, word, quote, ASH_MATCH_ARITHMETIC, false);
    }
    if (ash_lexer_starts_with(lexer, "$(")) {
        return ash_lexer_scan_matched(lexer, word, quote, ASH_MATCH_COMMAND, false);
    }

    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    size_t start = lexer->offset;
    (void)ash_lexer_advance_logical(lexer);
    char ch = ash_lexer_peek_logical(lexer, 0u);
    /* Once physical locale quotes are resolved, inner quote removal can
     * expose the first byte of a reference as well as its tail. */
    bool expansion_bridge = operand_inner_quote != NULL && (ch == '"' || ch == '\\');
    size_t joined_end = 0u;
    struct ash_operand_quotes operand_quotes = {0};
    if (expansion_bridge && ash_lexer_bridge_operand_parameter(lexer, operand_inner_quote, true)) {
        joined_end = lexer->offset;
        ch = ash_lexer_peek_logical(lexer, 0u);
    }
    bool named = ash_is_name_start((unsigned char)ch);
    if (!named && !ash_single_parameter_byte(ch)) {
        if (expansion_bridge) {
            struct ash_lexer probe = *lexer;
            enum ash_lexer_result result = ash_lexer_probe_braced_reference(&probe, *operand_inner_quote, &joined_end, &operand_quotes);
            if ((result != ASH_LEXER_TOKEN && result != ASH_LEXER_END) || probe.position_overflow) {
                *lexer = probe;
                return probe.position_overflow ? ASH_LEXER_ERROR : result;
            }
            if (joined_end != 0u) {
                *lexer = probe;
                *operand_inner_quote = operand_quotes.end;
                if (result == ASH_LEXER_END) {
                    return ash_word_append_span(word, ASH_WORD_UNCLOSED_PARAMETER, quote, location, lexer->input + start, lexer->offset - start) == 0
                               ? ASH_LEXER_TOKEN
                               : ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
                }
            }
        }
        if (joined_end == 0u)
            return ash_word_append_span(word, ASH_WORD_TEXT, quote, location, "$", 1u) == 0 ? ASH_LEXER_TOKEN : ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    else if (named) {
        for (;;) {
            do {
                (void)ash_lexer_advance_logical(lexer);
                ch = ash_lexer_peek_logical(lexer, 0u);
            } while (ash_is_name_char((unsigned char)ch));
            if (operand_inner_quote == NULL || (ch != '"' && ch != '\\') || !ash_lexer_bridge_operand_parameter(lexer, operand_inner_quote, false))
                break;
            joined_end = lexer->offset;
        }
    }
    else {
        (void)ash_lexer_advance_logical(lexer);
    }
    if (ash_word_append_parameter_span(word, quote, location, lexer->input + start, lexer->offset - start, joined_end != 0u ? joined_end - start : 0u, operand_quotes.escaped_brace) != 0) {
        return ash_lexer_fail(
            lexer,
            ASH_LEXER_ERROR,
            location,
            "out of memory"
        );
    }
    if (expansion_bridge && joined_end != 0u) {
        struct ash_word_part* part = &word->parts[word->count - 1u];
        part->word_source = lexer->word_source;
        part->here_document_strip_tabs = lexer->here_document_strip_tabs;
        part->operand_quotes = operand_quotes;
    }
    return ASH_LEXER_TOKEN;
}

static enum ash_lexer_result ash_lexer_scan_single_quote(
    struct ash_lexer* lexer,
    struct ash_word* word
) {
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    size_t raw_start = lexer->offset;
    (void)ash_lexer_advance(lexer);
    size_t start = lexer->offset;
    while (!ash_lexer_at_end(lexer) && ash_lexer_peek(lexer, 0u) != '\'') {
        (void)ash_lexer_advance(lexer);
    }
    if (ash_lexer_at_end(lexer)) {
        return ash_lexer_fail(lexer, ASH_LEXER_INCOMPLETE, location, "unterminated single quote");
    }

    size_t length = lexer->offset - start;
    if ((lexer->word_source == ASH_WORD_SOURCE_DOCUMENT ? ash_word_add_part : ash_word_append_span)(word, ASH_WORD_TEXT, ASH_QUOTE_SINGLE, location, lexer->input + start, length) != 0) {
        return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    (void)ash_lexer_advance(lexer);
    if (ash_word_fold_here_document_span(word, lexer, raw_start) != 0) {
        return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    return ASH_LEXER_TOKEN;
}

static enum ash_lexer_result ash_lexer_scan_dollar_single_quote(
    struct ash_lexer* lexer,
    struct ash_word* word
) {
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    size_t raw_start = lexer->offset;
    (void)ash_lexer_advance_logical(lexer);
    (void)ash_lexer_advance_logical(lexer);
    size_t start = lexer->offset;
    while (!ash_lexer_at_end(lexer)) {
        char ch = ash_lexer_peek(lexer, 0u);
        if (ch == '\'') {
            size_t length = lexer->offset - start;
            if (ash_word_add_part(word, ASH_WORD_TEXT, ASH_QUOTE_DOLLAR_SINGLE, location, lexer->input + start, length) != 0) {
                return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
            }
            (void)ash_lexer_advance(lexer);
            if (ash_word_fold_here_document_span(word, lexer, raw_start) != 0) {
                return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
            }
            return ASH_LEXER_TOKEN;
        }
        if (ch == '\\' && ash_lexer_peek(lexer, 1u) != '\0') {
            ash_lexer_advance_count(lexer, 2u);
        }
        else {
            (void)ash_lexer_advance(lexer);
        }
    }

    return ash_lexer_fail(
        lexer,
        ASH_LEXER_INCOMPLETE,
        location,
        "unterminated dollar-single quote"
    );
}

static const struct ash_operator* ash_lexer_word_operator(const struct ash_lexer* lexer) {
    if (lexer->operand_mode == ASH_LEX_REGEX_RHS) {
        char ch = ash_lexer_peek_logical(lexer, 0u);
        if (ch == '(' || ch == '|')
            return NULL;
    }
    else if (ash_lexer_starts_process_substitution(lexer))
        return NULL;
    return ash_lexer_operator(lexer);
}

static bool ash_lexer_word_boundary(const struct ash_lexer* lexer) {
    char ch = ash_lexer_peek_logical(lexer, 0u);
    if (ch == '\0' || ash_lexer_blank_width(lexer, 0u) != 0u) {
        return true;
    }
    return ash_lexer_word_operator(lexer) != NULL;
}

static bool ash_lexer_text_boundary(
    const struct ash_lexer* lexer,
    enum ash_quote_kind quote
) {
    if (ash_is_line_continuation_at(
            lexer->input,
            lexer->length,
            lexer->offset
        )) {
        return true;
    }

    char ch = ash_lexer_peek(lexer, 0u);
    if (quote == ASH_QUOTE_NONE) {
        return (lexer->operand_mode == ASH_LEX_REGEX_RHS && ch == '(') ||
            (lexer->operand_mode != ASH_LEX_REGEX_RHS &&
                (ash_lexer_starts_extglob(lexer) || ash_lexer_starts_process_substitution(lexer))) ||
            ash_lexer_word_boundary(lexer) ||
            ch == '\\' || ch == '\'' || ch == '"' ||
            ch == '$' || ch == '`';
    }

    assert(quote == ASH_QUOTE_DOUBLE || quote == ASH_QUOTE_LOCALE);
    if (ash_lexer_at_end(lexer) ||
        ch == '"' || ch == '$' || ch == '`') {
        return true;
    }
    char next = ash_lexer_peek(lexer, 1u);
    return ch == '\\' && next != '\0' &&
        strchr("$`\"\\", next) != NULL;
}

static enum ash_lexer_result ash_lexer_scan_text(
    struct ash_lexer* lexer,
    struct ash_word* word,
    enum ash_quote_kind quote
) {
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    if (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT && lexer->here_document_strip_tabs) {
        size_t start = lexer->offset;
        while (!ash_lexer_text_boundary(lexer, quote)) {
            (void)ash_lexer_advance(lexer);
        }
        if (ash_word_add_part(word, ASH_WORD_TEXT, quote, location, lexer->input + start, lexer->offset - start) != 0 || ash_word_fold_here_document_span(word, lexer, start) != 0) {
            return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
        }
        return ASH_LEXER_TOKEN;
    }
    bool produced = false;
    while (true) {
        size_t start = lexer->offset;
        while (!ash_lexer_text_boundary(lexer, quote)) {
            (void)ash_lexer_advance(lexer);
        }

        size_t length = lexer->offset - start;
        if (length != 0u) {
            int result = produced ?
                ash_word_extend_span(
                    word,
                    ASH_WORD_TEXT,
                    quote,
                    lexer->input + start,
                    length
                ) :
                ash_word_append_span(
                    word,
                    ASH_WORD_TEXT,
                    quote,
                    location,
                    lexer->input + start,
                    length
                );
            if (result != 0) {
                return ash_lexer_fail(
                    lexer,
                    ASH_LEXER_ERROR,
                    location,
                    "out of memory"
                );
            }
            produced = true;
        }
        if (!ash_is_line_continuation_at(
                lexer->input,
                lexer->length,
                lexer->offset
            )) {
            return ASH_LEXER_TOKEN;
        }
        ash_lexer_skip_line_continuations(lexer);
    }
}

static enum ash_lexer_result ash_lexer_scan_double_quote(struct ash_lexer* lexer, struct ash_word* word, enum ash_quote_kind quote, bool delimited, bool here_document) {
    assert(quote == ASH_QUOTE_NONE || quote == ASH_QUOTE_DOUBLE || quote == ASH_QUOTE_LOCALE);
    assert(quote != ASH_QUOTE_NONE || (!delimited && !here_document));
    enum ash_quote_kind literal_quote = quote == ASH_QUOTE_NONE ? ASH_QUOTE_DOUBLE : quote;
    bool arithmetic_quotes = !delimited && !here_document && quote == ASH_QUOTE_DOUBLE && (lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES);
    bool inner_quote = false;
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    if (delimited) {
        if (quote == ASH_QUOTE_LOCALE) {
            (void)ash_lexer_advance_logical(lexer);
        }
        (void)ash_lexer_advance_logical(lexer);
    }
    size_t first_part = word->count;
    bool contains_at = false;
    bool produced_part = false;

    while (!ash_lexer_at_end(lexer)) {
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_at_end(lexer)) {
            break;
        }
        char ch = ash_lexer_peek(lexer, 0u);
        if (ch == '"' && delimited) {
            if (!produced_part && ash_word_append_span(
                    word,
                    ASH_WORD_TEXT,
                    quote,
                    location,
                    "",
                    0u
                ) != 0) {
                return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
            }
            if (contains_at && word->count - first_part > 1u) {
                for (size_t i = first_part; i < word->count; i++)
                    word->parts[i].shares_quoted_at = true;
            }
            (void)ash_lexer_advance(lexer);
            return ASH_LEXER_TOKEN;
        }
        if (ch == '"') {
            if (arithmetic_quotes) {
                inner_quote = !inner_quote;
                (void)ash_lexer_advance(lexer);
                continue;
            }
            if (ash_word_append_span(word, ASH_WORD_TEXT, literal_quote, ash_lexer_current_location(lexer), &ch, 1u) != 0) {
                return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
            }
            (void)ash_lexer_advance(lexer);
            produced_part = true;
            continue;
        }
        if (ch == '\\') {
            struct ash_source_location escaped_location = ash_lexer_current_location(lexer);
            char next = ash_lexer_peek(lexer, 1u);
            if (here_document && next == '"') {
                if (ash_word_append_span(word, ASH_WORD_TEXT, quote, escaped_location, &ch, 1u) != 0) {
                    return ash_lexer_fail(lexer, ASH_LEXER_ERROR, escaped_location, "out of memory");
                }
                (void)ash_lexer_advance(lexer);
                produced_part = true;
                continue;
            }
            if (next == '$' || next == '`' || (next == '"' && !here_document) || next == '\\') {
                ash_lexer_advance_count(lexer, 2u);
                if (ash_word_append_span(word, ASH_WORD_TEXT, ASH_QUOTE_BACKSLASH, escaped_location, &next, 1u) != 0) {
                    return ash_lexer_fail(lexer, ASH_LEXER_ERROR, escaped_location, "out of memory");
                }
                produced_part = true;
                continue;
            }
        }
        if (ch == '$') {
            /* A locale quote in parsed arithmetic uses the untranslated
             * double-quoted spelling. Let the normal quote path read it. */
            if (arithmetic_quotes && !inner_quote && lexer->word_source == ASH_WORD_SOURCE_COMMAND && ash_lexer_peek_logical(lexer, 1u) == '"') {
                (void)ash_lexer_advance(lexer);
                continue;
            }
            enum ash_quote_kind parameter_quote = here_document ? ASH_QUOTE_NONE : quote;
            if ((here_document || quote == ASH_QUOTE_NONE) && (lexer->options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES) && ash_lexer_starts_with(lexer, "${"))
                parameter_quote = ASH_QUOTE_DOUBLE;
            enum ash_lexer_result result = ash_lexer_scan_dollar(lexer, word, parameter_quote, delimited, NULL);
            if (result != ASH_LEXER_TOKEN) {
                return result;
            }
            contains_at |= delimited && ash_word_part_is_parameter(&word->parts[word->count - 1u], '@');
            produced_part = true;
            continue;
        }
        if (ch == '`') {
            enum ash_lexer_result result = ash_lexer_scan_matched(lexer, word, quote, ASH_MATCH_BACKQUOTE, delimited || here_document || inner_quote);
            if (result != ASH_LEXER_TOKEN) {
                return result;
            }
            produced_part = true;
            continue;
        }

        enum ash_lexer_result result = ash_lexer_scan_text(lexer, word, literal_quote);
        if (result != ASH_LEXER_TOKEN) {
            return result;
        }
        produced_part = true;
    }

    if (!delimited) {
        return ASH_LEXER_TOKEN;
    }
    return ash_lexer_fail(
        lexer,
        ASH_LEXER_INCOMPLETE,
        location,
        "unterminated double quote"
    );
}

static enum ash_lexer_result ash_lexer_scan_expansion_string_active(struct ash_lexer* lexer, struct ash_word* word, enum ash_quote_kind quote) {
    enum ash_word_source saved = lexer->word_source;
    if (quote == ASH_QUOTE_NONE)
        lexer->word_source = ASH_WORD_SOURCE_STRING;
    enum ash_lexer_result result = ash_lexer_scan_double_quote(lexer, word, quote, false, false);
    lexer->word_source = saved;
    return lexer->position_overflow ? ash_lexer_fail(lexer, ASH_LEXER_ERROR, lexer->error_location, "source position overflow") : result;
}

static enum ash_lexer_result ash_lexer_scan_here_document_active(struct ash_lexer* lexer, struct ash_word* word, bool strip_tabs) {
    enum ash_word_source saved = lexer->word_source;
    bool saved_strip = lexer->here_document_strip_tabs;
    struct ash_here_document_read_state saved_read = lexer->here_document_read;
    lexer->word_source = ASH_WORD_SOURCE_DOCUMENT;
    lexer->here_document_strip_tabs = strip_tabs;
    lexer->here_document_read = (struct ash_here_document_read_state){.line_start = true};
    enum ash_lexer_result result = ash_lexer_scan_double_quote(lexer, word, ASH_QUOTE_DOUBLE, false, true);
    lexer->word_source = saved;
    lexer->here_document_strip_tabs = saved_strip;
    lexer->here_document_read = saved_read;
    if (result == ASH_LEXER_TOKEN && !lexer->position_overflow) {
        for (size_t i = 0u; i < word->count; i++) {
            const struct ash_word_part* part = &word->parts[i];
            if (ash_word_part_is_expansion(part) && memchr(part->text, '\0', part->length) != NULL) {
                return ash_lexer_fail(lexer, ASH_LEXER_ERROR, part->location, "NUL byte in expansion");
            }
        }
    }
    return lexer->position_overflow ? ash_lexer_fail(lexer, ASH_LEXER_ERROR, lexer->error_location, "source position overflow") : result;
}

static enum ash_lexer_result ash_lexer_scan_backslash(
    struct ash_lexer* lexer,
    struct ash_word* word
) {
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    (void)ash_lexer_advance(lexer);
    if (ash_lexer_at_end(lexer)) {
        const char backslash = '\\';
        return ash_word_append_span(
            word,
            ASH_WORD_TEXT,
            ASH_QUOTE_NONE,
            location,
            &backslash,
            1u
        ) == 0 ? ASH_LEXER_TOKEN :
            ash_lexer_fail(
                lexer,
                ASH_LEXER_ERROR,
                location,
                "out of memory"
            );
    }

    char escaped = ash_lexer_advance(lexer);
    return ash_word_append_span(
        word,
        ASH_WORD_TEXT,
        ASH_QUOTE_BACKSLASH,
        location,
        &escaped,
        1u
    ) == 0 ? ASH_LEXER_TOKEN :
        ash_lexer_fail(
            lexer,
            ASH_LEXER_ERROR,
            location,
            "out of memory"
        );
}

static bool ash_document_operand_text_boundary(const struct ash_lexer* lexer, bool inner_quote, bool raw) {
    char ch = ash_lexer_peek(lexer, 0u);
    if (raw && ch == '"')
        return true;
    if (ch == '\\') {
        char next = ash_lexer_peek(lexer, 1u);
        return raw || !inner_quote || next == '\0' || ash_quoted_operand_escapes(false, next);
    }
    return ash_lexer_at_end(lexer) || (ch != '\0' && strchr("'$`", ch) != NULL);
}

/* Keep a logical operand literal together across physical quote removal.
 * Only an exposed single-quoted span protects its bytes from expansion. */
static enum ash_lexer_result ash_lexer_scan_document_operand_text(struct ash_lexer* lexer, struct ash_word* word, bool* inner_quote, size_t* raw_end, bool single) {
    struct ash_source_location location = ash_lexer_current_location(lexer);
    size_t start = lexer->offset;
    size_t parts = word->count;
    enum ash_quote_kind quote = single ? ASH_QUOTE_SINGLE : ASH_QUOTE_NONE;
    if (single) {
        (void)ash_lexer_advance(lexer);
        if (ash_word_add_part(word, ASH_WORD_TEXT, quote, location, NULL, 0u) != 0)
            return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    for (;;) {
        ash_lexer_skip_line_continuations(lexer);
        char ch = ash_lexer_peek(lexer, 0u);
        bool raw = lexer->offset < *raw_end;
        if (single) {
            if (ch == '\'') {
                (void)ash_lexer_advance(lexer);
                break;
            }
            if (ash_lexer_at_end(lexer))
                return ash_lexer_fail(lexer, ASH_LEXER_INCOMPLETE, location, "unterminated single quote");
            enum ash_matched_frame_kind nested = ASH_MATCH_BACKQUOTE;
            if (!raw && ((ch == '$' && ash_lexer_dollar_frame(lexer, false, &nested)) || ch == '`')) {
                enum ash_lexer_result result = ash_lexer_document_raw_end(lexer, ASH_QUOTE_NONE, nested, raw_end);
                if (result != ASH_LEXER_TOKEN)
                    return result;
                raw = true;
            }
        }
        else if (ash_document_operand_text_boundary(lexer, *inner_quote, raw))
            break;
        if (!raw && ch == '"') {
            *inner_quote = !*inner_quote;
            (void)ash_lexer_advance(lexer);
            continue;
        }
        size_t run = lexer->offset;
        if (!raw && ch == '\\') {
            char next = ash_lexer_peek(lexer, 1u);
            (void)ash_lexer_advance(lexer);
            if (!single || (*inner_quote && next != '\0' && strchr("$`\"\\", next) == NULL))
                continue;
            /* A surviving backslash is data inside single quotes. A physical
             * escaped double quote does not toggle the enclosing word. */
            if (next != '\0' && next != '\'')
                (void)ash_lexer_advance(lexer);
        }
        else {
            do {
                ch = ash_lexer_advance(lexer);
                /* Let the document reader handle tabs at the next line start. */
                if (ch == '\n' || (raw && lexer->offset == *raw_end))
                    break;
                ch = ash_lexer_peek(lexer, 0u);
            } while (!ash_lexer_at_end(lexer) && (ch == '\0' || strchr("\\\"'$`", ch) == NULL));
        }
        size_t length = lexer->offset - run;
        int added =
            parts == word->count ? ash_word_add_part(word, ASH_WORD_TEXT, quote, location, lexer->input + run, length) : ash_word_extend_span(word, ASH_WORD_TEXT, quote, lexer->input + run, length);
        if (added != 0)
            return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    if (word->count != parts) {
        struct ash_word_part* part = &word->parts[parts];
        size_t physical = lexer->offset - start;
        if (physical != part->length && ash_word_save_raw_span(part, lexer->input + start, physical) != 0)
            return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    return ASH_LEXER_TOKEN;
}

static enum ash_lexer_result ash_lexer_scan_parameter_operand_parts(struct ash_lexer* lexer,
                                                                    struct ash_word* word,
                                                                    enum ash_operand_quote_mode mode,
                                                                    const struct ash_operand_quotes* quotes,
                                                                    const unsigned char* ansi_starts) {
    bool document_unquoted = mode == ASH_OPERAND_BASH_DOCUMENT_UNQUOTED;
    bool double_quoted = mode != ASH_OPERAND_UNQUOTED && mode != ASH_OPERAND_EXPANSION_MESSAGE && !document_unquoted;
    bool backquote_escape_double_quote = mode == ASH_OPERAND_DOUBLE_QUOTED_BACKQUOTES;
    bool matched_scalar = mode == ASH_OPERAND_BASH_MATCHED_SCALAR;
    bool bash_quotes = mode == ASH_OPERAND_BASH_DOUBLE_QUOTED || matched_scalar || document_unquoted;
    bool dollar_quotes = !double_quoted && !document_unquoted && mode != ASH_OPERAND_EXPANSION_MESSAGE;
    bool inner_quote = bash_quotes && quotes != NULL && quotes->start;
    size_t raw_end = 0u;
    while (!ash_lexer_at_end(lexer)) {
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_at_end(lexer)) {
            break;
        }
        char ch = ash_lexer_peek(lexer, 0u);
        enum ash_lexer_result result;
        if (document_unquoted && (ch == '\'' || !ash_document_operand_text_boundary(lexer, inner_quote, lexer->offset < raw_end))) {
            result = ash_lexer_scan_document_operand_text(lexer, word, &inner_quote, &raw_end, ch == '\'');
        }
        else if (double_quoted && ch == '"') {
            if (!bash_quotes) {
                return ash_lexer_fail(lexer, ASH_LEXER_ERROR, ash_lexer_current_location(lexer), "unescaped double quote in quoted parameter operand");
            }
            inner_quote = !inner_quote;
            (void)ash_lexer_advance(lexer);
            continue;
        }
        else if (ch == '\\' && (!double_quoted || ash_quoted_operand_escapes(inner_quote, ash_lexer_peek(lexer, 1u)))) {
            result = ash_lexer_scan_backslash(lexer, word);
        }
        else if (ch == '\'' && !double_quoted) {
            result = ash_lexer_scan_single_quote(lexer, word);
        }
        else if (ch == '"' && !double_quoted) {
            result = ash_lexer_scan_double_quote(lexer, word, ASH_QUOTE_DOUBLE, true, false);
        }
        else if (ch == '$' && (dollar_quotes || (ansi_starts != NULL && ansi_starts[ash_lexer_current_location(lexer).offset - word->location.offset])) && ash_lexer_starts_with(lexer, "$'")) {
            result = ash_lexer_scan_dollar_single_quote(lexer, word);
        }
        else if (ch == '$' && dollar_quotes && ash_lexer_starts_with(lexer, "$\"")) {
            result = ash_lexer_scan_double_quote(lexer, word, ASH_QUOTE_LOCALE, true, false);
        }
        else if (ch == '$') {
            result =
                ash_lexer_scan_dollar(lexer, word, double_quoted ? ASH_QUOTE_DOUBLE : ASH_QUOTE_NONE, backquote_escape_double_quote, bash_quotes && lexer->offset >= raw_end ? &inner_quote : NULL);
        }
        else if (ch == '`') {
            result = ash_lexer_scan_matched(lexer, word, double_quoted ? ASH_QUOTE_DOUBLE : ASH_QUOTE_NONE, ASH_MATCH_BACKQUOTE, backquote_escape_double_quote);
        }
        else {
            struct ash_source_location location = ash_lexer_current_location(lexer);
            size_t start = lexer->offset;
            do {
                (void)ash_lexer_advance(lexer);
                /* Here-document spans own their raw spelling. Keep a logical
                 * literal together so a continuation cannot split a tilde prefix. */
                if (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT && ash_is_line_continuation_at(lexer->input, lexer->length, lexer->offset)) {
                    ash_lexer_skip_line_continuations(lexer);
                }
            } while (!ash_lexer_at_end(lexer) && strchr(double_quoted ? "\\\"$`" : "\\'\"$`", ash_lexer_peek(lexer, 0u)) == NULL);
            result = (lexer->word_source == ASH_WORD_SOURCE_DOCUMENT ? ash_word_add_part : ash_word_append_span)(word, ASH_WORD_TEXT, double_quoted ? ASH_QUOTE_DOUBLE : ASH_QUOTE_NONE, location,
                                                                                                                 lexer->input + start, lexer->offset - start) == 0
                         ? ASH_LEXER_TOKEN
                         : ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
            if (result == ASH_LEXER_TOKEN && ash_word_fold_here_document_span(word, lexer, start) != 0) {
                result = ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
            }
        }
        if (result != ASH_LEXER_TOKEN) {
            return result;
        }
    }
    /* A double quote protected by apostrophes during delimiter matching
     * still participates in quote removal, even without a second one. */
    if (!matched_scalar && inner_quote != (bash_quotes && quotes != NULL && quotes->end)) {
        return ash_lexer_fail(lexer, ASH_LEXER_INCOMPLETE, word->location, "unterminated double quote");
    }
    if (double_quoted && word->count == 0u && ash_word_append_span(word, ASH_WORD_TEXT, ASH_QUOTE_DOUBLE, word->location, "", 0u) != 0) {
        return ash_lexer_fail(lexer, ASH_LEXER_ERROR, word->location, "out of memory");
    }
    return lexer->position_overflow ? ash_lexer_fail(lexer, ASH_LEXER_ERROR, lexer->error_location, "source position overflow") : ASH_LEXER_TOKEN;
}

/* A parsed scalar has two quote passes. Only the physical pass recognizes
 * dollar quotes; nested substitutions own their own source. Removing the
 * locale prefix lets an adjacent parameter name span it. Mark ANSI-C openers
 * in the resulting spelling; the decoder supplies data, never shell syntax. */
static enum ash_lexer_result ash_lexer_prepare_scalar(struct ash_lexer* cursor, struct bx_text_buffer* spelling, unsigned char** ansi_starts) {
    const size_t origin = cursor->offset;
    size_t start = origin;
    while (!ash_lexer_at_end(cursor)) {
        ash_lexer_skip_line_continuations(cursor);
        char ch = ash_lexer_peek(cursor, 0u);
        enum ash_matched_frame_kind frame;
        if (ch == '\'')
            frame = ASH_MATCH_SINGLE_QUOTE;
        else if (ch == '"')
            frame = ASH_MATCH_DOUBLE_QUOTE;
        else if (ch == '`')
            frame = ASH_MATCH_BACKQUOTE;
        else if (ch == '$' && ash_lexer_dollar_frame(cursor, true, &frame)) {
            if (frame == ASH_MATCH_LOCALE_QUOTE) {
                if (!bx_text_buffer_append_span(spelling, cursor->input + start, cursor->offset - start))
                    goto no_memory;
                start = cursor->offset + 1u;
            }
            else if (frame == ASH_MATCH_ANSI_C_QUOTE) {
                if (*ansi_starts == NULL) {
                    *ansi_starts = calloc(cursor->length - origin, 1u);
                    if (*ansi_starts == NULL)
                        goto no_memory;
                }
                (*ansi_starts)[spelling->length + (cursor->offset - start)] = 1u;
            }
        }
        else {
            if (ch == '$' && ash_lexer_starts_with(cursor, "$$"))
                ash_lexer_advance_logical_count(cursor, 2u);
            else {
                (void)ash_lexer_advance(cursor);
                if (ch == '\\')
                    (void)ash_lexer_advance(cursor);
            }
            continue;
        }
        enum ash_lexer_result result = ash_lexer_scan_matched(cursor, NULL, ASH_QUOTE_DOUBLE, frame, false);
        if (result != ASH_LEXER_TOKEN)
            return result;
    }
    if (spelling->data != NULL && !bx_text_buffer_append_span(spelling, cursor->input + start, cursor->offset - start))
        goto no_memory;
    return cursor->position_overflow ? ASH_LEXER_ERROR : ASH_LEXER_TOKEN;
no_memory:
    return ash_lexer_fail(cursor, ASH_LEXER_ERROR, ash_lexer_current_location(cursor), "out of memory");
}

/* Map normalized locations back to physical source. The only omitted byte
 * is a dollar immediately before a quote (or its line continuation). */
static struct ash_source_location ash_scalar_location(struct ash_lexer* physical, const char* spelling, size_t* logical, size_t target) {
    while (!ash_lexer_at_end(physical)) {
        if (ash_lexer_peek(physical, 0u) == '$' && spelling[*logical] != '$') {
            (void)ash_lexer_advance(physical);
            continue;
        }
        if (*logical == target)
            break;
        (void)ash_lexer_advance(physical);
        ++*logical;
    }
    return ash_lexer_current_location(physical);
}

static bool ash_lexer_has_dollar_quote_candidate(const struct ash_lexer* lexer) {
    size_t i = lexer->offset;
    while (i < lexer->length) {
        const char* dollar = memchr(lexer->input + i, '$', lexer->length - i);
        if (dollar == NULL)
            break;
        i = (size_t)(dollar - lexer->input) + 1u;
        char next = ash_lexer_peek_logical_at(lexer, &i);
        if (next == '"' || next == '\'')
            return true;
    }
    return false;
}

static enum ash_lexer_result ash_lexer_scan_parameter_operand_active(struct ash_lexer* lexer, struct ash_word* word, enum ash_operand_quote_mode mode, const struct ash_operand_quotes* quotes) {
    if (mode != ASH_OPERAND_BASH_MATCHED_SCALAR || lexer->word_source != ASH_WORD_SOURCE_COMMAND || !ash_lexer_has_dollar_quote_candidate(lexer))
        return ash_lexer_scan_parameter_operand_parts(lexer, word, mode, quotes, NULL);

    struct ash_lexer physical = *lexer;
    struct bx_text_buffer spelling = {0};
    unsigned char* ansi_starts = NULL;
    enum ash_lexer_result result = ash_lexer_prepare_scalar(&physical, &spelling, &ansi_starts);
    if (result != ASH_LEXER_TOKEN)
        *lexer = physical;
    else if (spelling.data == NULL)
        result = ash_lexer_scan_parameter_operand_parts(lexer, word, mode, quotes, ansi_starts);
    else {
        struct ash_lexer normalized;
        struct ash_source_location origin = ash_lexer_current_location(lexer);
        ash_lexer_init_at_with_options(&normalized, origin, spelling.data, spelling.length, &lexer->options);
        result = ash_lexer_scan_parameter_operand_parts(&normalized, word, mode, quotes, ansi_starts);
        size_t logical = 0u;
        if (result == ASH_LEXER_TOKEN) {
            for (size_t i = 0u; i < word->count; i++)
                word->parts[i].location = ash_scalar_location(lexer, spelling.data, &logical, word->parts[i].location.offset - origin.offset);
            *lexer = physical;
        }
        else {
            lexer->error = normalized.error;
            lexer->error_location = ash_scalar_location(lexer, spelling.data, &logical, normalized.error_location.offset - origin.offset);
        }
    }
    free(ansi_starts);
    bx_text_buffer_destroy(&spelling);
    return result;
}

/*
 * Regex and extglob parentheses suppress ordinary shell token boundaries, but the
 * contents remain part of the surrounding structured word. Scan the balanced
 * region iteratively so nested groups do not consume the C stack, while the
 * existing quote/substitution scanners continue to preserve semantic parts.
 */
static enum ash_lexer_result ash_lexer_scan_pattern_group(
    struct ash_lexer* lexer,
    struct ash_word* word
) {
    bool regex = lexer->operand_mode == ASH_LEX_REGEX_RHS;
    assert(regex ? ash_lexer_peek(lexer, 0u) == '(' : ash_lexer_starts_extglob(lexer));
    struct ash_source_location opening =
        ash_lexer_current_location(lexer);
    char prefix[2];
    size_t length = 0;
    if (!regex)
        prefix[length++] = ash_lexer_advance_logical(lexer);
    prefix[length++] = ash_lexer_advance_logical(lexer);
    if (ash_word_append_span(
            word,
            ASH_WORD_TEXT,
            ASH_QUOTE_NONE,
            opening,
            prefix,
            length
        ) != 0) {
        return ash_lexer_fail(
            lexer,
            ASH_LEXER_ERROR,
            opening,
            "out of memory"
        );
    }
    size_t depth = 1u;

    while (true) {
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_at_end(lexer)) {
            return ash_lexer_fail(
                lexer,
                ASH_LEXER_INCOMPLETE,
                opening,
                regex ? "unterminated conditional regex group" : "unterminated extended glob"
            );
        }

        char ch = ash_lexer_peek(lexer, 0u);
        enum ash_lexer_result result = ASH_LEXER_TOKEN;
        if (ch == '\\') {
            result = ash_lexer_scan_backslash(lexer, word);
        }
        else if (ch == '\'') {
            result = ash_lexer_scan_single_quote(lexer, word);
        }
        else if (ch == '"') {
            result = ash_lexer_scan_double_quote(lexer, word, ASH_QUOTE_DOUBLE, true, false);
        }
        else if (ch == '$' && ash_lexer_starts_with(lexer, "$'")) {
            result = ash_lexer_scan_dollar_single_quote(lexer, word);
        }
        else if (ch == '$' && ash_lexer_starts_with(lexer, "$\"")) {
            result = ash_lexer_scan_double_quote(lexer, word, ASH_QUOTE_LOCALE, true, false);
        }
        else if (ch == '$') {
            result = ash_lexer_scan_dollar(lexer, word, ASH_QUOTE_NONE, false, NULL);
        }
        else if (ch == '`') {
            result = ash_lexer_scan_matched(lexer, word, ASH_QUOTE_NONE, ASH_MATCH_BACKQUOTE, false);
        }
        else if (!regex && ash_lexer_starts_process_substitution(lexer)) {
            result = ash_lexer_scan_matched(lexer, word, ASH_QUOTE_NONE, ASH_MATCH_PROCESS, false);
        }
        else {
            struct ash_source_location location =
                ash_lexer_current_location(lexer);
            size_t start = lexer->offset;
            bool complete = false;
            while (!ash_lexer_at_end(lexer) &&
                   !ash_is_line_continuation_at(
                       lexer->input,
                       lexer->length,
                       lexer->offset
                   )) {
                ch = ash_lexer_peek(lexer, 0u);
                if (ch == '\\' || ch == '\'' || ch == '"' ||
                    ch == '$' || ch == '`' ||
                    (!regex && ash_lexer_starts_process_substitution(lexer))) {
                    break;
                }
                if (ch == '(') {
                    depth++;
                }
                else if (ch == ')') {
                    assert(depth != 0u);
                    depth--;
                }
                (void)ash_lexer_advance(lexer);
                if (depth == 0u) {
                    complete = true;
                    break;
                }
            }
            if (ash_word_append_span(
                    word,
                    ASH_WORD_TEXT,
                    ASH_QUOTE_NONE,
                    location,
                    lexer->input + start,
                    lexer->offset - start
                ) != 0) {
                result = ash_lexer_fail(
                    lexer,
                    ASH_LEXER_ERROR,
                    location,
                    "out of memory"
                );
            }
            else if (complete) {
                return ASH_LEXER_TOKEN;
            }
        }
        if (result != ASH_LEXER_TOKEN) {
            return result;
        }
    }
}

static enum ash_lexer_result ash_lexer_scan_word(
    struct ash_lexer* lexer,
    struct ash_token* token
) {
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    token->kind = ASH_TOKEN_WORD;
    token->location = location;
    ash_word_init(&token->word, location);

    while (true) {
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_word_boundary(lexer)) {
            break;
        }
        char ch = ash_lexer_peek(lexer, 0u);
        enum ash_lexer_result result = ASH_LEXER_TOKEN;
        if (ch == '\\') {
            result = ash_lexer_scan_backslash(lexer, &token->word);
        }
        else if (ch == '\'') {
            result = ash_lexer_scan_single_quote(lexer, &token->word);
        }
        else if (ch == '"') {
            result = ash_lexer_scan_double_quote(lexer, &token->word, ASH_QUOTE_DOUBLE, true, false);
        }
        else if (ch == '$' && ash_lexer_starts_with(lexer, "$'")) {
            result = ash_lexer_scan_dollar_single_quote(lexer, &token->word);
        }
        else if (ch == '$' && ash_lexer_starts_with(lexer, "$\"")) {
            result = ash_lexer_scan_double_quote(lexer, &token->word, ASH_QUOTE_LOCALE, true, false);
        }
        else if (ch == '$') {
            result = ash_lexer_scan_dollar(lexer, &token->word, ASH_QUOTE_NONE, false, NULL);
        }
        else if (ch == '`') {
            result = ash_lexer_scan_matched(lexer, &token->word, ASH_QUOTE_NONE, ASH_MATCH_BACKQUOTE, false);
        }
        else if (lexer->operand_mode != ASH_LEX_REGEX_RHS && ash_lexer_starts_process_substitution(lexer)) {
            result = ash_lexer_scan_matched(lexer, &token->word, ASH_QUOTE_NONE, ASH_MATCH_PROCESS, false);
        }
        else if (lexer->operand_mode == ASH_LEX_REGEX_RHS ? ch == '(' : ash_lexer_starts_extglob(lexer)) {
            result = ash_lexer_scan_pattern_group(
                lexer,
                &token->word
            );
        }
        else {
            result = ash_lexer_scan_text(
                lexer,
                &token->word,
                ASH_QUOTE_NONE
            );
        }

        if (result != ASH_LEXER_TOKEN) {
            ash_token_destroy(token);
            return result;
        }
    }

    return ASH_LEXER_TOKEN;
}

struct ash_io_redirect_match {
    enum ash_token_kind kind;
    size_t text_length;
};

static bool ash_lexer_match_io_redirect(
    const struct ash_lexer* lexer,
    struct ash_io_redirect_match* match
) {
    *match = (struct ash_io_redirect_match){0};
    size_t position = lexer->offset;
    char ch = ash_lexer_peek_logical_at(lexer, &position);
    if (ch >= '0' && ch <= '9') {
        do {
            match->text_length++;
            position++;
            ch = ash_lexer_peek_logical_at(lexer, &position);
        } while (ch >= '0' && ch <= '9');
        if (ch == '<' || ch == '>') {
            if (ash_lexer_process_substitution_at(
                    lexer,
                    position
                )) {
                *match = (struct ash_io_redirect_match){0};
                return false;
            }
            match->kind = ASH_TOKEN_IO_NUMBER;
            return true;
        }
        *match = (struct ash_io_redirect_match){0};
        return false;
    }

    if (ch != '{') {
        return false;
    }
    position++;
    ch = ash_lexer_peek_logical_at(lexer, &position);
    if (!ash_is_name_start((unsigned char)ch)) {
        return false;
    }
    do {
        match->text_length++;
        position++;
        ch = ash_lexer_peek_logical_at(lexer, &position);
    } while (ash_is_name_char((unsigned char)ch));
    if (ch != '}') {
        *match = (struct ash_io_redirect_match){0};
        return false;
    }
    position++;
    ch = ash_lexer_peek_logical_at(lexer, &position);
    if (ch != '<' && ch != '>') {
        *match = (struct ash_io_redirect_match){0};
        return false;
    }
    if (ash_lexer_process_substitution_at(lexer, position)) {
        *match = (struct ash_io_redirect_match){0};
        return false;
    }
    match->kind = ASH_TOKEN_IO_VARIABLE;
    return true;
}

static enum ash_lexer_result ash_lexer_scan_io_redirect(
    struct ash_lexer* lexer,
    struct ash_token* token,
    const struct ash_io_redirect_match* match
) {
    struct ash_source_location location =
        ash_lexer_current_location(lexer);
    char* text = malloc(match->text_length + 1u);
    if (text == NULL) {
        return ash_lexer_fail(lexer, ASH_LEXER_ERROR, location, "out of memory");
    }
    if (match->kind == ASH_TOKEN_IO_VARIABLE) {
        (void)ash_lexer_advance_logical(lexer);
    }
    for (size_t i = 0u; i < match->text_length; i++) {
        text[i] = ash_lexer_advance_logical(lexer);
    }
    if (match->kind == ASH_TOKEN_IO_VARIABLE) {
        (void)ash_lexer_advance_logical(lexer);
    }
    text[match->text_length] = '\0';

    token->kind = match->kind;
    token->location = location;
    token->io_redirect = text;
    return ASH_LEXER_TOKEN;
}

static enum ash_lexer_result ash_lexer_next_active(struct ash_lexer* lexer, struct ash_token* token) {
    lexer->error = NULL;
    lexer->discarded_comment = false;
    lexer->ended_in_comment = false;

    while (true) {
        ash_lexer_skip_line_continuations(lexer);
        size_t blank_width;
        while ((blank_width = ash_lexer_blank_width(lexer, 0u)) != 0u) {
            ash_lexer_advance_logical_count(lexer, blank_width);
        }
        ash_lexer_skip_line_continuations(lexer);
        if (ash_lexer_peek(lexer, 0u) == '#') {
            ash_lexer_skip_comment(lexer, ASH_COMMENT_COMMAND);
            continue;
        }
        break;
    }

    token->location = ash_lexer_current_location(lexer);
    enum ash_lexer_result result;
    if (ash_lexer_at_end(lexer)) {
        token->kind = ASH_TOKEN_EOF;
        result = ASH_LEXER_END;
        goto done;
    }

    struct ash_io_redirect_match io_redirect;
    if (lexer->operand_mode != ASH_LEX_REGEX_RHS && ash_lexer_match_io_redirect(lexer, &io_redirect)) {
        result = ash_lexer_scan_io_redirect(lexer, token, &io_redirect);
        goto done;
    }

    const struct ash_operator* operator = ash_lexer_word_operator(lexer);
    if (operator != NULL) {
        token->kind = operator->kind;
        for (size_t i = 0u; i < operator->length; i++) {
            (void)ash_lexer_advance_logical(lexer);
        }
        result = ASH_LEXER_TOKEN;
        goto done;
    }

    result = ash_lexer_scan_word(lexer, token);
done:
    if (lexer->position_overflow) {
        ash_token_destroy(token);
        return ash_lexer_fail(lexer, ASH_LEXER_ERROR, lexer->error_location, "source position overflow");
    }
    return result;
}

enum ash_lexer_result ash_lexer_next(struct ash_lexer* lexer, struct ash_token* token) {
    *token = (struct ash_token){0};
    locale_t previous;
    if (!ash_lexer_locale_enter(lexer, &previous)) {
        return ASH_LEXER_ERROR;
    }
    return ash_lexer_locale_leave(lexer, previous, ash_lexer_next_active(lexer, token));
}

enum ash_lexer_result ash_lexer_scan_expansion_string(struct ash_lexer* lexer, struct ash_word* word, enum ash_quote_kind quote) {
    ash_word_init(word, ash_lexer_current_location(lexer));
    locale_t previous;
    if (!ash_lexer_locale_enter(lexer, &previous)) {
        return ASH_LEXER_ERROR;
    }
    return ash_lexer_locale_leave(lexer, previous, ash_lexer_scan_expansion_string_active(lexer, word, quote));
}

enum ash_lexer_result ash_lexer_scan_here_document(struct ash_lexer* lexer, struct ash_word* word, bool strip_tabs) {
    ash_word_init(word, ash_lexer_current_location(lexer));
    locale_t previous;
    if (!ash_lexer_locale_enter(lexer, &previous)) {
        return ASH_LEXER_ERROR;
    }
    return ash_lexer_locale_leave(lexer, previous, ash_lexer_scan_here_document_active(lexer, word, strip_tabs));
}

enum ash_lexer_result ash_lexer_scan_parameter_operand(struct ash_lexer* lexer, struct ash_word* word, enum ash_operand_quote_mode mode, const struct ash_operand_quotes* quotes) {
    ash_word_init(word, ash_lexer_current_location(lexer));
    locale_t previous;
    if (!ash_lexer_locale_enter(lexer, &previous)) {
        return ASH_LEXER_ERROR;
    }
    return ash_lexer_locale_leave(lexer, previous, ash_lexer_scan_parameter_operand_active(lexer, word, mode, quotes));
}

enum ash_lexer_fragment_result ash_lexer_classify_fragment_with_options(
    const char* input,
    size_t length,
    const struct ash_lexer_options* options
) {
    if (input == NULL || !ash_lexer_options_valid(options)) {
        errno = EINVAL;
        return ASH_LEXER_FRAGMENT_ERROR;
    }
    struct ash_lexer lexer;
    ash_lexer_init_at_with_options(
        &lexer,
        (struct ash_source_location){
            .source = "<fragment>",
            .line = 1u,
            .column = 1u,
        },
        input,
        length,
        options
    );
    bool terminal_operator_can_extend = false;
    while (true) {
        struct ash_token token;
        enum ash_lexer_result result = ash_lexer_next(
            &lexer,
            &token
        );
        if (result == ASH_LEXER_TOKEN) {
            terminal_operator_can_extend = lexer.offset == lexer.length && ash_operator_kind_can_extend(token.kind, options);
        }
        ash_token_destroy(&token);
        if (result == ASH_LEXER_ERROR) {
            if (lexer.error != NULL && strcmp(lexer.error, "out of memory") == 0) {
                errno = ENOMEM;
                return ASH_LEXER_FRAGMENT_ERROR;
            }
            /* A syntax error belongs to activation, not alias definition. */
            return ASH_LEXER_FRAGMENT_SELF_CONTAINED;
        }
        if (result == ASH_LEXER_INCOMPLETE ||
            (result == ASH_LEXER_END &&
             (ash_lexer_ended_in_comment(&lexer) ||
              ash_lexer_ended_with_line_continuation(&lexer) ||
              terminal_operator_can_extend ||
              (length != 0u && input[length - 1u] == '\\')))) {
            return ASH_LEXER_FRAGMENT_NEEDS_TAIL;
        }
        if (result == ASH_LEXER_END) {
            return ASH_LEXER_FRAGMENT_SELF_CONTAINED;
        }
    }
}

enum ash_lexer_fragment_result ash_lexer_classify_fragment(
    const char* input,
    size_t length
) {
    return ash_lexer_classify_fragment_with_options(
        input,
        length,
        &(const struct ash_lexer_options){0}
    );
}

const char* ash_token_kind_name(enum ash_token_kind kind) {
    switch (kind) {
        case ASH_TOKEN_EOF:
            return "end of input";
        case ASH_TOKEN_WORD:
            return "word";
        case ASH_TOKEN_IO_NUMBER:
            return "IO number";
        case ASH_TOKEN_IO_VARIABLE:
            return "IO variable";
        case ASH_TOKEN_NEWLINE:
            return "newline";
        default:
            break;
    }
    for (size_t i = 0u;
         i < sizeof(ash_operators) / sizeof(ash_operators[0]);
         i++) {
        if (ash_operators[i].kind == kind) {
            return ash_operators[i].text;
        }
    }
    return "unknown token";
}
