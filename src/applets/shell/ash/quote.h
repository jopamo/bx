#ifndef BX_APPLETS_SHELL_ASH_QUOTE_H
#define BX_APPLETS_SHELL_ASH_QUOTE_H

#include <stdbool.h>
#include <stddef.h>

struct bx_text_buffer;

static inline bool ash_backquote_escape(char character, bool double_quote) {
    return character == '$' || character == '`' || character == '\\' || character == '\n' || (double_quote && character == '"');
}

/* Return length if the source can be borrowed without decoding. */
size_t ash_backquote_first_escape(const char* source, size_t length, bool double_quote);
/* Decode owned source from its first escape, with room for the trailing NUL. */
size_t ash_backquote_decode(char* source, size_t length, size_t first_escape, bool double_quote);

/* NUL or a non-scalar Unicode escape discards this segment's remainder. */
bool ash_quote_append_dollar_single(struct bx_text_buffer* output, const char* text, size_t length, bool braced_hex);

#endif /* BX_APPLETS_SHELL_ASH_QUOTE_H */
