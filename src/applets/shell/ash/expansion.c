#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "applets/shell/ash/arithmetic.h"
#include "applets/shell/ash/character.h"
#include "applets/shell/ash/control.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/expansion.h"
#include "applets/shell/ash/field_split.h"
#include "applets/shell/ash/lexer.h"
#include "applets/shell/ash/locale_state.h"
#include "applets/shell/ash/pathname_expansion.h"
#include "applets/shell/ash/pattern.h"
#include "applets/shell/ash/quote.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/syntax.h"
#include "applets/shell/ash/variables.h"
#include "lib/path_ops.h"
#include "lib/text_buffer.h"

static bool ash_expansion_fail(struct ash_shell* shell, bool terminate_context) {
    bool errexit = ash_shell_diagnostic_errexit(shell);
    if (shell->forked_execution || terminate_context || errexit) {
        shell->should_exit = true;
        /* Top-level redirection setup is isolated, but its diagnostic still
         * has the caller's status. Inside a subshell body the same error is 1. */
        shell->requested_exit_status = terminate_context && !errexit && shell->forked_execution != ASH_PROCESS_FORKED_SHELL ? 127 : 1;
    }
    else {
        ash_control_discard_unit(shell, 1);
    }
    return false;
}

static bool ash_expansion_infrastructure_failure(struct ash_shell* shell) {
    if (shell->should_exit || ash_control_pending(shell)) {
        return false;
    }
    return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
}

static bool ash_expansion_oom(struct ash_shell* shell) {
    ash_diag_oom(shell);
    (void)ash_expansion_infrastructure_failure(shell);
    return false;
}

static bool ash_expansion_bad_substitution(struct ash_shell* shell, const char* input) {
    ash_diag_expansion(shell, "%s: bad substitution", input);
    return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
}

static uint32_t ash_expansion_pattern_flags(const struct ash_shell* shell, enum ash_pattern_domain domain) {
    if (!ash_shell_policy_is_bash(&shell->policy))
        return 0u;
    uint32_t flags = ASH_PATTERN_BASH_BRACKET_NAMES | ASH_PATTERN_BASH_TRAILING_ESCAPE;
    if (domain == ASH_PATTERN_PATHNAME) {
        flags |= ASH_PATTERN_CHECK_LITERAL_CANDIDATES;
        if (ash_shopt_enabled(&shell->shopt, ASH_SHOPT_NOCASEGLOB))
            flags |= ASH_PATTERN_CASE_INSENSITIVE;
        if (ash_shopt_enabled(&shell->shopt, ASH_SHOPT_DOTGLOB))
            flags |= ASH_PATTERN_MATCH_DOTFILES;
        if (!ash_shopt_enabled(&shell->shopt, ASH_SHOPT_GLOBSKIPDOTS))
            flags |= ASH_PATTERN_EXPLICIT_DOT_DIRS;
    }
    return flags;
}

static bool ash_pathname_expansion_enabled(
    const struct ash_shell* shell
) {
    return (shell->options & ASH_SHELL_OPTION_NOGLOB) == 0u;
}

static bool ash_word_may_expand_pathname(
    const struct ash_word* word
) {
    for (size_t i = 0u; i < word->count; i++) {
        const struct ash_word_part* part = &word->parts[i];
        if (ash_word_part_is_quoted(part)) {
            continue;
        }
        if (ash_word_part_is_expansion(part) ||
            (part->text != NULL &&
             strpbrk(part->text, "*?[") != NULL)) {
            return true;
        }
    }
    return false;
}

static bool ash_expansion_append_span(
    struct ash_shell* shell,
    struct bx_text_buffer* output,
    const char* text,
    size_t length
) {
    return bx_text_buffer_append_span(output, text, length) ||
        ash_expansion_oom(shell);
}

static bool ash_expansion_append_text(
    struct ash_shell* shell,
    struct bx_text_buffer* output,
    const char* text
) {
    return bx_text_buffer_append_text(output, text) ||
        ash_expansion_oom(shell);
}

static bool ash_expansion_append_char(
    struct ash_shell* shell,
    struct bx_text_buffer* output,
    char character
) {
    return bx_text_buffer_append_char(output, character) ||
        ash_expansion_oom(shell);
}

static size_t ash_parameter_character_count(const char* value) {
    size_t remaining = strlen(value);
    if (MB_CUR_MAX == 1u) {
        return remaining;
    }
    size_t count = 0u;
    mbstate_t state = {0};
    while (remaining != 0u) {
        size_t width = ash_character_width(value, remaining, &state);
        value += width;
        remaining -= width;
        count++;
    }
    return count;
}

bool ash_expansion_unbound_parameter(struct ash_shell* shell, const char* name, size_t name_length) {
    ash_diag_unbound_parameter(shell, name, name_length);
    return ash_expansion_fail(shell, !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_INTERACTIVE));
}

static bool ash_append_parameter_value(struct ash_shell* shell, struct bx_text_buffer* output, const char* value, const char* name, size_t name_length, bool length) {
    if (value == NULL && (shell->options & ASH_SHELL_OPTION_NOUNSET) != 0u) {
        return ash_expansion_unbound_parameter(shell, name, name_length);
    }
    value = value != NULL ? value : "";
    if (length) {
        char number[sizeof(size_t) * CHAR_BIT + 1u];
        snprintf(number, sizeof(number), "%zu", ash_parameter_character_count(value));
        return ash_expansion_append_text(shell, output, number);
    }
    return ash_expansion_append_text(shell, output, value);
}

static const char* ash_positional(
    const struct ash_shell* shell,
    uintmax_t index
) {
    const struct ash_positional_frame* positionals =
        ash_scope_positionals(shell);
    if (positionals == NULL) {
        return NULL;
    }
    if (index == 0) {
        return positionals->argv0;
    }
    if (index > positionals->count) {
        return NULL;
    }
    return positionals->values[index - 1];
}

static bool ash_parameter_index(const char* digits, size_t length, uintmax_t* index) {
    *index = 0u;
    for (size_t i = 0u; i < length; i++) {
        unsigned int digit = (unsigned int)(digits[i] - '0');
        if (*index > ((uintmax_t)INTMAX_MAX - digit) / 10u) {
            return false;
        }
        *index = *index * 10u + digit;
    }
    return true;
}

static bool ash_append_numbered_parameter(struct ash_shell* shell, struct bx_text_buffer* output, const char* digits, size_t length, bool braced, bool measure) {
    const char* name = braced ? digits : digits - 1;
    size_t name_length = length + (braced ? 0u : 1u);
    uintmax_t index;
    if (!ash_parameter_index(digits, length, &index)) {
        /* Bash retries an overflowing braced index as a dollar digit. */
        const char* value = NULL;
        if (ash_shell_policy_valid(&shell->policy) && ash_shell_policy_is_bash(&shell->policy)) {
            value = ash_positional(shell, (unsigned int)(digits[0] - '0'));
            if (value == NULL && (shell->options & ASH_SHELL_OPTION_NOUNSET) != 0u) {
                char fallback[] = {'$', digits[0]};
                ash_diag_unbound_parameter(shell, fallback, sizeof(fallback));
                if (ash_shell_diagnostic_errexit(shell)) {
                    return ash_expansion_fail(shell, true);
                }
            }
        }
        return ash_append_parameter_value(shell, output, value, name, name_length, measure);
    }
    return ash_append_parameter_value(shell, output, ash_positional(shell, index), name, name_length, measure);
}

static bool ash_append_positionals_joined(struct ash_shell* shell, const char* separator, struct bx_text_buffer* output) {
    const struct ash_positional_frame* positionals =
        ash_scope_positionals(shell);
    if (positionals == NULL) {
        return true;
    }
    if (separator == NULL) {
        separator = " ";
    }
    size_t separator_length = 0u;
    if (positionals->count > 1u && separator[0] != '\0') {
        mbstate_t state = {0};
        separator_length = ash_character_width(separator, strnlen(separator, MB_CUR_MAX), &state);
    }
    for (size_t i = 0u; i < positionals->count; i++) {
        if (i != 0 &&
            !ash_expansion_append_span(
                shell,
                output,
                separator,
                separator_length
            )) {
            return false;
        }
        if (!ash_expansion_append_text(
                shell,
                output,
                positionals->values[i]
            )) {
            return false;
        }
    }
    return true;
}

static bool ash_append_special(struct ash_shell* shell, char parameter, struct bx_text_buffer* output, bool braced, bool length) {
    char number[32];
    switch (parameter) {
        case '?':
            snprintf(number, sizeof(number), "%d", shell->last_status);
            return ash_append_parameter_value(shell, output, number, NULL, 0u, length);
        case '$':
            snprintf(number, sizeof(number), "%ld", (long)shell->shell_pid);
            return ash_append_parameter_value(shell, output, number, NULL, 0u, length);
        case '#': {
            const struct ash_positional_frame* positionals =
                ash_scope_positionals(shell);
            snprintf(
                number,
                sizeof(number),
                "%zu",
                positionals != NULL ? positionals->count : 0u
            );
            return ash_append_parameter_value(shell, output, number, NULL, 0u, length);
        }
        case '-': {
            char letters[16];
            ash_shell_option_letters(shell, letters, sizeof(letters));
            return ash_append_parameter_value(shell, output, letters, NULL, 0u, length);
        }
        case '!':
            if (shell->last_async_pid <= 0) {
                return ash_append_parameter_value(shell, output, NULL, braced ? "!" : "$!", braced ? 1u : 2u, length);
            }
            snprintf(
                number,
                sizeof(number),
                "%ld",
                (long)shell->last_async_pid
            );
            return ash_append_parameter_value(shell, output, number, NULL, 0u, length);
        case '@':
        case '*':
            return ash_append_positionals_joined(shell, parameter == '@' && ash_shell_policy_is_bash(&shell->policy) ? " " : ash_var_get(shell, "IFS"), output);
        default:
            return false;
    }
}

struct ash_parameter_reference {
    size_t start;
    size_t end;
    size_t name_length;
    uintmax_t index;
    bool numbered;
    bool special;
    bool measure;
    bool indexed;
};

static bool ash_parameter_reference_parse(const char* input, struct ash_parameter_reference* reference) {
    if (input[0] != '$' || input[1] != '{') {
        return false;
    }
    *reference = (struct ash_parameter_reference){0};
    size_t position = 2u;
    if (input[position] == '#') {
        char next = input[position + 1u];
        reference->measure = next != '}' && !ash_count_parameter_has_operator(next, next != '\0' ? input[position + 2u] : '\0');
    }
    position += reference->measure ? 1u : 0u;
    reference->start = position;
    reference->numbered = isdigit((unsigned char)input[position]) != 0;
    reference->special = input[position] != '\0' && strchr("?$#-!@*", input[position]) != NULL;
    if (reference->numbered) {
        while (isdigit((unsigned char)input[position])) {
            position++;
        }
    }
    else if (reference->special) {
        position++;
    }
    else {
        if (!ash_is_name_start((unsigned char)input[position])) {
            return false;
        }
        while (ash_is_name_char((unsigned char)input[position])) {
            position++;
        }
        reference->name_length = position - reference->start;
        if (input[position] == '[' && reference->name_length == sizeof("BASH_REMATCH") - 1u &&
            memcmp(input + reference->start, "BASH_REMATCH", reference->name_length) == 0) {
            size_t digits = ++position;
            while (input[position] >= '0' && input[position] <= '9')
                position++;
            if (input[position] != ']' || digits == position ||
                !ash_parameter_index(input + digits, position - digits, &reference->index))
                return false;
            reference->indexed = true;
            position++;
        }
    }
    reference->end = position;
    return true;
}

static bool ash_append_parameter_reference(struct ash_shell* shell, const char* input, const struct ash_parameter_reference* reference, struct bx_text_buffer* output) {
    const char* name = input + reference->start;
    size_t length = reference->end - reference->start;
    if (reference->numbered) {
        return ash_append_numbered_parameter(shell, output, name, length, true, reference->measure);
    }
    if (reference->special) {
        if (reference->measure && (name[0] == '@' || name[0] == '*')) {
            if (!ash_shell_policy_is_bash(&shell->policy))
                return ash_expansion_bad_substitution(shell, input);
            /* Bash measures the list, not its joined text. */
            return ash_append_special(shell, '#', output, true, false);
        }
        return ash_append_special(shell, name[0], output, true, reference->measure);
    }
    const char* value;
    if (reference->indexed) {
        if (!ash_shell_policy_is_bash(&shell->policy))
            return ash_expansion_bad_substitution(shell, input);
        value = reference->index <= SIZE_MAX ?
            ash_var_get_indexed(shell, name, reference->name_length, (size_t)reference->index) : NULL;
    }
    else
        value = ash_var_get_len(shell, name, length);
    return ash_append_parameter_value(shell, output, value, name, length, reference->measure);
}

static bool ash_expand_parameter(struct ash_shell* shell, const struct ash_word_part* part, struct bx_text_buffer* output) {
    const char* input = part->text;
    size_t position = 1u;
    char character = input[position];
    if (character == '\0') {
        return ash_expansion_append_char(shell, output, '$');
    }

    if (strchr("?$#-!@*", character) != NULL) {
        return input[position + 1u] == '\0' && ash_append_special(shell, character, output, false, false);
    }

    if (character == '{') {
        struct ash_parameter_reference reference;
        if (!ash_parameter_reference_parse(input, &reference)) {
            return ash_expansion_bad_substitution(shell, input);
        }
        position = reference.end;
        if (input[position] != '}' || input[position + 1u] != '\0') {
            return ash_expansion_bad_substitution(shell, input);
        }
        return ash_append_parameter_reference(shell, input, &reference, output);
    }

    if (isdigit((unsigned char)character)) {
        if (input[position + 1u] != '\0') {
            return ash_expansion_bad_substitution(shell, input);
        }
        return ash_append_numbered_parameter(shell, output, input + position, 1u, false, false);
    }

    if (!ash_is_name_start((unsigned char)character)) {
        return ash_expansion_append_text(shell, output, input);
    }
    size_t start = position;
    while (ash_is_name_char((unsigned char)input[position])) {
        position++;
    }
    if (input[position] != '\0') {
        return ash_expansion_bad_substitution(shell, input);
    }
    const char* value = ash_var_get_len(
        shell,
        input + start,
        position - start
    );
    return ash_append_parameter_value(shell, output, value, input + start, position - start, false);
}

static bool ash_backquote_source(struct ash_shell* shell, const struct ash_word_part* part, const char** source, size_t* length, char** owned) {
    size_t first = ash_backquote_first_escape(*source, *length, part->backquote_escape_double_quote);
    if (first == *length)
        return true;
    *owned = malloc(*length + 1u);
    if (*owned == NULL)
        return ash_expansion_oom(shell);
    memcpy(*owned, *source, *length);
    *length = ash_backquote_decode(*owned, *length, first, part->backquote_escape_double_quote);
    *source = *owned;
    return true;
}

static bool ash_expand_part(
    struct ash_shell* shell,
    const struct ash_word_part* part,
    struct bx_text_buffer* output,
    int* substitution_status
) {
    if (part->kind == ASH_WORD_PROCESS_SUBSTITUTION) {
        ash_diag(shell, "process substitution is unavailable");
        return false;
    }
    if (part->kind == ASH_WORD_PARAMETER) {
        return ash_expand_parameter(shell, part, output);
    }
    if (part->kind == ASH_WORD_UNCLOSED_PARAMETER) {
        ash_diag_expansion(shell, "bad substitution: missing closing '}'");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    if (part->kind == ASH_WORD_COMMAND_SUBSTITUTION ||
        part->kind == ASH_WORD_BACKQUOTE) {
        size_t prefix = part->kind == ASH_WORD_COMMAND_SUBSTITUTION ?
            2u : 1u;
        size_t suffix = 1u;
        if (part->length < prefix + suffix ||
            shell->command_substitution == NULL) {
            ash_diag(shell, "command substitution is unavailable");
            return ash_expansion_infrastructure_failure(shell);
        }

        const char* source = part->text + prefix;
        size_t length = part->length - prefix - suffix;
        char* owned = NULL;
        if (part->kind == ASH_WORD_BACKQUOTE && !ash_backquote_source(shell, part, &source, &length, &owned)) {
            return false;
        }
        char* substitution = NULL;
        int status;
        bool expanded = shell->command_substitution(shell, source, length, &substitution, &status);
        free(owned);
        if (expanded) {
            if (substitution_status != NULL) {
                *substitution_status = status;
            }
            expanded = ash_expansion_append_text(
                shell,
                output,
                substitution
            );
        }
        else {
            (void)ash_expansion_infrastructure_failure(shell);
        }
        free(substitution);
        return expanded;
    }
    if (part->kind == ASH_WORD_TEXT &&
        part->quote == ASH_QUOTE_DOLLAR_SINGLE) {
        return ash_quote_append_dollar_single(output, part->text, part->length, ash_shell_policy_is_bash(&shell->policy)) || ash_expansion_oom(shell);
    }
    return ash_expansion_append_span(
        shell,
        output,
        part->text,
        part->length
    );
}

static bool ash_append_pattern_span(struct ash_shell* shell, struct bx_text_buffer* output, const char* text, size_t length, bool quoted, enum ash_pattern_purpose purpose, bool* pending_escape) {
    bool bash_pathname = purpose == ASH_PATTERN_PATHNAME_EXPANSION && ash_shell_policy_is_bash(&shell->policy);
    for (size_t i = 0u; i < length; i++) {
        char character = text[i];
        if (quoted &&
            (character == '\\' || character == '*' || character == '?' || character == '[' || character == ']' || character == '!' || character == '^' || character == '-' || character == '.' ||
             character == '=' || character == ':' || (purpose == ASH_PATTERN_CONDITIONAL && strchr("@+()|", character) != NULL)) &&
            (!*pending_escape || bash_pathname)) {
            /* Bash quotes pathname metacharacters independently of backslashes
             * supplied by an expansion. String patterns can reuse the pending escape. */
            if (!ash_expansion_append_char(shell, output, '\\')) {
                return false;
            }
            *pending_escape = !*pending_escape;
        }
        if (!ash_expansion_append_char(shell, output, character)) {
            return false;
        }
        *pending_escape = character == '\\' && !*pending_escape;
    }
    return true;
}

/* One ERE can span several shell word parts. Within a bracket expression
 * a backslash is itself a member, not a quoting operator. Leave validity
 * checks to regcomp. */
struct ash_match_cursor {
    bool glob_escape;
    enum {
        ASH_ERE_TEXT, ASH_ERE_ESCAPED, ASH_ERE_OPEN, ASH_ERE_NEGATED,
        ASH_ERE_MEMBER, ASH_ERE_MEMBER_OPEN, ASH_ERE_NAMED, ASH_ERE_NAMED_END
    } ere;
    char delimiter; /* ':', '=' or '.' of a POSIX bracket element */
};

static void ash_ere_consume(struct ash_match_cursor* cursor, char c) {
    switch (cursor->ere) {
    case ASH_ERE_TEXT:
        if (c == '[')
            cursor->ere = ASH_ERE_OPEN;
        else if (c == '\\')
            cursor->ere = ASH_ERE_ESCAPED;
        break;
    case ASH_ERE_ESCAPED:
        cursor->ere = ASH_ERE_TEXT;
        break;
    case ASH_ERE_OPEN:
    case ASH_ERE_NEGATED:
        /* A leading ']' (also after '^') is an ordinary member. */
        if (cursor->ere == ASH_ERE_OPEN && c == '^')
            cursor->ere = ASH_ERE_NEGATED;
        else
            cursor->ere = c == '[' ? ASH_ERE_MEMBER_OPEN : ASH_ERE_MEMBER;
        break;
    case ASH_ERE_MEMBER:
    case ASH_ERE_MEMBER_OPEN:
        if (cursor->ere == ASH_ERE_MEMBER_OPEN && (c == ':' || c == '=' || c == '.')) {
            cursor->delimiter = c;
            cursor->ere = ASH_ERE_NAMED;
        }
        else if (c == ']')
            cursor->ere = ASH_ERE_TEXT;
        else
            cursor->ere = c == '[' ? ASH_ERE_MEMBER_OPEN : ASH_ERE_MEMBER;
        break;
    case ASH_ERE_NAMED:
    case ASH_ERE_NAMED_END:
        if (cursor->ere == ASH_ERE_NAMED_END && c == ']')
            cursor->ere = ASH_ERE_MEMBER;
        else
            cursor->ere = c == cursor->delimiter ? ASH_ERE_NAMED_END : ASH_ERE_NAMED;
        break;
    }
}

static bool ash_append_match_span(struct ash_shell* shell, struct bx_text_buffer* out, const char* text, size_t length, bool quoted, enum ash_expansion_context context, struct ash_match_cursor* cursor) {
    if (context != ASH_EXPANSION_REGEX)
        return ash_append_pattern_span(shell, out, text, length, quoted, context == ASH_EXPANSION_CONDITIONAL_PATTERN ? ASH_PATTERN_CONDITIONAL : ASH_PATTERN_CASE, &cursor->glob_escape);
    for (size_t i = 0; i < length; i++) {
        if (quoted && (cursor->ere == ASH_ERE_TEXT || cursor->ere == ASH_ERE_ESCAPED) && strchr("\\.^$[]()|*+?{}", text[i]) != NULL) {
            if (!ash_expansion_append_char(shell, out, '\\'))
                return false;
            ash_ere_consume(cursor, '\\');
        }
        if (!ash_expansion_append_char(shell, out, text[i]))
            return false;
        ash_ere_consume(cursor, text[i]);
    }
    return true;
}

struct ash_tilde_prefix {
    size_t next_part; /* Resume at length bytes into this part. */
    const char* value;
    char* owned;
    size_t value_length;
    size_t length;
};

static bool ash_tilde_prefix_expand(struct ash_shell* shell, const struct ash_word_part* part, bool word_end, bool assignment, struct ash_tilde_prefix* prefix) {
    *prefix = (struct ash_tilde_prefix){0};
    if (part->kind != ASH_WORD_TEXT || ash_word_part_is_quoted(part) || part->length == 0u || part->text[0] != '~') {
        return true;
    }
    bool directory = part->length >= 2u && (part->text[1] == '+' || part->text[1] == '-');
    size_t length = directory ? 2u : 1u;
    while (length < part->length && part->text[length] != '/' && !(assignment && part->text[length] == ':')) {
        unsigned char c = (unsigned char)part->text[length];
        if (directory || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return true;
        }
        length++;
    }
    if (length == part->length && !word_end) {
        return true;
    }
    if (directory) {
        if (!ash_shell_policy_is_bash(&shell->policy))
            return true;
        prefix->value = ash_var_get(shell, part->text[1] == '+' ? "PWD" : "OLDPWD");
        if (prefix->value == NULL)
            return true;
    }
    else if (length == 1u) {
        prefix->value = ash_var_get(shell, "HOME");
        if (prefix->value == NULL && !ash_shell_policy_is_bash(&shell->policy)) {
            return true;
        }
    }
    if (prefix->value == NULL) {
        char* name = strndup(part->text, length);
        if (name == NULL) {
            return ash_expansion_oom(shell);
        }
        prefix->owned = bx_path_expand_tilde_dup(name, NULL);
        if (prefix->owned == NULL) {
            int error = errno;
            if (error == ENOMEM || error == EOVERFLOW) {
                (void)ash_expansion_oom(shell);
            }
            else {
                ash_diag_expansion(shell, "%s: tilde lookup: %s", name, strerror(error));
                (void)ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
            }
            free(name);
            return false;
        }
        free(name);
        prefix->value = prefix->owned;
    }
    prefix->length = length;
    prefix->value_length = strlen(prefix->value);
    /* Omit just the slash at the join, not leading or repeated slashes. */
    if (ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX) && length < part->length && part->text[length] == '/' && prefix->value_length != 0u &&
        prefix->value[prefix->value_length - 1u] == '/') {
        prefix->value_length--;
    }
    return true;
}

static bool ash_scan_operand_span(struct ash_shell* shell, const struct ash_word_part* part, size_t position, size_t end, enum ash_operand_quote_mode mode, struct ash_word* word) {
    const char* source = part->raw_source != NULL ? part->raw_source : part->text;
    size_t length = part->raw_source != NULL ? part->raw_length : part->length;
    struct ash_source_location origin = part->location;
    if (ash_source_location_is_none(&origin)) {
        origin = (struct ash_source_location){.source = "<parameter>", .line = 1u, .column = 1u};
    }
    if (!ash_source_location_valid(&origin) || length > SIZE_MAX - origin.offset) {
        ash_diag_expansion(shell, "parameter operand source position overflow");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    struct ash_lexer lexer;
    ash_lexer_init_at(&lexer, origin, source, position);
    lexer.options = ash_shell_expansion_lexer_options(shell);
    lexer.word_source = part->word_source;
    lexer.here_document_strip_tabs = part->here_document_strip_tabs;
    if (!ash_lexer_discard_remaining(&lexer)) {
        ash_diag_expansion(shell, "parameter operand source position overflow");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    /* A backquote split by a tilde slash has a literal opener. Handle the
     * trailing delimiter after the expansions between slash and delimiter. */
    bool literal_close = part->kind == ASH_WORD_BACKQUOTE;
    lexer.length = end - literal_close;
    if (ash_lexer_scan_parameter_operand(&lexer, word, mode, &part->operand_quotes) != ASH_LEXER_TOKEN) {
        if (lexer.error != NULL && strcmp(lexer.error, "out of memory") == 0) {
            return ash_expansion_oom(shell);
        }
        ash_diag_parse(shell, lexer.error_location, "%s", lexer.error != NULL ? lexer.error : "invalid parameter operand");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    if (literal_close && ash_word_add_part(word, ASH_WORD_TEXT, ASH_QUOTE_NONE, ash_lexer_current_location(&lexer), source + lexer.length, 1u) != 0)
        return ash_expansion_oom(shell);
    return true;
}

/* A trailing delimiter at word end is literal. With more unquoted text and
 * no later backquote it is unmatched. Only use parts whose spelling survives;
 * do not manufacture source from quote-removed words or formatted commands. */
static bool ash_bash_backquote_tail(const struct ash_word* word, size_t start) {
    for (size_t i = start; i < word->count; i++) {
        const struct ash_word_part* part = &word->parts[i];
        if (ash_word_part_is_quoted(part) || part->raw_source != NULL || (part->kind != ASH_WORD_TEXT && part->kind != ASH_WORD_PARAMETER && part->kind != ASH_WORD_ARITHMETIC))
            return false;
        const char* body = part->kind == ASH_WORD_ARITHMETIC && part->length >= 3u ? part->text + 3u : part->text;
        /* Quotes inside a matched expansion are still source bytes. Dollar
         * quotes, continued lines and command spellings may be normalized. */
        if (strchr(body, '`') != NULL || (part->kind == ASH_WORD_TEXT && strpbrk(body, "'\"\\") != NULL) || strstr(body, "\\\n") != NULL || strstr(body, "$'") != NULL || strstr(body, "$\"") != NULL ||
            strstr(body, "$(") != NULL || strstr(body, "<(") != NULL || strstr(body, ">(") != NULL)
            return false;
    }
    return true;
}

/* Locate the slash (or word end) before looking up the home. A quote in the
 * first component inhibits expansion even if it follows a substitution. */
static bool ash_bash_colon_component(const struct ash_word* word, bool mixed, size_t* end, size_t* offset) {
    const struct ash_word_part* first = &word->parts[0];
    if (first->kind != ASH_WORD_TEXT || first->length == 0u || first->text[0] != '~' || memchr(first->text, ':', first->length) == NULL)
        return false;
    for (size_t i = 0u; i < word->count; i++) {
        const struct ash_word_part* part = &word->parts[i];
        if (ash_word_part_is_quoted(part) || (i != 0u && !mixed))
            return false;
        const char* slash = memchr(part->text, '/', part->length);
        if (part->kind != ASH_WORD_TEXT) {
            if (part->kind == ASH_WORD_PROCESS_SUBSTITUTION || part->kind == ASH_WORD_UNCLOSED_PARAMETER || part->raw_source != NULL)
                return false;
            const char* quote = strpbrk(part->text, "'\"\\");
            if (quote != NULL && (slash == NULL || quote < slash))
                return false;
            if (slash != NULL) {
                /* A command's printed spelling need not be its source. */
                bool backquoted = part->kind == ASH_WORD_BACKQUOTE && part->text[0] == '`' && part->text[part->length - 1u] == '`' && ash_bash_backquote_tail(word, i + 1u);
                if (!backquoted && part->kind != ASH_WORD_PARAMETER && part->kind != ASH_WORD_ARITHMETIC)
                    return false;
                const char* command = strstr(part->text + 1u, "$(");
                const char* backquote = strchr(part->text + 1u, '`');
                if ((command != NULL && command < slash) || (backquote != NULL && backquote < slash) || strstr(part->text, "<(") != NULL || strstr(part->text, ">(") != NULL)
                    return false;
            }
        }
        if (slash != NULL) {
            *end = i;
            *offset = (size_t)(slash - part->text);
            return true;
        }
    }
    *end = word->count;
    *offset = 0u;
    return true;
}

static bool ash_leading_tilde(struct ash_shell* shell, const struct ash_word* word, bool mixed, struct ash_tilde_prefix* prefix) {
    *prefix = (struct ash_tilde_prefix){0};
    const struct ash_word_part* part = &word->parts[0];
    size_t end = 0u, offset = 0u;
    bool component = ash_shell_policy_is_bash(&shell->policy) && ash_bash_colon_component(word, mixed, &end, &offset);
    if (!ash_tilde_prefix_expand(shell, part, word->count == 1u, component, prefix))
        return false;
    if (!component || prefix->value == NULL || prefix->length == part->length || part->text[prefix->length] != ':')
        return true;
    /* An unresolved login leaves glob characters in the original word active. */
    if (prefix->owned != NULL && prefix->length == prefix->value_length && memcmp(part->text, prefix->owned, prefix->length) == 0) {
        free(prefix->owned);
        *prefix = (struct ash_tilde_prefix){0};
        return true;
    }
    /* Protect the component spelling without evaluating its embedded parts. */
    struct bx_text_buffer joined = {0};
    bool ok = ash_expansion_append_span(shell, &joined, prefix->value, prefix->value_length);
    for (size_t i = 0u; ok && i < word->count && i <= end; i++) {
        size_t begin = i == 0u ? prefix->length : 0u;
        size_t limit = i == end ? offset : word->parts[i].length;
        ok = ash_expansion_append_span(shell, &joined, word->parts[i].text + begin, limit - begin);
    }
    free(prefix->owned);
    if (!ok) {
        bx_text_buffer_destroy(&joined);
        *prefix = (struct ash_tilde_prefix){0};
        return false;
    }
    *prefix = (struct ash_tilde_prefix){.owned = joined.data, .value = joined.data, .value_length = joined.length, .next_part = end, .length = offset};
    return true;
}

enum ash_parameter_selection_kind {
    ASH_PARAMETER_UNMODIFIED,
    ASH_PARAMETER_SELECTED_VALUE,
    ASH_PARAMETER_SELECTED_WORD,
    ASH_PARAMETER_NO_FIELDS,
};

enum ash_operand_action {
    ASH_OPERAND_SUBSTITUTE,
    ASH_OPERAND_ASSIGN,
    ASH_OPERAND_ERROR,
    ASH_OPERAND_ARITHMETIC,
    ASH_OPERAND_REMOVE_PREFIX,
    ASH_OPERAND_REMOVE_SUFFIX,
};

struct ash_parameter_selection {
    enum ash_parameter_selection_kind kind;
    struct bx_text_buffer value;
    struct ash_word word;
    const char* target_name;
    size_t target_length;
    enum ash_operand_action action;
    const char* error_default;
    bool longest;
    bool result_quoted;
};

static void ash_parameter_selection_destroy(struct ash_parameter_selection* selection) {
    bx_text_buffer_destroy(&selection->value);
    ash_word_destroy(&selection->word);
}

static bool ash_parameter_operand_word(struct ash_shell* shell, const struct ash_word_part* part, size_t operand_position, enum ash_operand_action action, struct ash_word* word);

static bool ash_parameter_reference_state(const struct ash_shell* shell, const char* input, const struct ash_parameter_reference* reference, bool* null) {
    const char* name = input + reference->start;
    const char* value;
    if (reference->numbered) {
        uintmax_t index;
        if (ash_parameter_index(name, reference->end - reference->start, &index)) {
            value = ash_positional(shell, index);
        }
        else {
            value = ash_shell_policy_valid(&shell->policy) && ash_shell_policy_is_bash(&shell->policy) ? ash_positional(shell, (unsigned int)(name[0] - '0')) : NULL;
        }
    }
    else if (reference->special) {
        *null = false;
        if (name[0] == '!') {
            return shell->last_async_pid > 0;
        }
        if (name[0] == '-') {
            char letters[16];
            ash_shell_option_letters(shell, letters, sizeof(letters));
            *null = letters[0] == '\0';
        }
        return true;
    }
    else {
        value = ash_var_get_len(shell, name, reference->end - reference->start);
    }
    *null = value != NULL && value[0] == '\0';
    return value != NULL;
}

/* A Bash alternative protects the positional bytes of unquoted $@ when
 * the IFS join character exists and differs from its space separator. */
static bool ash_operand_at_protects_members(const char* ifs) {
    return ifs != NULL && *ifs != '\0' && *ifs != ' ';
}

enum ash_list_context { ASH_LIST_ARGUMENT, ASH_LIST_UNSPLIT, ASH_LIST_ASSIGNMENT };

/* When IFS is empty, a scalar $* concatenates its members. Unquoted
 * arguments and alternative words retain the boundaries between them. */
enum ash_star_mode { ASH_STAR_JOIN, ASH_STAR_MEMBERS, ASH_STAR_DECLARATION };

static bool ash_star_is_null(const struct ash_positional_frame* args, const char* ifs, bool quoted, enum ash_list_context context, enum ash_star_mode mode) {
    bool empty_ifs = ifs != NULL && *ifs == '\0';
    if (args->count == 1u) {
        /* Unquoted assignment values protect an empty member when there is
         * a join character. Declarations do this only for an explicit IFS. */
        return args->values[0][0] == '\0' && (quoted || context != ASH_LIST_ASSIGNMENT || empty_ifs || (mode == ASH_STAR_DECLARATION && ifs == NULL));
    }
    if (!empty_ifs || (!quoted && mode != ASH_STAR_JOIN))
        return false;
    for (size_t i = 0u; i < args->count; i++) {
        if (args->values[i][0] != '\0')
            return false;
    }
    return true;
}

static bool ash_select_parameter_operand(struct ash_shell* shell,
                                         enum ash_list_context list_context,
                                         enum ash_star_mode star_mode,
                                         const struct ash_word_part** effective,
                                         struct ash_word_part* view,
                                         struct ash_parameter_selection* selection) {
    const struct ash_word_part* part = *effective;
    *selection = (struct ash_parameter_selection){0};
    struct ash_parameter_reference reference;
    if (part->kind != ASH_WORD_PARAMETER || !ash_parameter_reference_parse(part->text, &reference) || reference.measure) {
        return true;
    }
    if (reference.indexed)
        return true;
    size_t position = reference.end;
    char removal = part->text[position];
    if (removal == '#' || removal == '%') {
        char parameter = part->text[reference.start];
        if (part->length == 0u || part->text[part->length - 1u] != '}' ||
            (reference.special && (parameter == '@' || parameter == '*' || (parameter == '#' && !ash_shell_policy_is_bash(&shell->policy))))) {
            return ash_expansion_bad_substitution(shell, part->text);
        }
        selection->kind = ASH_PARAMETER_SELECTED_WORD;
        selection->action = removal == '#' ? ASH_OPERAND_REMOVE_PREFIX : ASH_OPERAND_REMOVE_SUFFIX;
        selection->longest = part->text[position + 1u] == removal;
        selection->result_quoted = ash_word_part_is_quoted(part);
        if (!ash_append_parameter_reference(shell, part->text, &reference, &selection->value) ||
            !ash_parameter_operand_word(shell, part, position + (selection->longest ? 2u : 1u), selection->action, &selection->word)) {
            ash_parameter_selection_destroy(selection);
            return false;
        }
        return true;
    }
    bool colon = part->text[position] == ':';
    position += colon ? 1u : 0u;
    char operator = part->text[position];
    if (operator != '-' && operator != '+' && operator != '=' && operator != '?') {
        return true;
    }
    char parameter = part->text[reference.start];
    bool list = reference.special && (parameter == '@' || parameter == '*');
    if (part->length == 0u || part->text[part->length - 1u] != '}' || (list && (!ash_shell_policy_is_bash(&shell->policy) || operator == '='))) {
        return ash_expansion_bad_substitution(shell, part->text);
    }
    bool missing;
    bool empty_list = false;
    if (list) {
        const struct ash_positional_frame* args = ash_scope_positionals(shell);
        empty_list = args == NULL || args->count == 0u;
        missing = empty_list;
        if (!missing && colon && parameter == '*') {
            missing = ash_star_is_null(args, ash_var_get(shell, "IFS"), ash_word_part_is_quoted(part), list_context, star_mode);
        }
        /* An unquoted assignment protects even an empty member. Unsplittable
         * words also protect it when the IFS join character is not space. */
        else if (!missing && colon && args->count == 1u && args->values[0][0] == '\0') {
            missing = ash_word_part_is_quoted(part) || list_context == ASH_LIST_ARGUMENT || (list_context == ASH_LIST_UNSPLIT && !ash_operand_at_protects_members(ash_var_get(shell, "IFS")));
        }
    }
    else {
        bool null;
        bool set = ash_parameter_reference_state(shell, part->text, &reference, &null);
        missing = !set || (colon && null);
    }
    bool use_word = operator == '+' ? !missing : missing;
    if (use_word) {
        if (operator == '=' && (reference.numbered || reference.special)) {
            return ash_expansion_bad_substitution(shell, part->text);
        }
        selection->kind = ASH_PARAMETER_SELECTED_WORD;
        selection->result_quoted = ash_word_part_is_quoted(part);
        if (operator == '=' || operator == '?') {
            selection->action = operator == '=' ? ASH_OPERAND_ASSIGN : ASH_OPERAND_ERROR;
            if (operator == '?' && position + 1u == part->length - 1u) {
                selection->error_default = colon ? "parameter is unset or null" : "parameter is unset";
            }
            selection->target_name = part->text + reference.start;
            selection->target_length = reference.end - reference.start;
        }
        if (!ash_parameter_operand_word(shell, part, position + 1u, selection->action, &selection->word)) {
            ash_parameter_selection_destroy(selection);
            return false;
        }
        return true;
    }
    if (operator == '+') {
        selection->kind = empty_list && parameter == '@' ? ASH_PARAMETER_NO_FIELDS : ASH_PARAMETER_SELECTED_VALUE;
        return true;
    }
    if (list) {
        /* Substitute the list itself. Leave joining or field emission to
         * the caller, including when an error operand was not needed. */
        *view = (struct ash_word_part){.kind = ASH_WORD_PARAMETER, .quote = part->quote, .location = part->location, .text = parameter == '@' ? "${@}" : "${*}", .length = 4u};
        *effective = view;
        return true;
    }
    selection->kind = ASH_PARAMETER_SELECTED_VALUE;
    if (!ash_append_parameter_reference(shell, part->text, &reference, &selection->value)) {
        ash_parameter_selection_destroy(selection);
        return false;
    }
    return true;
}

struct ash_expansion_component {
    struct bx_text_buffer text;
    bool split;
    bool keep_spaces;
    bool space_prefix; /* Unprotected separator before a member of unquoted $@. */
    bool quoted;
    bool new_field;
    size_t joined_end;
    size_t opening_operand_end;
    size_t ending_operand_width;
};

struct ash_expansion_components {
    struct ash_expansion_component* values;
    /* Unquoted $@ uses the final IFS, or space if it is empty. A $* seen
     * under empty IFS requires space even if a later part assigns IFS. */
    enum { ASH_WORD_SPLIT_IFS, ASH_WORD_SPLIT_IFS_OR_SPACE, ASH_WORD_SPLIT_SPACE } split_mode;
    size_t count;
    size_t capacity;
};

static void ash_expansion_components_destroy(struct ash_expansion_components* components) {
    for (size_t i = 0u; i < components->count; i++) {
        bx_text_buffer_destroy(&components->values[i].text);
    }
    free(components->values);
}

static bool ash_expansion_components_push(struct ash_shell* shell, struct ash_expansion_components* components, struct bx_text_buffer* text, bool split, bool quoted, bool new_field) {
    if (components->count == components->capacity) {
        size_t capacity = components->capacity == 0u ? 4u : components->capacity * 2u;
        if (capacity < components->capacity || capacity > SIZE_MAX / sizeof(*components->values)) {
            return ash_expansion_oom(shell);
        }
        struct ash_expansion_component* grown = realloc(components->values, capacity * sizeof(*grown));
        if (grown == NULL) {
            return ash_expansion_oom(shell);
        }
        components->values = grown;
        components->capacity = capacity;
    }
    /* Retain the existing per-segment C-string policy for decoded NULs. */
    text->length = strnlen(text->data != NULL ? text->data : "", text->length);
    /* Positional splitting preserves member and scalar spaces expanded
     * under empty IFS, not the separators introduced between members. */
    bool keep_spaces = false;
    if (split && text->length != 0u && ash_shell_policy_is_bash(&shell->policy) && memchr(text->data, ' ', text->length) != NULL) {
        const char* ifs = ash_var_get(shell, "IFS");
        keep_spaces = ifs != NULL && *ifs == '\0';
    }
    components->values[components->count++] = (struct ash_expansion_component){.text = *text, .split = split, .keep_spaces = keep_spaces, .quoted = quoted, .new_field = new_field};
    *text = (struct bx_text_buffer){0};
    return true;
}

static bool ash_split_components(struct ash_shell* shell, const struct ash_expansion_components* components, struct ash_expanded_fields* fields, struct ash_expanded_fields* patterns);

/* A private pattern or diagnostic has its own word semantics even inside a
 * heredoc. Nested assignments inherit the word context, not its destination. */
enum ash_operand_word_context { ASH_WORD_CALLER, ASH_WORD_MESSAGE, ASH_WORD_PATTERN, ASH_WORD_NESTED };

struct ash_operand_frame {
    const struct ash_word* borrowed;
    struct ash_word owned;
    size_t index;
    size_t tilde_length;
    struct ash_word tilde_suffix; /* Re-lexed tail of one partially consumed substitution. */
    size_t suffix_index;
    bool entered;
    bool colon_tildes;
    bool value_started;
    bool tilde_position;
    bool operand;
    size_t component_start;
    bool split_at;
    bool quoted_at;
    bool keep_at_fields;
    bool trim_field_edges;
    bool document_at;
    bool result_quoted;
    /* Targets borrow the suspended parent word's spelling. */
    const char* target_name;
    size_t target_length;
    enum ash_operand_action action;
    const char* error_default;
    /* Innermost active private capture for this frame, or SIZE_MAX to emit. */
    size_t capture_index;
    struct bx_text_buffer capture;
    struct ash_expansion_components message;
    enum ash_operand_word_context word_context;
    enum ash_list_context list_context;
    bool capture_escape;
    struct bx_text_buffer snapshot;
    bool longest;
};

static bool ash_bash_assignment_tildes(const struct ash_shell* shell, const struct ash_word* word) {
    return ash_shell_policy_is_bash(&shell->policy) && !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX) && ash_word_is_assignment(word);
}

/* Exactly one destination: scalar, encoded comparison pattern, or fields. */
struct ash_assignment_output {
    struct bx_text_buffer* buffer;
    struct ash_expansion_components* components;
    struct ash_match_cursor* match;
    enum ash_expansion_context context;
};

static bool ash_assignment_span(struct ash_shell* shell, const struct ash_assignment_output* output, const char* text, size_t length, bool quoted) {
    if (length == 0u && !quoted)
        return true;
    if (output->match != NULL)
        return ash_append_match_span(shell, output->buffer, text, length, quoted, output->context, output->match);
    if (output->buffer != NULL)
        return ash_expansion_append_span(shell, output->buffer, text, length);
    struct bx_text_buffer span = {0};
    bool ok = ash_expansion_append_span(shell, &span, text, length) && ash_expansion_components_push(shell, output->components, &span, false, quoted, false);
    bx_text_buffer_destroy(&span);
    return ok;
}

static bool ash_expand_assignment_text(struct ash_shell* shell, struct ash_operand_frame* frame, const struct ash_word_part* part, bool word_end, const struct ash_assignment_output* output) {
    struct ash_word_part remainder = *part;
    size_t start = 0u;
    if (!frame->value_started) {
        const char* equal = memchr(remainder.text, '=', remainder.length);
        size_t length = equal != NULL ? (size_t)(equal - remainder.text) + 1u : remainder.length;
        remainder.text += length;
        remainder.length -= length;
        frame->value_started = equal != NULL;
        frame->tilde_position = equal != NULL;
    }
    while (remainder.length != 0u) {
        if (frame->tilde_position && remainder.text[0] == '~') {
            struct ash_tilde_prefix prefix;
            if (!ash_tilde_prefix_expand(shell, &remainder, word_end, true, &prefix))
                return false;
            if (prefix.value != NULL) {
                size_t position = part->length - remainder.length;
                bool appended = ash_assignment_span(shell, output, part->text + start, position - start, false) && ash_assignment_span(shell, output, prefix.value, prefix.value_length, true);
                free(prefix.owned);
                if (!appended)
                    return false;
                start = position + prefix.length;
                remainder.text += prefix.length;
                remainder.length -= prefix.length;
            }
        }
        const char* colon = memchr(remainder.text, ':', remainder.length);
        size_t length = colon != NULL ? (size_t)(colon - remainder.text) + 1u : remainder.length;
        remainder.text += length;
        remainder.length -= length;
        frame->tilde_position = colon != NULL;
    }
    return ash_assignment_span(shell, output, part->text + start, part->length - start, false);
}

struct ash_operand_frames {
    struct ash_operand_frame* values;
    size_t count;
    size_t capacity;
    struct ash_operand_frame inline_values[8];
};

enum ash_tilde_positions { ASH_TILDE_LEADING, ASH_TILDE_AFTER_EQUALS, ASH_TILDE_IN_VALUE };

static void ash_operand_start_tildes(struct ash_operand_frame* frame, enum ash_tilde_positions positions) {
    frame->colon_tildes = positions != ASH_TILDE_LEADING;
    frame->value_started = frame->tilde_position = positions == ASH_TILDE_IN_VALUE;
}

static void ash_operand_frames_init(struct ash_operand_frames* frames, const struct ash_word* word, enum ash_tilde_positions positions, enum ash_list_context list_context) {
    *frames = (struct ash_operand_frames){.values = frames->inline_values, .count = 1u, .capacity = sizeof(frames->inline_values) / sizeof(frames->inline_values[0])};
    frames->values[0] = (struct ash_operand_frame){.borrowed = word, .capture_index = SIZE_MAX, .list_context = list_context};
    ash_operand_start_tildes(&frames->values[0], positions);
}

static void ash_operand_frames_pop(struct ash_operand_frames* frames) {
    struct ash_operand_frame* frame = &frames->values[--frames->count];
    ash_word_destroy(&frame->tilde_suffix);
    ash_word_destroy(&frame->owned);
    ash_expansion_components_destroy(&frame->message);
    bx_text_buffer_destroy(&frame->capture);
    bx_text_buffer_destroy(&frame->snapshot);
}

static void ash_operand_frames_destroy(struct ash_operand_frames* frames) {
    while (frames->count != 0u) {
        ash_operand_frames_pop(frames);
    }
    if (frames->values != frames->inline_values) {
        free(frames->values);
    }
    *frames = (struct ash_operand_frames){0};
}

static bool ash_operand_frames_push(struct ash_shell* shell, struct ash_operand_frames* frames, struct ash_parameter_selection* selection) {
    if (frames->count == frames->capacity) {
        size_t capacity = frames->capacity * 2u;
        if (capacity < frames->capacity || capacity > SIZE_MAX / sizeof(*frames->values)) {
            return ash_expansion_oom(shell);
        }
        struct ash_operand_frame* grown;
        if (frames->values == frames->inline_values) {
            grown = malloc(capacity * sizeof(*grown));
            if (grown != NULL) {
                memcpy(grown, frames->values, frames->count * sizeof(*grown));
            }
        }
        else {
            grown = realloc(frames->values, capacity * sizeof(*grown));
        }
        if (grown == NULL) {
            return ash_expansion_oom(shell);
        }
        frames->values = grown;
        frames->capacity = capacity;
    }
    const struct ash_operand_frame* parent = &frames->values[frames->count - 1u];
    size_t capture_index = selection->action != ASH_OPERAND_SUBSTITUTE ? frames->count : parent->capture_index;
    enum ash_operand_word_context context = parent->word_context == ASH_WORD_CALLER ? ASH_WORD_CALLER : ASH_WORD_NESTED;
    if (selection->action == ASH_OPERAND_REMOVE_PREFIX || selection->action == ASH_OPERAND_REMOVE_SUFFIX)
        context = ASH_WORD_PATTERN;
    else if (selection->action == ASH_OPERAND_ERROR && selection->error_default == NULL && (ash_shell_expansion_lexer_options(shell).flags & ASH_LEXER_BASH_EXPANSION_QUOTES) != 0u)
        context = ASH_WORD_MESSAGE;
    enum ash_list_context list_context = ASH_LIST_UNSPLIT;
    if (selection->action == ASH_OPERAND_ASSIGN || (selection->action == ASH_OPERAND_SUBSTITUTE && parent->list_context == ASH_LIST_ASSIGNMENT))
        list_context = ASH_LIST_ASSIGNMENT;
    else if (selection->action == ASH_OPERAND_ERROR)
        list_context = ASH_LIST_ARGUMENT;
    frames->values[frames->count++] = (struct ash_operand_frame){
        .owned = selection->word,
        .operand = true,
        .target_name = selection->target_name,
        .target_length = selection->target_length,
        .action = selection->action,
        .error_default = selection->error_default,
        .word_context = context,
        .list_context = list_context,
        .capture_index = capture_index,
        .snapshot = selection->value,
        .longest = selection->longest,
        .result_quoted = selection->result_quoted,
    };
    selection->word = (struct ash_word){0};
    selection->value = (struct bx_text_buffer){0};
    return true;
}

static bool ash_operand_frames_push_arithmetic(struct ash_shell* shell, struct ash_operand_frames* frames, const struct ash_word_part* part) {
    if (part->length < 5u || memcmp(part->text, "$((", 3u) != 0 || memcmp(part->text + part->length - 2u, "))", 2u) != 0) {
        ash_diag_expansion(shell, "arithmetic: invalid expansion");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    const char* source = part->raw_source != NULL ? part->raw_source : part->text;
    size_t length = part->raw_source != NULL ? part->raw_length : part->length;
    size_t position = 0u;
    for (size_t i = 0u; i < 3u; i++) {
        while (length - position >= 2u && source[position] == '\\' && source[position + 1u] == '\n') {
            position += 2u;
        }
        if (position == length || source[position++] != "$(("[i]) {
            ash_diag_expansion(shell, "arithmetic: invalid expansion");
            return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
        }
    }
    size_t end = length;
    for (size_t i = 0u; i < 2u; i++) {
        while (end >= 2u && source[end - 2u] == '\\' && source[end - 1u] == '\n') {
            end -= 2u;
        }
        if (end == 0u || source[--end] != ')') {
            ash_diag_expansion(shell, "arithmetic: invalid expansion");
            return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
        }
    }
    if (end < position) {
        ash_diag_expansion(shell, "arithmetic: invalid expansion");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    struct ash_source_location origin = part->location;
    if (ash_source_location_is_none(&origin)) {
        origin = (struct ash_source_location){.source = "<arithmetic>", .line = 1u, .column = 1u};
    }
    if (!ash_source_location_valid(&origin) || length > SIZE_MAX - origin.offset) {
        ash_diag_expansion(shell, "arithmetic operand source position overflow");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    struct ash_lexer lexer;
    ash_lexer_init_at(&lexer, origin, source, position);
    lexer.options = ash_shell_expansion_lexer_options(shell);
    lexer.word_source = part->word_source;
    lexer.here_document_strip_tabs = part->here_document_strip_tabs;
    if (!ash_lexer_discard_remaining(&lexer)) {
        ash_diag_expansion(shell, "arithmetic operand source position overflow");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    lexer.length = end;
    struct ash_parameter_selection selection = {.action = ASH_OPERAND_ARITHMETIC};
    bool expanded = ash_lexer_scan_expansion_string(&lexer, &selection.word, ASH_QUOTE_DOUBLE) == ASH_LEXER_TOKEN;
    if (!expanded) {
        if (lexer.error != NULL && strcmp(lexer.error, "out of memory") == 0) {
            (void)ash_expansion_oom(shell);
        }
        else {
            ash_diag_parse(shell, lexer.error_location, "%s", lexer.error != NULL ? lexer.error : "invalid arithmetic operand");
            (void)ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
        }
    }
    else {
        expanded = ash_operand_frames_push(shell, frames, &selection);
        if (expanded) {
            frames->values[frames->count - 1u].result_quoted = ash_word_part_is_quoted(part);
        }
    }
    ash_parameter_selection_destroy(&selection);
    return expanded;
}

static bool ash_operand_capture(struct ash_shell* shell, struct ash_operand_frames* frames, const char* text, size_t length, bool quoted) {
    size_t index = frames->values[frames->count - 1u].capture_index;
    if (index == SIZE_MAX) {
        return true;
    }
    struct ash_operand_frame* owner = &frames->values[index];
    if (owner->word_context == ASH_WORD_MESSAGE) {
        struct bx_text_buffer value = {0};
        bool ok = ash_expansion_append_span(shell, &value, text, length) && ash_expansion_components_push(shell, &owner->message, &value, !quoted, quoted, false);
        bx_text_buffer_destroy(&value);
        return ok;
    }
    if (length == 0u)
        return true;
    if (owner->word_context == ASH_WORD_PATTERN) {
        return ash_append_pattern_span(shell, &owner->capture, text, length, quoted, ASH_PATTERN_PARAMETER_REMOVE, &owner->capture_escape);
    }
    return ash_expansion_append_span(shell, &owner->capture, text, length);
}

struct ash_operand_completion {
    char number[sizeof(long) * CHAR_BIT + 2u];
    const char* text;
    size_t length;
    struct bx_text_buffer owned;
    bool produced;
    bool quoted;
};

static bool ash_parameter_remove_match(struct ash_shell* shell, struct ash_operand_frame* frame, struct ash_operand_completion* completion);

static bool ash_operand_frames_complete(struct ash_shell* shell, struct ash_operand_frames* frames, struct ash_operand_completion* completion) {
    *completion = (struct ash_operand_completion){0};
    struct ash_operand_frame* frame = &frames->values[frames->count - 1u];
    if (frame->action == ASH_OPERAND_ARITHMETIC) {
        struct ash_arithmetic_error error;
        long number;
        const char* expression = frame->capture.data != NULL ? frame->capture.data : "";
        if (!ash_arithmetic_evaluate(shell, expression, frame->capture.length, &number, &error)) {
            if (error.reported) {
                return ash_expansion_infrastructure_failure(shell);
            }
            if (error.nounset) {
                return ash_expansion_unbound_parameter(shell, error.name, error.name_length);
            }
            if (error.name != NULL) {
                ash_diag_parameter_error(shell, error.name, error.name_length, error.message);
            }
            else {
                ash_diag_expansion(shell, "arithmetic: %s", error.message);
            }
            return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
        }
        snprintf(completion->number, sizeof(completion->number), "%ld", number);
        completion->text = completion->number;
        completion->length = strlen(completion->text);
        completion->produced = true;
        completion->quoted = frame->result_quoted;
        ash_operand_frames_pop(frames);
        return ash_operand_capture(shell, frames, completion->text, completion->length, completion->quoted);
    }
    if (frame->action == ASH_OPERAND_REMOVE_PREFIX || frame->action == ASH_OPERAND_REMOVE_SUFFIX) {
        if (!ash_parameter_remove_match(shell, frame, completion)) {
            return false;
        }
        ash_operand_frames_pop(frames);
        return ash_operand_capture(shell, frames, completion->text, completion->length, completion->quoted);
    }
    if (frame->action == ASH_OPERAND_ERROR) {
        if (frame->word_context == ASH_WORD_MESSAGE) {
            struct ash_expanded_fields fields = {0};
            bool ok = ash_split_components(shell, &frame->message, &fields, NULL);
            for (size_t i = 0u; ok && i < fields.count; i++) {
                ok = (i == 0u || ash_expansion_append_char(shell, &frame->capture, ' ')) && ash_expansion_append_text(shell, &frame->capture, fields.values[i]);
            }
            ash_expanded_fields_destroy(&fields);
            if (!ok)
                return false;
        }
        const char* message = frame->error_default != NULL ? frame->error_default : (frame->capture.data != NULL ? frame->capture.data : "");
        ash_diag_parameter_error(shell, frame->target_name, frame->target_length, message);
        return ash_expansion_fail(shell, !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_INTERACTIVE));
    }
    if (frame->action == ASH_OPERAND_ASSIGN) {
        const char* value = frame->capture.data != NULL ? frame->capture.data : "";
        if (!ash_var_assign_parameter(shell, frame->target_name, frame->target_length, value)) {
            return ash_expansion_infrastructure_failure(shell);
        }
        /* Substitute the assigned value, not the operand's quoted spans. */
        completion->owned = frame->capture;
        frame->capture = (struct bx_text_buffer){0};
        completion->text = completion->owned.data != NULL ? completion->owned.data : "";
        completion->length = completion->owned.length;
        completion->produced = true;
        completion->quoted = frame->result_quoted;
        ash_operand_frames_pop(frames);
        return ash_operand_capture(shell, frames, completion->text, completion->length, completion->quoted);
    }
    ash_operand_frames_pop(frames);
    return true;
}

static enum ash_star_mode ash_operand_star_mode(const struct ash_operand_frame* frame, bool declaration) {
    if (frame->operand)
        return frame->action == ASH_OPERAND_SUBSTITUTE || frame->action == ASH_OPERAND_ERROR ? ASH_STAR_MEMBERS : ASH_STAR_JOIN;
    if (declaration)
        return ASH_STAR_DECLARATION;
    return frame->list_context == ASH_LIST_ARGUMENT ? ASH_STAR_MEMBERS : ASH_STAR_JOIN;
}

static const struct ash_word* ash_operand_frame_word(const struct ash_operand_frame* frame) {
    return frame->borrowed != NULL ? frame->borrowed : &frame->owned;
}

static bool ash_operand_leading_tilde(struct ash_shell* shell, struct ash_operand_frames* frames, const struct ash_word* word, bool ordinary, struct ash_tilde_prefix* prefix) {
    struct ash_operand_frame* frame = &frames->values[frames->count - 1u];
    if (frame->colon_tildes || word->count == 0u)
        return true;
    /* In ${v:=word}, ':' can end a leading Bash tilde prefix, but does not
     * protect what follows or introduce a second prefix in the operand. */
    if ((ordinary || frame->word_context != ASH_WORD_CALLER) && frame->action == ASH_OPERAND_ASSIGN && !frame->result_quoted && ash_shell_policy_is_bash(&shell->policy))
        return ash_tilde_prefix_expand(shell, &word->parts[0], word->count == 1u, true, prefix);
    bool mixed = ordinary;
    if (frame->capture_index != SIZE_MAX) {
        enum ash_operand_word_context destination = frames->values[frame->capture_index].word_context;
        mixed = destination == ASH_WORD_MESSAGE || destination == ASH_WORD_PATTERN;
    }
    if (!ash_leading_tilde(shell, word, mixed, prefix))
        return false;
    if (prefix->length != 0u && word->parts[prefix->next_part].kind != ASH_WORD_TEXT) {
        const struct ash_word_part* part = &word->parts[prefix->next_part];
        if (!ash_scan_operand_span(shell, part, prefix->length, part->length, ASH_OPERAND_UNQUOTED, &frame->tilde_suffix)) {
            free(prefix->owned);
            return false;
        }
        prefix->length = 0u;
    }
    return true;
}

/* Resume the original word once the parts from the slash onward are spent. */
static const struct ash_word_part* ash_operand_next_part(struct ash_shell* shell, struct ash_operand_frame* frame, const struct ash_word* word, struct ash_word_part* suffix) {
    if (frame->suffix_index < frame->tilde_suffix.count) {
        const struct ash_word_part* part = &frame->tilde_suffix.parts[frame->suffix_index++];
        if (frame->suffix_index == frame->tilde_suffix.count) {
            bool backquoted = word->parts[frame->index++].kind == ASH_WORD_BACKQUOTE;
            if (backquoted && frame->index < word->count) {
                ash_diag_unmatched_backquote(shell, word, frame->index);
                (void)ash_expansion_fail(shell, false);
                return NULL;
            }
        }
        return part;
    }
    const struct ash_word_part* part = &word->parts[frame->index++];
    if (frame->tilde_length == 0u)
        return part;
    *suffix = *part;
    suffix->text += frame->tilde_length;
    suffix->length -= frame->tilde_length;
    frame->tilde_length = 0u;
    return suffix;
}

static bool ash_expansion_refresh_state(struct ash_shell* shell) {
    if (!ash_vars_publish_pending(shell)) {
        return ash_expansion_infrastructure_failure(shell);
    }
    int error = ash_locale_refresh(shell);
    if (error != 0) {
        ash_exec_error(shell, "locale", error);
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    return true;
}

bool ash_expand_positional_snapshot(struct ash_shell* shell, struct ash_positional_frame* output) {
    *output = (struct ash_positional_frame){0};
    if (!ash_expansion_refresh_state(shell)) {
        return false;
    }
    return ash_positional_frame_copy(output, ash_scope_positionals(shell)) || ash_expansion_oom(shell);
}

/* Error words report fields, without pathname expansion. Keep source text
 * literal, but split an unquoted selected substitution, including its text. */
static bool ash_operand_expand_part(struct ash_shell* shell,
                                    struct ash_operand_frames* frames,
                                    const struct ash_word_part* part,
                                    bool literal,
                                    bool preserve_star_members,
                                    struct bx_text_buffer* component,
                                    int* status) {
    struct ash_operand_frame* frame = &frames->values[frames->count - 1u];
    struct ash_operand_frame* owner = frame->capture_index == SIZE_MAX ? NULL : &frames->values[frame->capture_index];
    bool message = owner != NULL && owner->word_context == ASH_WORD_MESSAGE;
    bool quoted = ash_word_part_is_quoted(part);
    bool at = message && ash_word_part_is_parameter(part, '@');
    if (at && quoted) {
        const struct ash_positional_frame* args = ash_scope_positionals(shell);
        if (args == NULL || args->count == 0u)
            return true;
    }
    if (message && !quoted && (at || ash_word_part_is_parameter(part, '*'))) {
        const char* ifs = ash_var_get(shell, "IFS");
        if (ifs != NULL && *ifs == '\0') {
            const struct ash_positional_frame* args = ash_scope_positionals(shell);
            bool separate = false;
            for (size_t i = 0u; args != NULL && i < args->count; i++) {
                if (!at && owner != frame && !args->values[i][0])
                    continue;
                if (!ash_expansion_append_text(shell, component, args->values[i]) || !ash_expansion_components_push(shell, &owner->message, component, false, false, separate))
                    return false;
                separate = true;
            }
            return true;
        }
        /* A selected default word scalarizes $@ with spaces. Bash protects
         * that value when its separator differs from the IFS join byte. */
        bool nested_at = at && frame != owner;
        if (!ash_append_positionals_joined(shell, nested_at ? " " : ifs, component))
            return false;
        bool split = !nested_at || !ash_operand_at_protects_members(ifs);
        return ash_expansion_components_push(shell, &owner->message, component, split, false, false);
    }
    /* These scalar operands retain positional boundaries even with empty IFS.
     * Private patterns, error words and quoted $* have their own rules. */
    if (preserve_star_members && !quoted && ash_word_part_is_parameter(part, '*') && (owner == NULL || owner->action == ASH_OPERAND_ASSIGN)) {
        const char* ifs = ash_var_get(shell, "IFS");
        if (!ash_append_positionals_joined(shell, ifs != NULL && *ifs == '\0' ? " " : ifs, component))
            return false;
        return ash_operand_capture(shell, frames, component->data, component->length, false);
    }
    if (!(literal ? ash_expansion_append_span(shell, component, part->text, part->length) : ash_expand_part(shell, part, component, status)))
        return false;
    if (message) {
        bool split = !quoted && !literal && (part->kind != ASH_WORD_TEXT || owner != frame);
        return ash_expansion_components_push(shell, &owner->message, component, split, quoted, false);
    }
    return ash_operand_capture(shell, frames, component->data, component->length, quoted);
}

/* Retain only offsets into the final scalar, never pointers into a growing
 * buffer. A later, lazily selected $@ can affect an earlier $*. */
enum ash_document_origin {
    ASH_DOCUMENT_STAR,
    ASH_DOCUMENT_BODY_TEXT,
    ASH_DOCUMENT_OPERAND_TEXT,
    ASH_DOCUMENT_OPERAND_ESCAPE,
};

struct ash_document_range {
    size_t begin;
    size_t end;
    enum ash_document_origin origin;
};

struct ash_document_split {
    struct ash_document_range* ranges;
    size_t count;
    size_t capacity;
    bool active;
};

static bool ash_document_mark(struct ash_shell* shell, struct ash_document_split* split, size_t begin, size_t end, enum ash_document_origin origin) {
    if (begin == end)
        return true;
    if (split->count != 0u && split->ranges[split->count - 1u].end == begin && split->ranges[split->count - 1u].origin == origin) {
        split->ranges[split->count - 1u].end = end;
        return true;
    }
    if (split->count == split->capacity) {
        size_t capacity = split->capacity == 0u ? 4u : split->capacity * 2u;
        if (capacity < split->capacity || capacity > SIZE_MAX / sizeof(*split->ranges))
            return ash_expansion_oom(shell);
        struct ash_document_range* ranges = realloc(split->ranges, capacity * sizeof(*ranges));
        if (ranges == NULL)
            return ash_expansion_oom(shell);
        split->ranges = ranges;
        split->capacity = capacity;
    }
    split->ranges[split->count++] = (struct ash_document_range){begin, end, origin};
    return true;
}

static bool ash_document_syntax_byte(char byte) {
    return byte != '\0' && strchr("':=<>[~", byte) != NULL;
}

/* At body level Bash protects ':' and '=' when already in IFS, and a
 * retained backslash pair when the following byte is already in IFS.
 * This quoting decision is byte-based; the final split uses characters.
 * Record gaps for those decisions now: IFS can change before the join. */
static bool ash_document_mark_body(struct ash_shell* shell, struct ash_document_split* split, const struct bx_text_buffer* text, size_t offset) {
    const char* ifs = ash_var_get(shell, "IFS");
    if (ifs == NULL)
        ifs = " \t\n";
    size_t begin = SIZE_MAX;
    mbstate_t state = {0};
    for (size_t i = 0u; i < text->length;) {
        size_t start = i;
        char c = text->data[i];
        i += ash_character_width(text->data + i, text->length - i, &state);
        bool protected = false;
        if (c == '\\' && i < text->length) {
            protected = strchr(ifs, (unsigned char)text->data[i]) != NULL;
            i += ash_character_width(text->data + i, text->length - i, &state);
        }
        else if (c == ':' || c == '=') {
            protected = strchr(ifs, c) != NULL;
        }
        else if (!ash_document_syntax_byte(c) && c != '"' && c != '$') {
            continue;
        }
        if (protected) {
            if (begin != SIZE_MAX && !ash_document_mark(shell, split, offset + begin, offset + start, ASH_DOCUMENT_BODY_TEXT))
                return false;
            begin = SIZE_MAX;
        }
        else if (begin == SIZE_MAX)
            begin = start;
    }
    return begin == SIZE_MAX || ash_document_mark(shell, split, offset + begin, offset + text->length, ASH_DOCUMENT_BODY_TEXT);
}

/* Bash joins the resulting fields with one space. Each separator consumes
 * at least one original byte, so compaction needs no second body buffer. */
static void ash_document_join(const struct ash_shell* shell, const struct ash_document_split* split, struct bx_text_buffer* body) {
    if (!split->active || split->count == 0u)
        return;
    const char* ifs = ash_var_get(shell, "IFS");
    ifs = ifs == NULL ? " \t\n" : (*ifs == '\0' ? " " : ifs);
    size_t ifs_length = strlen(ifs);
    size_t read = 0u, written = 0u;
    bool field = false, whitespace = false, leading_whitespace = false;
    for (size_t i = 0u; i < split->count; i++) {
        struct ash_document_range range = split->ranges[i];
        size_t protected = range.begin - read;
        if (protected != 0u) {
            if (whitespace)
                body->data[written++] = ' ';
            memmove(body->data + written, body->data + read, protected);
            written += protected;
            field = true;
            whitespace = false;
            leading_whitespace = false;
        }
        read = range.begin;
        bool after_backslash = false;
        mbstate_t state = {0};
        while (read < range.end) {
            const char* text = body->data + read;
            size_t remaining = range.end - read;
            /* Ordinary source text stays protected. Body ranges already
             * omit pairs protected by IFS at expansion time; test exposed
             * syntax and retained pairs against the final IFS. */
            bool body_text = range.origin == ASH_DOCUMENT_BODY_TEXT;
            bool raw = body_text || range.origin == ASH_DOCUMENT_OPERAND_TEXT;
            bool exposed = range.origin == ASH_DOCUMENT_STAR || after_backslash || ash_document_syntax_byte(*text) || (body_text && *text == '"') || (raw && (*text == '\\' || *text == '$'));
            after_backslash = raw && *text == '\\' && !after_backslash;
            size_t delimiter = exposed ? ash_ifs_delimiter_length(ifs, ifs_length, text, remaining) : 0u;
            if (delimiter != 0u) {
                if (ash_ifs_whitespace(ifs, (unsigned char)*text)) {
                    whitespace = field;
                    if (read == 0u)
                        leading_whitespace = true;
                }
                else {
                    if (!leading_whitespace)
                        body->data[written++] = ' ';
                    leading_whitespace = false;
                    field = false;
                    whitespace = false;
                }
                read += delimiter;
            }
            else {
                if (whitespace)
                    body->data[written++] = ' ';
                size_t width = ash_character_width(text, remaining, &state);
                memmove(body->data + written, text, width);
                written += width;
                read += width;
                field = true;
                leading_whitespace = false;
                whitespace = false;
            }
        }
    }
    size_t tail = body->length - read;
    if (whitespace && tail != 0u)
        body->data[written++] = ' ';
    if (!field && tail == 0u && written != 0u)
        written--;
    memmove(body->data + written, body->data + read, tail + 1u);
    body->length = written + tail;
}

static bool ash_expand_buffers(struct ash_shell* shell,
                               const struct ash_word* word,
                               struct bx_text_buffer* value,
                               struct bx_text_buffer* pattern,
                               enum ash_expansion_context context,
                               struct ash_document_split* document,
                               int* substitution_status) {
    if (!ash_expansion_refresh_state(shell)) {
        return false;
    }
    struct ash_match_cursor match = {0};
    bool literal_substitutions = context == ASH_EXPANSION_TRACE || (context == ASH_EXPANSION_PROMPT && !ash_shell_policy_allows_prompt_substitutions(&shell->policy));
    struct ash_operand_frames frames;
    bool declaration = context == ASH_EXPANSION_DECLARATION;
    bool assignment = context == ASH_EXPANSION_ASSIGNMENT || declaration;
    bool assignment_scalar = (assignment || context == ASH_EXPANSION_HERE_STRING) && ash_shell_policy_is_bash(&shell->policy);
    bool comparison = context == ASH_EXPANSION_COMPARISON || context == ASH_EXPANSION_PATTERN || context == ASH_EXPANSION_CONDITIONAL_PATTERN || context == ASH_EXPANSION_REGEX;
    enum ash_list_context list_context = assignment_scalar ? ASH_LIST_ASSIGNMENT : comparison ? ASH_LIST_UNSPLIT : ASH_LIST_ARGUMENT;
    enum ash_tilde_positions positions = ASH_TILDE_LEADING;
    if (context == ASH_EXPANSION_HERE_STRING)
        positions = ASH_TILDE_IN_VALUE;
    else if (assignment || (comparison && ash_bash_assignment_tildes(shell, word)))
        positions = ASH_TILDE_AFTER_EQUALS;
    ash_operand_frames_init(&frames, word, positions, list_context);
    struct ash_assignment_output assignment_output = {.buffer = pattern != NULL ? pattern : value, .match = pattern != NULL ? &match : NULL, .context = context};
    while (frames.count != 0u) {
        struct ash_operand_frame* frame = &frames.values[frames.count - 1u];
        const struct ash_word* active_word = ash_operand_frame_word(frame);
        struct bx_text_buffer* result_value = frame->capture_index != SIZE_MAX ? NULL : value;
        struct bx_text_buffer* result_pattern = frame->capture_index != SIZE_MAX ? NULL : pattern;
        if (!frame->entered) {
            /* Default and alternate operands inherit the value context; a
             * private pattern, arithmetic expression or error word does not. */
            if (assignment_scalar && frame->operand && frame->action == ASH_OPERAND_SUBSTITUTE && !frame->result_quoted && frame->list_context == ASH_LIST_ASSIGNMENT)
                ash_operand_start_tildes(frame, ASH_TILDE_IN_VALUE);
            struct ash_tilde_prefix prefix = {0};
            if (!ash_operand_leading_tilde(shell, &frames, active_word, comparison || assignment_scalar, &prefix)) {
                goto fail;
            }
            bool prefix_appended = prefix.value == NULL || ((result_value == NULL || ash_expansion_append_span(shell, result_value, prefix.value, prefix.value_length)) &&
                                                            (result_pattern == NULL || ash_append_match_span(shell, result_pattern, prefix.value, prefix.value_length, true, context, &match)) &&
                                                            ash_operand_capture(shell, &frames, prefix.value, prefix.value_length, true));
            free(prefix.owned);
            if (!prefix_appended) {
                goto fail;
            }
            frame->index = prefix.next_part;
            frame->tilde_length = prefix.length;
            frame->entered = true;
        }
        if (frame->index == active_word->count) {
            /* Assignment words can select $@ too; private patterns and
             * arithmetic expressions do not export their splitting context. */
            if (document != NULL && frame->document_at && (frame->action == ASH_OPERAND_SUBSTITUTE || frame->action == ASH_OPERAND_ASSIGN)) {
                if (frames.count == 1u)
                    document->active = true;
                else
                    frames.values[frames.count - 2u].document_at = true;
            }
            struct ash_operand_completion completion;
            bool appended = ash_operand_frames_complete(shell, &frames, &completion);
            if (appended && completion.produced && frames.values[frames.count - 1u].capture_index == SIZE_MAX) {
                appended = (value == NULL || ash_expansion_append_span(shell, value, completion.text, completion.length)) &&
                           (pattern == NULL || ash_append_match_span(shell, pattern, completion.text, completion.length, completion.quoted, context, &match));
            }
            bx_text_buffer_destroy(&completion.owned);
            if (!appended) {
                goto fail;
            }
            continue;
        }
        struct ash_word_part suffix;
        const struct ash_word_part* part = ash_operand_next_part(shell, frame, active_word, &suffix);
        if (part == NULL)
            goto fail;
        if (frame->colon_tildes && part->kind == ASH_WORD_TEXT && !ash_word_part_is_quoted(part)) {
            struct ash_assignment_output destination = assignment_output;
            if (frame->capture_index != SIZE_MAX)
                destination.buffer = &frames.values[frame->capture_index].capture;
            if (!ash_expand_assignment_text(shell, frame, part, frame->index == active_word->count, &destination)) {
                goto fail;
            }
            continue;
        }
        frame->tilde_position = false;
        bool literal_part = literal_substitutions && (part->kind == ASH_WORD_COMMAND_SUBSTITUTION || part->kind == ASH_WORD_BACKQUOTE || part->kind == ASH_WORD_ARITHMETIC);
        if (!literal_part && part->kind == ASH_WORD_ARITHMETIC) {
            if (!ash_operand_frames_push_arithmetic(shell, &frames, part)) {
                goto fail;
            }
            continue;
        }
        struct ash_parameter_selection selection;
        enum ash_star_mode star_mode = ash_operand_star_mode(frame, declaration);
        if (!ash_select_parameter_operand(shell, frame->list_context, star_mode, &part, &suffix, &selection)) {
            goto fail;
        }
        if (selection.kind == ASH_PARAMETER_NO_FIELDS)
            continue;
        if (selection.kind != ASH_PARAMETER_UNMODIFIED) {
            bool appended =
                selection.kind == ASH_PARAMETER_SELECTED_WORD
                    ? ash_operand_frames_push(shell, &frames, &selection)
                    : ((result_value == NULL || ash_expansion_append_span(shell, result_value, selection.value.data, selection.value.length)) &&
                       (result_pattern == NULL || ash_append_match_span(shell, result_pattern, selection.value.data, selection.value.length, ash_word_part_is_quoted(part), context, &match)) &&
                       ash_operand_capture(shell, &frames, selection.value.data, selection.value.length, ash_word_part_is_quoted(part)));
            ash_parameter_selection_destroy(&selection);
            if (!appended) {
                goto fail;
            }
            continue;
        }
        struct bx_text_buffer component;
        bx_text_buffer_init(&component);
        bool preserve_star_members = assignment_scalar && star_mode != ASH_STAR_JOIN;
        if (!ash_operand_expand_part(shell, &frames, part, literal_part, preserve_star_members, &component, substitution_status)) {
            bx_text_buffer_destroy(&component);
            goto fail;
        }

        bool appended = (result_value == NULL || ash_expansion_append_span(shell, result_value, component.data, component.length)) &&
                        (result_pattern == NULL || ash_append_match_span(shell, result_pattern, component.data, component.length, ash_word_part_is_quoted(part), context, &match));
        if (document != NULL && appended) {
            if (ash_word_part_is_parameter(part, '@'))
                frame->document_at = true;
            if (result_value != NULL) {
                size_t begin = result_value->length - component.length;
                bool literal = frame->operand && part->kind == ASH_WORD_TEXT;
                if (!frame->operand && part->kind == ASH_WORD_TEXT && part->quote != ASH_QUOTE_BACKSLASH)
                    appended = ash_document_mark_body(shell, document, &component, begin);
                else if (literal || ash_word_part_is_parameter(part, '*')) {
                    enum ash_document_origin origin = !literal ? ASH_DOCUMENT_STAR : part->quote == ASH_QUOTE_BACKSLASH ? ASH_DOCUMENT_OPERAND_ESCAPE : ASH_DOCUMENT_OPERAND_TEXT;
                    appended = ash_document_mark(shell, document, begin, result_value->length, origin);
                }
            }
        }
        bx_text_buffer_destroy(&component);
        if (!appended) {
            goto fail;
        }
    }
    ash_operand_frames_destroy(&frames);
    return true;
fail:
    ash_operand_frames_destroy(&frames);
    return false;
}

static bool ash_parameter_operand_word(struct ash_shell* shell, const struct ash_word_part* part, size_t operand_position, enum ash_operand_action action, struct ash_word* word) {
    const char* source = part->raw_source != NULL ? part->raw_source : part->text;
    size_t length = part->raw_source != NULL ? part->raw_length : part->length;
    size_t delimiter_length = part->operand_quotes.escaped_brace ? 2u : 1u;
    if (length < delimiter_length || source[length - 1u] != '}' || (part->operand_quotes.escaped_brace && source[length - 2u] != '\\')) {
        return ash_expansion_bad_substitution(shell, part->text);
    }
    size_t position = 0u;
    bool joined_header = false;
    for (size_t logical = 0u; logical < operand_position;) {
        if (position >= length - delimiter_length) {
            return ash_expansion_bad_substitution(shell, part->text);
        }
        if (source[position] == '\\' && source[position + 1u] == '\n') {
            position += 2u;
        }
        else if (source[position] == '"' || source[position] == '\\') {
            /* The parsed reference and operator contain no quoting bytes.
             * A document operand may have joined them across inner quotes. */
            joined_header = true;
            position++;
        }
        else {
            position++;
            logical++;
        }
    }
    bool bash_words = (ash_shell_expansion_lexer_options(shell).flags & ASH_LEXER_BASH_EXPANSION_QUOTES) != 0u;
    bool diagnostic = bash_words && action == ASH_OPERAND_ERROR;
    bool double_quoted = ash_word_part_is_quoted(part) && action != ASH_OPERAND_REMOVE_PREFIX && action != ASH_OPERAND_REMOVE_SUFFIX && !diagnostic;
    enum ash_operand_quote_mode mode = ASH_OPERAND_UNQUOTED;
    if (double_quoted && bash_words && !joined_header) {
        mode = ASH_OPERAND_BASH_MATCHED_SCALAR;
    }
    else if ((double_quoted || joined_header) && bash_words) {
        mode = double_quoted ? ASH_OPERAND_BASH_DOUBLE_QUOTED : ASH_OPERAND_BASH_DOCUMENT_UNQUOTED;
    }
    else if (diagnostic && part->word_source != ASH_WORD_SOURCE_COMMAND) {
        mode = ASH_OPERAND_EXPANSION_MESSAGE;
    }
    else if (double_quoted) {
        mode = part->backquote_escape_double_quote ? ASH_OPERAND_DOUBLE_QUOTED_BACKQUOTES : ASH_OPERAND_DOUBLE_QUOTED;
    }
    return ash_scan_operand_span(shell, part, position, length - delimiter_length, mode, word);
}

static bool ash_parameter_remove_match(struct ash_shell* shell, struct ash_operand_frame* frame, struct ash_operand_completion* completion) {
    struct ash_pattern pattern = {0};
    bool prefix = frame->action == ASH_OPERAND_REMOVE_PREFIX;
    size_t length = frame->snapshot.length;
    char empty[] = "";
    char* text = frame->snapshot.data != NULL ? frame->snapshot.data : empty;
    bool expanded = false;
    size_t selected = prefix ? 0u : length;
    /* An empty expanded pattern can only remove the empty string. */
    if (frame->capture.length == 0u) {
        goto complete;
    }
    const struct ash_pattern_options options = {.purpose = ASH_PATTERN_PARAMETER_REMOVE, .domain = ASH_PATTERN_STRING, .flags = ash_expansion_pattern_flags(shell, ASH_PATTERN_STRING)};
    enum ash_pattern_compile_result compiled = ash_pattern_compile(frame->capture.data, frame->capture.length, &options, &pattern);
    if (compiled != ASH_PATTERN_COMPILE_OK) {
        if (compiled == ASH_PATTERN_COMPILE_NO_MEMORY) {
            (void)ash_expansion_oom(shell);
        }
        else {
            ash_diag_expansion(shell, "invalid parameter removal pattern");
            (void)ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
        }
        goto out;
    }
    /* Only this owned snapshot is temporarily terminated for prefix matching. */
    mbstate_t state = {0};
    for (size_t position = 0u;;) {
        char saved = text[position];
        if (prefix) {
            text[position] = '\0';
        }
        enum ash_pattern_match_result match = ash_pattern_match(&pattern, text + (prefix ? 0u : position));
        text[position] = saved;
        if (match == ASH_PATTERN_MATCH_ERROR || match == ASH_PATTERN_MATCH_UNSUPPORTED) {
            if (match == ASH_PATTERN_MATCH_ERROR && errno == ENOMEM) {
                (void)ash_expansion_oom(shell);
                goto out;
            }
            ash_diag_expansion(shell, "parameter removal pattern matching failed");
            (void)ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
            goto out;
        }
        if (match == ASH_PATTERN_MATCH) {
            selected = position;
            if (prefix != frame->longest) {
                break;
            }
        }
        if (position == length) {
            break;
        }
        position += ash_character_width(text + position, length - position, &state);
    }
complete:
    completion->owned = frame->snapshot;
    frame->snapshot = (struct bx_text_buffer){0};
    completion->text = completion->owned.data != NULL ? completion->owned.data + (prefix ? selected : 0u) : "";
    completion->length = prefix ? length - selected : selected;
    completion->produced = true;
    completion->quoted = frame->result_quoted;
    expanded = true;
out:
    ash_pattern_destroy(&pattern);
    return expanded;
}

bool ash_expand(struct ash_shell* shell, const struct ash_word* word, enum ash_expansion_context context, char** output_word, int* substitution_status) {
    *output_word = NULL;
    struct bx_text_buffer output;
    bx_text_buffer_init(&output);
    bool pattern = context == ASH_EXPANSION_PATTERN || context == ASH_EXPANSION_REGEX || context == ASH_EXPANSION_CONDITIONAL_PATTERN;
    if (!ash_expand_buffers(shell, word, pattern ? NULL : &output, pattern ? &output : NULL, context, NULL, substitution_status)) {
        bx_text_buffer_destroy(&output);
        return false;
    }
    *output_word = bx_text_buffer_take(&output);
    if (*output_word == NULL) {
        bx_text_buffer_destroy(&output);
        return ash_expansion_oom(shell);
    }
    return true;
}

bool ash_expand_prompt(struct ash_shell* shell, const char* name, const char* prompt, enum ash_expansion_context context, char** output) {
    *output = NULL;
    /* Preserve literal tracing under restricted startup policy: even a
     * parameter operator in an imported prefix can assign shell state. */
    bool trace = context == ASH_EXPANSION_TRACE;
    if ((trace && !ash_shell_policy_allows_prompt_substitutions(&shell->policy)) || strpbrk(prompt, "$`\\") == NULL) {
        return true;
    }
    struct ash_lexer lexer;
    ash_lexer_init(&lexer, name, prompt, strlen(prompt));
    lexer.options = ash_shell_expansion_lexer_options(shell);
    struct ash_word word;
    enum ash_lexer_result result = ash_lexer_scan_expansion_string(&lexer, &word, ASH_QUOTE_NONE);
    bool valid = result == ASH_LEXER_TOKEN && ash_expand(shell, &word, context, output, NULL);
    if (result != ASH_LEXER_TOKEN) {
        if (lexer.error != NULL && strcmp(lexer.error, "out of memory") == 0) {
            ash_diag_oom(shell);
        }
        else {
            ash_diag(shell, "%s: %s", name, lexer.error != NULL ? lexer.error : "invalid expansion");
        }
        if (trace) {
            (void)ash_expansion_infrastructure_failure(shell);
        }
    }
    ash_word_destroy(&word);
    return valid;
}

static bool ash_expand_string_pattern(struct ash_shell* shell, const struct ash_word* word, const char* value, bool* matched, enum ash_pattern_purpose purpose) {
    *matched = false;
    char* expanded = NULL;
    if (!ash_expand(shell, word, purpose == ASH_PATTERN_CONDITIONAL ? ASH_EXPANSION_CONDITIONAL_PATTERN : ASH_EXPANSION_PATTERN, &expanded, NULL)) {
        return false;
    }
    struct ash_pattern_options options = {.purpose = purpose, .domain = ASH_PATTERN_STRING, .flags = ash_expansion_pattern_flags(shell, ASH_PATTERN_STRING)};
    if (purpose == ASH_PATTERN_CONDITIONAL)
        options.flags |= ASH_PATTERN_EXTGLOB;
    struct ash_pattern pattern = {0};
    enum ash_pattern_compile_result compiled = ash_pattern_compile(expanded, strlen(expanded), &options, &pattern);
    free(expanded);
    if (compiled != ASH_PATTERN_COMPILE_OK) {
        if (compiled == ASH_PATTERN_COMPILE_NO_MEMORY) {
            return ash_expansion_oom(shell);
        }
        ash_diag_expansion(shell, "invalid %s pattern", purpose == ASH_PATTERN_CASE ? "case" : "conditional");
        return ash_expansion_infrastructure_failure(shell);
    }
    enum ash_pattern_match_result result = ash_pattern_match(&pattern, value);
    int error = errno;
    ash_pattern_destroy(&pattern);
    if (result != ASH_PATTERN_MATCH && result != ASH_PATTERN_NO_MATCH) {
        if (result == ASH_PATTERN_MATCH_UNSUPPORTED && purpose == ASH_PATTERN_CONDITIONAL) {
            ash_diag(shell, "unsupported conditional pattern");
            return false; /* The conditional returns 2; expansion itself succeeded. */
        }
        if (result == ASH_PATTERN_MATCH_ERROR && error == ENOMEM) {
            return ash_expansion_oom(shell);
        }
        ash_diag_expansion(shell, "%s pattern matching failed", purpose == ASH_PATTERN_CASE ? "case" : "conditional");
        return ash_expansion_infrastructure_failure(shell);
    }
    *matched = result == ASH_PATTERN_MATCH;
    return true;
}

bool ash_expand_case_pattern(struct ash_shell* shell, const struct ash_word* word, const char* value, bool* matched) {
    return ash_expand_string_pattern(shell, word, value, matched, ASH_PATTERN_CASE);
}

bool ash_expand_conditional_pattern(struct ash_shell* shell, const struct ash_word* word, const char* value, bool* matched) {
    return ash_expand_string_pattern(shell, word, value, matched, ASH_PATTERN_CONDITIONAL);
}

bool ash_expand_word(
    struct ash_shell* shell,
    const struct ash_word* word,
    char** output_word,
    int* substitution_status
) {
    return ash_expand(
        shell, word, ASH_EXPANSION_WORD, output_word, substitution_status
    );
}

void ash_expanded_fields_init(struct ash_expanded_fields* fields) {
    *fields = (struct ash_expanded_fields){0};
}

bool ash_expand_here_document(struct ash_shell* shell,
                              const char* body,
                              size_t length,
                              const struct ash_source_location* location,
                              bool strip_tabs,
                              struct bx_text_buffer* output,
                              int* substitution_status) {
    bx_text_buffer_init(output);
    if (!ash_source_location_valid(location) || length > SIZE_MAX - location->offset) {
        ash_diag_expansion(shell, "here-document source position overflow");
        return ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
    }
    struct ash_lexer lexer;
    ash_lexer_init_at(&lexer, *location, body, length);
    lexer.options = ash_shell_expansion_lexer_options(shell);
    bool bash_document = (lexer.options.flags & ASH_LEXER_BASH_EXPANSION_QUOTES) != 0u;
    struct ash_word word;
    enum ash_lexer_result result = ash_lexer_scan_here_document(&lexer, &word, strip_tabs);
    bool expanded = false;
    if (result != ASH_LEXER_TOKEN) {
        if (lexer.error != NULL && strcmp(lexer.error, "out of memory") == 0) {
            (void)ash_expansion_oom(shell);
        }
        else {
            ash_diag_expansion(shell, "here-document: %s", lexer.error != NULL ? lexer.error : "invalid expansion");
            (void)ash_expansion_fail(shell, ash_shell_policy_noninteractive_posix(&shell->policy, shell->forked_execution));
        }
    }
    else {
        struct ash_document_split split = {0};
        /* Only a positional @ in the source can activate a final split.
         * Selection (including skipped operands) remains expansion-owned. */
        bool may_split = bash_document && length != 0u && memchr(body, '@', length) != NULL;
        expanded = ash_expand_buffers(shell, &word, output, NULL, ASH_EXPANSION_WORD, may_split ? &split : NULL, substitution_status);
        if (expanded)
            ash_document_join(shell, &split, output);
        free(split.ranges);
    }
    ash_word_destroy(&word);
    if (!expanded) {
        bx_text_buffer_destroy(output);
    }
    return expanded;
}

void ash_expanded_fields_destroy(struct ash_expanded_fields* fields) {
    for (size_t i = 0u; i < fields->count; i++) {
        free(fields->values[i]);
    }
    free(fields->values);
    *fields = (struct ash_expanded_fields){0};
}

static bool ash_expanded_fields_reserve(struct ash_shell* shell, struct ash_expanded_fields* fields, size_t additional) {
    const size_t maximum = SIZE_MAX / sizeof(*fields->values);
    if (additional > maximum - fields->count) {
        return ash_expansion_oom(shell);
    }
    size_t needed = fields->count + additional;
    if (needed > fields->capacity) {
        size_t capacity = fields->capacity == 0u ? 4u : (fields->capacity > maximum / 2u ? maximum : fields->capacity * 2u);
        if (capacity < needed) {
            capacity = needed;
        }
        char** values = realloc(fields->values, capacity * sizeof(*values));
        if (values == NULL) {
            return ash_expansion_oom(shell);
        }
        fields->values = values;
        fields->capacity = capacity;
    }
    return true;
}

static bool ash_expanded_fields_push_span(
    struct ash_shell* shell,
    struct ash_expanded_fields* fields,
    const char* value,
    size_t length
) {
    if (length == SIZE_MAX) {
        return ash_expansion_oom(shell);
    }
    char* copy = malloc(length + 1u);
    if (copy == NULL) {
        return ash_expansion_oom(shell);
    }
    memcpy(copy, value, length);
    copy[length] = '\0';

    if (!ash_expanded_fields_reserve(shell, fields, 1u)) {
        free(copy);
        return false;
    }
    fields->values[fields->count++] = copy;
    return true;
}

static bool ash_expanded_fields_push(
    struct ash_shell* shell,
    struct ash_expanded_fields* fields,
    const char* value
) {
    return ash_expanded_fields_push_span(
        shell,
        fields,
        value,
        strlen(value)
    );
}

struct ash_split_candidate {
    struct bx_text_buffer value;
    struct bx_text_buffer pattern;
    struct ash_pathname_syntax syntax;
    bool pattern_escape;
    bool present;
    enum { ASH_SPLIT_NONE, ASH_SPLIT_WHITE, ASH_SPLIT_NONWHITE } delimiter;
};

static bool ash_split_candidate_emit(struct ash_shell* shell, struct ash_split_candidate* candidate, struct ash_expanded_fields* fields, struct ash_expanded_fields* patterns) {
    if (candidate->present || candidate->delimiter == ASH_SPLIT_NONWHITE) {
        if (!ash_expanded_fields_push_span(shell, fields, candidate->value.data != NULL ? candidate->value.data : "", candidate->value.length) ||
            (patterns != NULL &&
             !ash_expanded_fields_push_span(shell, patterns, candidate->pattern.data != NULL ? candidate->pattern.data : "", candidate->syntax.candidate ? candidate->pattern.length : 0u))) {
            return false;
        }
    }
    bx_text_buffer_clear(&candidate->value);
    bx_text_buffer_clear(&candidate->pattern);
    candidate->syntax = (struct ash_pathname_syntax){0};
    candidate->pattern_escape = false;
    candidate->present = false;
    candidate->delimiter = ASH_SPLIT_NONE;
    return true;
}

static bool ash_split_candidate_append(struct ash_shell* shell, struct ash_split_candidate* candidate, bool pattern, const char* text, size_t length, bool quoted) {
    size_t start = candidate->pattern.length;
    if (!ash_expansion_append_span(shell, &candidate->value, text, length) ||
        (pattern && !ash_append_pattern_span(shell, &candidate->pattern, text, length, quoted, ASH_PATTERN_PATHNAME_EXPANSION, &candidate->pattern_escape))) {
        return false;
    }
    if (candidate->pattern.length > start)
        ash_pathname_scan_span(&candidate->syntax, candidate->pattern.data + start, candidate->pattern.length - start, quoted && ash_shell_policy_is_bash(&shell->policy));
    candidate->present = true;
    return true;
}

static size_t ash_component_delimiter_length(const char* ifs, size_t ifs_length, const struct ash_expansion_component* component, size_t position, bool keep_spaces) {
    const char* text = component->text.data + position;
    if (keep_spaces && *text == ' ' && !(position == 0u && component->space_prefix))
        return 0u;
    return ash_ifs_delimiter_length(ifs, ifs_length, text, component->text.length - position);
}

static bool ash_split_components(struct ash_shell* shell, const struct ash_expansion_components* components, struct ash_expanded_fields* fields, struct ash_expanded_fields* patterns) {
    const char* ifs = ash_var_get(shell, "IFS");
    if (ifs == NULL) {
        ifs = " \t\n";
    }
    else if (components->split_mode == ASH_WORD_SPLIT_SPACE || (components->split_mode == ASH_WORD_SPLIT_IFS_OR_SPACE && *ifs == '\0')) {
        ifs = " ";
    }
    size_t ifs_length = strlen(ifs);
    struct ash_split_candidate candidate = {0};
    size_t delimiter_component = 0u;
    size_t leading_end = 0u;
    enum { AT_HEAD, HEAD_WHITE, HEAD_DELIMITED } leading = AT_HEAD;
    bool ok = true;
    for (size_t i = 0u; ok && i < components->count; i++) {
        const struct ash_expansion_component* component = &components->values[i];
        if (component->opening_operand_end != 0u) {
            if (i >= leading_end)
                leading = AT_HEAD;
            if (leading_end < component->opening_operand_end)
                leading_end = component->opening_operand_end;
        }
        if (component->new_field)
            leading_end = 0u;
        if (component->new_field && !ash_split_candidate_emit(shell, &candidate, fields, patterns)) {
            ok = false;
            break;
        }
        const char* text = component->text.data != NULL ? component->text.data : "";
        size_t length = component->text.length;
        bool keep_spaces = component->keep_spaces && components->split_mode != ASH_WORD_SPLIT_IFS;
        if (!component->split || ifs_length == 0u) {
            if (length != 0u || component->quoted) {
                leading_end = 0u;
                if (candidate.delimiter != ASH_SPLIT_NONE && !ash_split_candidate_emit(shell, &candidate, fields, patterns)) {
                    ok = false;
                    break;
                }
                ok = ash_split_candidate_append(shell, &candidate, patterns != NULL, text, length, component->quoted);
            }
        }
        else {
            for (size_t position = 0u; ok && position < length;) {
                size_t delimiter = ash_component_delimiter_length(ifs, ifs_length, component, position, keep_spaces);
                if (delimiter != 0u) {
                    bool white = ash_ifs_whitespace(ifs, (unsigned char)text[position]);
                    /* Leading whitespace and one adjacent nonwhite delimiter
                     * are consumed inside the operand, not after its prefix. */
                    if (i < leading_end && (white || leading == HEAD_WHITE)) {
                        if (!white)
                            leading = HEAD_DELIMITED;
                        else if (leading == AT_HEAD)
                            leading = HEAD_WHITE;
                        position += delimiter;
                        continue;
                    }
                    leading_end = 0u;
                    if (white) {
                        if (candidate.delimiter == ASH_SPLIT_NONE) {
                            candidate.delimiter = ASH_SPLIT_WHITE;
                            delimiter_component = i;
                        }
                    }
                    else {
                        if (candidate.delimiter == ASH_SPLIT_NONWHITE)
                            ok = ash_split_candidate_emit(shell, &candidate, fields, patterns);
                        candidate.delimiter = ASH_SPLIT_NONWHITE;
                        delimiter_component = i;
                    }
                    position += delimiter;
                    continue;
                }
                leading_end = 0u;
                if (candidate.delimiter != ASH_SPLIT_NONE && !ash_split_candidate_emit(shell, &candidate, fields, patterns)) {
                    ok = false;
                    break;
                }
                size_t start = position;
                mbstate_t state = {0};
                do {
                    position += ash_character_width(text + position, length - position, &state);
                } while (position < length && ash_component_delimiter_length(ifs, ifs_length, component, position, keep_spaces) == 0u);
                ok = ash_split_candidate_append(shell, &candidate, patterns != NULL, text + start, position - start, false);
            }
        }
        /* A positional operand ends before the next piece of its enclosing
         * word. Its last delimiter finishes the last field, not the word. */
        if (candidate.delimiter != ASH_SPLIT_NONE && i - delimiter_component < component->ending_operand_width) {
            candidate.present |= candidate.delimiter == ASH_SPLIT_NONWHITE;
            candidate.delimiter = ASH_SPLIT_NONE;
        }
    }
    if (ok) {
        ok = ash_split_candidate_emit(shell, &candidate, fields, patterns);
    }
    bx_text_buffer_destroy(&candidate.value);
    bx_text_buffer_destroy(&candidate.pattern);
    return ok;
}

static bool ash_expansion_pathname_failure(
    struct ash_shell* shell,
    const char* subject,
    int error
) {
    if (error == ENOMEM) {
        return ash_expansion_oom(shell);
    }
    ash_diag(
        shell,
        "%s: pathname expansion failed: %s",
        subject,
        strerror(error)
    );
    return ash_expansion_infrastructure_failure(shell);
}

static const char* ash_pathname_sort_setting(const struct ash_shell* shell) {
    return ash_shell_policy_is_bash(&shell->policy) ? ash_var_get(shell, "GLOBSORT") : NULL;
}

static bool ash_expand_pathnames(
    struct ash_shell* shell,
    struct ash_expanded_fields* fields,
    const struct ash_expanded_fields* patterns
) {
    if (fields->count != patterns->count) {
        errno = EINVAL;
        return false;
    }

    bool nullglob = ash_shopt_enabled(&shell->shopt, ASH_SHOPT_NULLGLOB);
    const char* sort = ash_pathname_sort_setting(shell);
    struct ash_expanded_fields expanded;
    ash_expanded_fields_init(&expanded);
    for (size_t i = 0u; i < fields->count; i++) {
        /* An empty pattern marks a field with no unquoted glob syntax. */
        if (patterns->values[i][0] == '\0') {
            if (!ash_expanded_fields_push(
                    shell,
                    &expanded,
                    fields->values[i]
                )) {
                ash_expanded_fields_destroy(&expanded);
                return false;
            }
            continue;
        }

        struct ash_pathname_matches matches;
        enum ash_pathname_expansion_result result = ash_pathname_expand(patterns->values[i], ash_expansion_pattern_flags(shell, ASH_PATTERN_PATHNAME), sort, &matches);
        if (result == ASH_PATHNAME_EXPANSION_ERROR) {
            int error = errno;
            ash_expanded_fields_destroy(&expanded);
            return ash_expansion_pathname_failure(
                shell,
                fields->values[i],
                error
            );
        }
        if (result == ASH_PATHNAME_EXPANSION_NO_MATCH) {
            if (ash_shopt_enabled(&shell->shopt, ASH_SHOPT_FAILGLOB)) {
                ash_diag_expansion(shell, "no match: %s", fields->values[i]);
                ash_expanded_fields_destroy(&expanded);
                return ash_expansion_fail(shell, false);
            }
            if (!nullglob && !ash_expanded_fields_push(shell, &expanded, fields->values[i])) {
                ash_expanded_fields_destroy(&expanded);
                return false;
            }
            continue;
        }

        for (size_t j = 0u; j < matches.count; j++) {
            if (!ash_expanded_fields_push(shell, &expanded, matches.values[j])) {
                ash_pathname_matches_destroy(&matches);
                ash_expanded_fields_destroy(&expanded);
                return false;
            }
        }
        ash_pathname_matches_destroy(&matches);
    }

    ash_expanded_fields_destroy(fields);
    *fields = expanded;
    return true;
}

enum ash_redirection_expansion_result ash_expand_redirection(
    struct ash_shell* shell,
    const struct ash_word* word,
    char** output,
    int* substitution_status
) {
    *output = NULL;
    if (ash_shell_policy_is_bash(&shell->policy) && !ash_shell_policy_has(&shell->policy, ASH_SHELL_POLICY_POSIX)) {
        struct ash_expanded_fields fields;
        if (!ash_expand_argument(shell, word, &fields, substitution_status)) {
            return ASH_REDIRECTION_EXPANSION_ERROR;
        }
        if (fields.count != 1u) {
            ash_diag(shell, "ambiguous redirect");
            ash_expanded_fields_destroy(&fields);
            return ASH_REDIRECTION_EXPANSION_AMBIGUOUS;
        }
        *output = fields.values[0];
        fields.values[0] = NULL;
        ash_expanded_fields_destroy(&fields);
        return ASH_REDIRECTION_EXPANSION_OK;
    }
    bool needs_pattern = ash_shell_policy_globs_redirections(&shell->policy, shell->forked_execution) &&
        ash_pathname_expansion_enabled(shell) &&
        ash_word_may_expand_pathname(word);
    struct bx_text_buffer value_buffer;
    struct bx_text_buffer pattern_buffer;
    bx_text_buffer_init(&value_buffer);
    bx_text_buffer_init(&pattern_buffer);
    if (!ash_expand_buffers(shell, word, &value_buffer, needs_pattern ? &pattern_buffer : NULL, ASH_EXPANSION_WORD, NULL, substitution_status)) {
        bx_text_buffer_destroy(&value_buffer);
        bx_text_buffer_destroy(&pattern_buffer);
        return ASH_REDIRECTION_EXPANSION_ERROR;
    }
    char* value = bx_text_buffer_take(&value_buffer);
    char* pattern = value != NULL && needs_pattern ?
        bx_text_buffer_take(&pattern_buffer) : NULL;
    if (value == NULL || (needs_pattern && pattern == NULL)) {
        free(value);
        free(pattern);
        bx_text_buffer_destroy(&value_buffer);
        bx_text_buffer_destroy(&pattern_buffer);
        (void)ash_expansion_oom(shell);
        return ASH_REDIRECTION_EXPANSION_ERROR;
    }
    if (!needs_pattern || !ash_pathname_pattern_may_expand(pattern)) {
        free(pattern);
        *output = value;
        return ASH_REDIRECTION_EXPANSION_OK;
    }

    struct ash_pathname_matches matches;
    enum ash_pathname_expansion_result result = ash_pathname_expand(pattern, ash_expansion_pattern_flags(shell, ASH_PATTERN_PATHNAME), ash_pathname_sort_setting(shell), &matches);
    free(pattern);
    if (result == ASH_PATHNAME_EXPANSION_ERROR) {
        int error = errno;
        (void)ash_expansion_pathname_failure(shell, value, error);
        free(value);
        return ASH_REDIRECTION_EXPANSION_ERROR;
    }
    if (result == ASH_PATHNAME_EXPANSION_NO_MATCH) {
        *output = value;
        return ASH_REDIRECTION_EXPANSION_OK;
    }
    if (matches.count != 1u) {
        ash_diag(shell, "ambiguous redirect");
        ash_pathname_matches_destroy(&matches);
        free(value);
        return ASH_REDIRECTION_EXPANSION_AMBIGUOUS;
    }

    free(value);
    *output = matches.values[0];
    free(matches.values);
    return ASH_REDIRECTION_EXPANSION_OK;
}

static bool ash_part_requires_splitting(const struct ash_word_part* part) {
    return !ash_word_part_is_quoted(part) &&
        ash_word_part_is_expansion(part);
}

/* In one pair of double quotes an empty scalar does not supply a separate
 * field alongside an absent Bash $@. An adjacent quoted segment still can. */
static bool ash_scalar_field_quoted(const struct ash_shell* shell, const struct ash_word_part* part, const struct bx_text_buffer* value) {
    if (value->length == 0u && part->shares_quoted_at && ash_shell_policy_is_bash(&shell->policy)) {
        const struct ash_positional_frame* args = ash_scope_positionals(shell);
        return args != NULL && args->count != 0u;
    }
    return ash_word_part_is_quoted(part);
}

/* Only an enclosing quoted alternative can supply a field when a Bash
 * positional expansion has none of its own. */
static bool ash_collect_empty_list(struct ash_shell* shell, const struct ash_operand_frame* frame, struct ash_expansion_components* components) {
    struct bx_text_buffer empty = {0};
    return frame->capture_index != SIZE_MAX || !frame->result_quoted || !ash_shell_policy_is_bash(&shell->policy) || ash_expansion_components_push(shell, components, &empty, false, true, false);
}

/* An empty quoted list in an unquoted alternative has no fields to pass
 * to the outer word. A quoted result or a direct list still counts. */
static bool ash_positional_reaches_word(const struct ash_operand_frame* frame, bool quoted, bool has_members) {
    return !frame->operand || !quoted || frame->result_quoted || has_members;
}

static bool ash_positional_emits_fields(struct ash_shell* shell, struct ash_operand_frame* frame, const struct ash_word_part* part) {
    if (ash_word_part_is_parameter(part, '@'))
        return true;
    if (ash_word_part_is_quoted(part) || !ash_word_part_is_parameter(part, '*'))
        return false;
    /* A Bash alternative splits the joined $* when there is an IFS join
     * character. Unset IFS uses space; empty IFS leaves positional boundaries. */
    if (frame->operand && ash_shell_policy_is_bash(&shell->policy)) {
        const char* ifs = ash_var_get(shell, "IFS");
        if (ifs == NULL || *ifs != '\0')
            return false;
        frame->trim_field_edges = true;
    }
    return true;
}

/* With empty IFS, an unquoted $* separates fields inside its operand.
 * Outer text joins the surviving first and last fields, not dropped ones. */
static void ash_trim_operand_field_edges(struct ash_expansion_components* components, size_t start) {
    while (components->count > start) {
        struct ash_expansion_component* tail = &components->values[components->count - 1u];
        if (tail->quoted || tail->text.length != 0u)
            break;
        bx_text_buffer_destroy(&tail->text);
        components->count--;
    }
    for (size_t i = start; i < components->count; i++) {
        struct ash_expansion_component* next = &components->values[i];
        next->new_field = false;
        if (next->quoted || next->text.length != 0u) {
            /* Keep the live head at start so enclosing frames need not
             * traverse the same padding. The empty buffers remain owned. */
            struct ash_expansion_component padding = components->values[start];
            components->values[start] = *next;
            *next = padding;
            break;
        }
    }
}

enum ash_operand_cardinality { ASH_OPERAND_FAILED, ASH_OPERAND_EMPTY, ASH_OPERAND_SINGLE, ASH_OPERAND_MULTIPLE };

/* Split the selected operand, not its parent word. Compact exposed bytes in
 * place so quoted positional and pattern spans keep their provenance. A
 * completed child range is already a single field, including a quoted null.
 * A probe leaves the range unchanged
 * and stops as soon as a second field is known. */
static enum ash_operand_cardinality ash_rejoin_operand(struct ash_shell* shell, struct ash_expansion_components* components, size_t start, const char* ifs, bool probe) {
    const size_t end = components->count;
    const size_t ifs_length = strlen(ifs);
    enum { BEGIN, LEADING_WHITE, DATA, AFTER_WHITE, AFTER_DELIMITER } state = BEGIN;
    struct bx_text_buffer* trailing = NULL;
    bool saw_value = false;
    for (size_t i = start; i < end; i++) {
        struct ash_expansion_component* part = &components->values[i];
        if (part->new_field) {
            if (probe)
                return ASH_OPERAND_MULTIPLE;
            /* Only a later positional member can start a field here. */
            if (!ash_expansion_append_char(shell, &components->values[i - 1u].text, ' '))
                return ASH_OPERAND_FAILED;
            part->new_field = false;
        }
        if (part->joined_end > i) {
            if (probe && trailing != NULL)
                return ASH_OPERAND_MULTIPLE;
            i = part->joined_end - 1u;
            state = DATA;
            trailing = NULL;
            saw_value = true;
            continue;
        }
        struct bx_text_buffer* text = &part->text;
        if (text->length == 0u && !part->quoted)
            continue;
        saw_value = true;
        if (!part->split) {
            if (probe && trailing != NULL)
                return ASH_OPERAND_MULTIPLE;
            state = DATA;
            trailing = NULL;
            continue;
        }
        if (!probe)
            part->split = false;
        size_t written = 0u;
        mbstate_t mb = {0};
        for (size_t pos = 0u; pos < text->length;) {
            char* byte = text->data + pos;
            size_t remaining = text->length - pos;
            size_t delimiter = ash_ifs_delimiter_length(ifs, ifs_length, byte, remaining);
            if (delimiter == 0u) {
                size_t width = ash_character_width(byte, remaining, &mb);
                if (!probe)
                    memmove(text->data + written, byte, width);
                else if (trailing != NULL)
                    return ASH_OPERAND_MULTIPLE;
                written += width;
                pos += width;
                state = DATA;
                trailing = NULL;
                continue;
            }
            bool white = ash_ifs_whitespace(ifs, (unsigned char)*byte);
            if (white ? state == DATA : state != LEADING_WHITE && state != AFTER_WHITE) {
                if (!probe)
                    text->data[written++] = ' ';
                else if (trailing != NULL)
                    return ASH_OPERAND_MULTIPLE;
                trailing = text;
            }
            if (!white)
                state = AFTER_DELIMITER;
            else if (state == DATA || state == BEGIN)
                state = state == DATA ? AFTER_WHITE : LEADING_WHITE;
            pos += delimiter;
        }
        if (!probe) {
            text->length = written;
            text->data[written] = '\0';
        }
    }
    if (probe)
        return state == DATA || trailing != NULL ? ASH_OPERAND_SINGLE : ASH_OPERAND_EMPTY;
    if (trailing != NULL)
        trailing->data[--trailing->length] = '\0';
    if (saw_value) {
        /* Mark empty edge components as part of the result, so a delimiter-
         * only operand emits one empty argument and its cached extent survives
         * empty-IFS edge trimming in an enclosing frame. */
        struct ash_expansion_component* first = &components->values[start];
        struct ash_expansion_component* last = &components->values[end - 1u];
        first->joined_end = end;
        first->quoted |= first->text.length == 0u;
        last->quoted |= last->text.length == 0u;
    }
    return saw_value ? ASH_OPERAND_SINGLE : ASH_OPERAND_EMPTY;
}

static bool ash_collect_components(struct ash_shell* shell, const struct ash_word* word, struct ash_expansion_components* components, int* substitution_status) {
    struct bx_text_buffer component = {0};
    bool positional_word = false;
    struct ash_operand_frames frames;
    ash_operand_frames_init(&frames, word, ash_bash_assignment_tildes(shell, word) ? ASH_TILDE_AFTER_EQUALS : ASH_TILDE_LEADING, ASH_LIST_ARGUMENT);
    struct ash_assignment_output assignment_output = {.components = components};
    while (frames.count != 0u) {
        struct ash_operand_frame* frame = &frames.values[frames.count - 1u];
        const struct ash_word* active_word = ash_operand_frame_word(frame);
        if (!frame->entered) {
            frame->component_start = components->count;
            struct ash_tilde_prefix prefix = {0};
            if (!ash_operand_leading_tilde(shell, &frames, active_word, true, &prefix)) {
                goto fail;
            }
            if (prefix.value != NULL) {
                bool added = ash_expansion_append_span(shell, &component, prefix.value, prefix.value_length) && ash_operand_capture(shell, &frames, prefix.value, prefix.value_length, true);
                free(prefix.owned);
                if (!added || (frame->capture_index == SIZE_MAX && !ash_expansion_components_push(shell, components, &component, false, true, false))) {
                    goto fail;
                }
            }
            bx_text_buffer_destroy(&component);
            frame->index = prefix.next_part;
            frame->tilde_length = prefix.length;
            frame->entered = true;
        }
        if (frame->index == active_word->count) {
            if (frame->operand && (frame->split_at || frame->quoted_at || frame->keep_at_fields) && ash_shell_policy_is_bash(&shell->policy)) {
                const char* ifs = ash_var_get(shell, "IFS");
                bool join = ash_operand_at_protects_members(ifs) && strchr(ifs, ' ') == NULL;
                bool single = false;
                if (join && frame->quoted_at && !frame->result_quoted && !frame->keep_at_fields && frames.count > 2u) {
                    /* A quoted list can gain fields from adjacent unquoted text.
                     * Preserve those boundaries instead of joining them in the parent. */
                    enum ash_operand_cardinality count = ash_rejoin_operand(shell, components, frame->component_start, ifs, true);
                    frame->keep_at_fields = count == ASH_OPERAND_MULTIPLE;
                    single = count == ASH_OPERAND_SINGLE;
                    if (count == ASH_OPERAND_EMPTY) {
                        while (components->count > frame->component_start)
                            bx_text_buffer_destroy(&components->values[--components->count].text);
                    }
                }
                if (single || (join && frame->split_at && !frame->quoted_at && !frame->keep_at_fields)) {
                    if (ash_rejoin_operand(shell, components, frame->component_start, ifs, false) == ASH_OPERAND_FAILED)
                        goto fail;
                }
                else if ((frame->quoted_at || frame->keep_at_fields || ash_operand_at_protects_members(ifs)) && components->count > frame->component_start) {
                    components->values[frame->component_start].opening_operand_end = components->count;
                    components->values[components->count - 1u].ending_operand_width = components->count - frame->component_start;
                }
            }
            if (frames.count > 1u) {
                struct ash_operand_frame* parent = &frames.values[frames.count - 2u];
                parent->keep_at_fields |= frame->keep_at_fields;
                parent->split_at |= frame->split_at;
                parent->quoted_at |= frame->result_quoted && frame->quoted_at;
            }
            if (frame->trim_field_edges)
                ash_trim_operand_field_edges(components, frame->component_start);
            struct ash_operand_completion completion;
            bool collected = ash_operand_frames_complete(shell, &frames, &completion);
            if (collected && completion.produced && frames.values[frames.count - 1u].capture_index == SIZE_MAX) {
                collected = ash_expansion_append_span(shell, &component, completion.text, completion.length) &&
                            ash_expansion_components_push(shell, components, &component, !completion.quoted, completion.quoted, false);
            }
            bx_text_buffer_destroy(&completion.owned);
            if (!collected) {
                goto fail;
            }
            bx_text_buffer_destroy(&component);
            continue;
        }
        struct ash_word_part suffix;
        const struct ash_word_part* part = ash_operand_next_part(shell, frame, active_word, &suffix);
        if (part == NULL)
            goto fail;
        if (frame->colon_tildes && part->kind == ASH_WORD_TEXT && !ash_word_part_is_quoted(part)) {
            if (!ash_expand_assignment_text(shell, frame, part, frame->index == active_word->count, &assignment_output))
                goto fail;
            continue;
        }
        frame->tilde_position = false;
        bool quoted = ash_word_part_is_quoted(part);
        /* A later unquoted dollar expansion carries an empty quoted list
         * out of this selected word. A literal or backquote does not. */
        bool dollar = part->kind == ASH_WORD_PARAMETER || part->kind == ASH_WORD_COMMAND_SUBSTITUTION || part->kind == ASH_WORD_ARITHMETIC;
        if (frame->operand && frame->quoted_at && !quoted && dollar && ash_shell_policy_is_bash(&shell->policy)) {
            frame->split_at = true;
            positional_word = true;
        }
        if (part->kind == ASH_WORD_ARITHMETIC) {
            if (!ash_operand_frames_push_arithmetic(shell, &frames, part)) {
                goto fail;
            }
            continue;
        }
        struct ash_parameter_selection selection;
        if (!ash_select_parameter_operand(shell, frame->list_context, ash_operand_star_mode(frame, false), &part, &suffix, &selection)) {
            goto fail;
        }
        if (selection.kind == ASH_PARAMETER_NO_FIELDS) {
            positional_word |= frame->capture_index == SIZE_MAX && ash_positional_reaches_word(frame, quoted, false);
            if (!ash_collect_empty_list(shell, frame, components)) {
                goto fail;
            }
            continue;
        }
        if (selection.kind != ASH_PARAMETER_UNMODIFIED) {
            bool collected;
            if (selection.kind == ASH_PARAMETER_SELECTED_WORD) {
                collected = ash_operand_frames_push(shell, &frames, &selection);
            }
            else {
                component = selection.value;
                selection.value = (struct bx_text_buffer){0};
                collected = ash_operand_capture(shell, &frames, component.data, component.length, ash_word_part_is_quoted(part)) &&
                            (frame->capture_index != SIZE_MAX || ash_expansion_components_push(shell, components, &component, !quoted, ash_scalar_field_quoted(shell, part, &component), false));
                bx_text_buffer_destroy(&component);
            }
            ash_parameter_selection_destroy(&selection);
            if (!collected) {
                goto fail;
            }
            continue;
        }
        if (frame->capture_index == SIZE_MAX && ash_positional_emits_fields(shell, frame, part)) {
            const struct ash_positional_frame* positionals = ash_scope_positionals(shell);
            if ((positionals == NULL || positionals->count == 0u) && !ash_collect_empty_list(shell, frame, components)) {
                goto fail;
            }
            bool bash_list = ash_shell_policy_is_bash(&shell->policy);
            const char* ifs = bash_list && !quoted ? ash_var_get(shell, "IFS") : NULL;
            /* Direct unquoted lists are joined before splitting. In
             * particular, a nonwhite IFS separator can create an empty field.
             * Unset IFS joins with space even if a later part assigns IFS. */
            bool direct = bash_list && !quoted && !frame->operand;
            bool at = ash_word_part_is_parameter(part, '@');
            if (direct && (at || part->length == 2u) && components->split_mode == ASH_WORD_SPLIT_IFS)
                components->split_mode = ASH_WORD_SPLIT_IFS_OR_SPACE;
            if (direct && (ifs == NULL || *ifs != '\0')) {
                /* Braced star splits as a scalar; unlike $* and $@ it does
                 * not trim leading IFS whitespace plus a nonwhite separator. */
                positional_word |= part->length == 2u || at;
                if (!ash_append_positionals_joined(shell, ifs, &component) || !ash_expansion_components_push(shell, components, &component, true, false, false))
                    goto fail;
                continue;
            }
            /* The remaining direct list saw empty IFS. Do not commit an @
             * boundary to a field before the remaining parts have expanded. */
            bool spaced_at = direct && at;
            if (direct && !at)
                components->split_mode = ASH_WORD_SPLIT_SPACE;
            positional_word |= bash_list && ash_positional_reaches_word(frame, quoted, positionals != NULL && positionals->count != 0u);
            bool bash_operand_at = bash_list && frame->operand && at;
            bool protect = quoted || (bash_operand_at && ash_operand_at_protects_members(ifs));
            bool rejoin = !quoted && protect && strchr(ifs, ' ') == NULL;
            /* One quoted member is still evidence of $@ for the enclosing
             * operand, but has no boundary of its own to preserve there. */
            frame->split_at |= (!quoted && protect) || (bash_operand_at && quoted && positionals != NULL && positionals->count == 1u);
            frame->quoted_at |= quoted;
            if (protect && !rejoin && positionals != NULL && positionals->count > 1u)
                frame->keep_at_fields = true;
            for (size_t j = 0u; positionals != NULL && j < positionals->count; j++) {
                bool prefix = spaced_at && j != 0u;
                if ((prefix && !ash_expansion_append_text(shell, &component, " ")) || !ash_expansion_append_text(shell, &component, positionals->values[j]) ||
                    !ash_expansion_components_push(shell, components, &component, !protect, protect, !spaced_at && j != 0u)) {
                    goto fail;
                }
                components->values[components->count - 1u].space_prefix = prefix;
            }
            continue;
        }
        bool split = ash_part_requires_splitting(part) || (frame->operand && !quoted && part->kind == ASH_WORD_TEXT);
        if (!ash_operand_expand_part(shell, &frames, part, false, false, &component, substitution_status) ||
            (frame->capture_index == SIZE_MAX && !ash_expansion_components_push(shell, components, &component, split, ash_scalar_field_quoted(shell, part, &component), false))) {
            goto fail;
        }
        bx_text_buffer_destroy(&component);
    }
    if (positional_word && components->count != 0u)
        components->values[0].opening_operand_end = components->count;
    ash_operand_frames_destroy(&frames);
    return true;
fail:
    bx_text_buffer_destroy(&component);
    ash_operand_frames_destroy(&frames);
    return false;
}

bool ash_expand_argument(struct ash_shell* shell, const struct ash_word* word, struct ash_expanded_fields* fields, int* substitution_status) {
    ash_expanded_fields_init(fields);
    if (!ash_expansion_refresh_state(shell)) {
        return false;
    }
    bool pathname_expansion = ash_pathname_expansion_enabled(shell) && ash_word_may_expand_pathname(word);
    struct ash_expanded_fields patterns = {0};
    struct ash_expanded_fields* active_patterns = pathname_expansion ? &patterns : NULL;
    struct ash_expansion_components components = {0};
    if (!ash_collect_components(shell, word, &components, substitution_status) || !ash_split_components(shell, &components, fields, active_patterns) ||
        (pathname_expansion && !ash_expand_pathnames(shell, fields, &patterns))) {
        goto fail;
    }
    ash_expansion_components_destroy(&components);
    ash_expanded_fields_destroy(&patterns);
    return true;

fail:
    ash_expansion_components_destroy(&components);
    ash_expanded_fields_destroy(&patterns);
    ash_expanded_fields_destroy(fields);
    return false;
}

bool ash_expand_argument_append(struct ash_shell* shell, const struct ash_word* word, struct ash_expanded_fields* fields) {
    struct ash_expanded_fields added;
    if (!ash_expand_argument(shell, word, &added, NULL)) {
        return false;
    }
    if (added.count == 0u) {
        ash_expanded_fields_destroy(&added);
        return true;
    }
    if (fields->count == 0u) {
        ash_expanded_fields_destroy(fields);
        *fields = added;
        return true;
    }
    if (!ash_expanded_fields_reserve(shell, fields, added.count)) {
        ash_expanded_fields_destroy(&added);
        return false;
    }
    memcpy(fields->values + fields->count, added.values, added.count * sizeof(*added.values));
    fields->count += added.count;
    free(added.values);
    return true;
}
