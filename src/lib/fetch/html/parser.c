#define _GNU_SOURCE
#include "lib/fetch/html.h"
#include "lib/text_buffer.h"
#include <liblexa2/html_source.h>
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static bool document_parser_input_valid(const char* data, size_t len) {
    if (!data) {
        errno = EINVAL;
        return false;
    }
    if (len > BX_FETCH_DOCUMENT_PARSE_MAX_BYTES) {
        errno = EFBIG;
        return false;
    }
    return true;
}

static bool is_css_identifier_char(unsigned char c) {
    return isalnum(c) || c == '-' || c == '_';
}

static bool has_ascii_case_prefix(const char* text, size_t len, size_t i, const char* prefix) {
    size_t plen = strlen(prefix);
    if (!text || !prefix || (i + plen) > len) {
        return false;
    }

    for (size_t j = 0; j < plen; j++) {
        if (tolower((unsigned char)text[i + j]) != tolower((unsigned char)prefix[j])) {
            return false;
        }
    }
    return true;
}

static size_t skip_css_comment(const char* css, size_t len, size_t i) {
    if ((i + 1) >= len || css[i] != '/' || css[i + 1] != '*') {
        return i;
    }

    i += 2;
    while ((i + 1) < len) {
        if (css[i] == '*' && css[i + 1] == '/') {
            return i + 2;
        }
        i++;
    }
    return len;
}

static size_t skip_css_quoted_string(const char* css, size_t len, size_t i) {
    if (i >= len || (css[i] != '\'' && css[i] != '"')) {
        return i;
    }

    char quote = css[i++];
    bool escaped = false;
    while (i < len) {
        char c = css[i];
        if (escaped) {
            escaped = false;
            i++;
            continue;
        }
        if (c == '\\') {
            escaped = true;
            i++;
            continue;
        }
        if (c == quote) {
            i++;
            break;
        }
        i++;
    }
    return i;
}

static size_t skip_css_whitespace_and_comments(const char* css, size_t len, size_t i) {
    while (i < len) {
        if (isspace((unsigned char)css[i])) {
            i++;
            continue;
        }
        if ((i + 1) < len && css[i] == '/' && css[i + 1] == '*') {
            i = skip_css_comment(css, len, i);
            continue;
        }
        break;
    }
    return i;
}

static bool append_decoded_codepoint(struct bx_text_buffer* url, unsigned int cp) {
    char bytes[4];
    size_t len;
    if (cp <= 0x7F) {
        return bx_text_buffer_append_char(url, (char)cp);
    } else if (cp <= 0x7FF) {
        bytes[0] = (char)(0xC0 | (cp >> 6));
        len = 2;
    } else if (cp <= 0xFFFF) {
        bytes[0] = (char)(0xE0 | (cp >> 12));
        len = 3;
    } else {
        bytes[0] = (char)(0xF0 | (cp >> 18));
        len = 4;
    }
    for (size_t i = len - 1; i > 0; i--) {
        bytes[i] = (char)(0x80 | (cp & 0x3F));
        cp >>= 6;
    }
    return bx_text_buffer_append_span(url, bytes, len);
}

static int hex_value(unsigned char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static bool append_css_decoded_range(const char* start, size_t len, struct bx_text_buffer* url) {
    for (size_t i = 0; i < len; i++) {
        if (start[i] != '\\') {
            const char* escape = memchr(start + i, '\\', len - i);
            size_t end = escape ? (size_t)(escape - start) : len;
            if (!bx_text_buffer_append_span(url, start + i, end - i))
                return false;
            i = end;
        }

        if ((i + 1) >= len) {
            break;
        }

        i++;
        unsigned char next = (unsigned char)start[i];
        if (next == '\r') {
            if ((i + 1) < len && start[i + 1] == '\n') {
                i++;
            }
            continue;
        }
        if (next == '\n' || next == '\f') {
            continue;
        }

        int hv = hex_value(next);
        if (hv >= 0) {
            unsigned int codepoint = (unsigned int)hv;
            int digits = 1;
            while ((i + 1) < len && digits < 6) {
                int extra = hex_value((unsigned char)start[i + 1]);
                if (extra < 0)
                    break;
                codepoint = (codepoint * 16u) + (unsigned int)extra;
                i++;
                digits++;
            }

            if ((i + 1) < len && isspace((unsigned char)start[i + 1])) {
                i++;
                if (start[i] == '\r' && (i + 1) < len && start[i + 1] == '\n') {
                    i++;
                }
            }

            if (codepoint == 0 || codepoint > 0x10FFFF) {
                codepoint = 0xFFFD;
            }
            if (!append_decoded_codepoint(url, codepoint)) {
                return false;
            }
            continue;
        }

        if (!bx_text_buffer_append_char(url, (char)next)) {
            return false;
        }
    }

    return true;
}

typedef struct {
    BxFetchLinkCallback cb;
    void* userdata;
    struct bx_text_buffer url;
    int error;
} CssExtract;

static void emit_css_url(const char* start, size_t len, CssExtract* state) {
    while (len > 0 && isspace((unsigned char)*start)) {
        start++;
        len--;
    }
    while (len > 0 && isspace((unsigned char)start[len - 1])) {
        len--;
    }
    if (len == 0)
        return;

    bx_text_buffer_clear(&state->url);
    if (!append_css_decoded_range(start, len, &state->url)) {
        state->error = errno;
        return;
    }
    state->cb(state->userdata, state->url.data ? state->url.data : "");
}

static size_t scan_css_value_until(const char* css, size_t len, size_t i, char terminator, bool* found_terminator) {
    bool escaped = false;
    while (i < len) {
        char c = css[i];
        if (escaped) {
            escaped = false;
            i++;
            continue;
        }
        if (c == '\\') {
            escaped = true;
            i++;
            continue;
        }
        if (c == terminator) {
            break;
        }
        i++;
    }

    if (found_terminator) {
        *found_terminator = (i < len && css[i] == terminator);
    }
    return i;
}

static size_t parse_css_quoted_value(const char* css, size_t len, size_t i, char quote, CssExtract* state) {
    size_t value_start = i;
    bool closed_quote = false;
    i = scan_css_value_until(css, len, i, quote, &closed_quote);
    size_t value_end = i;
    if (closed_quote) {
        i++;
    }

    while (i < len && isspace((unsigned char)css[i])) {
        i++;
    }
    while (i < len && css[i] != ')') {
        i++;
    }
    if (i < len && css[i] == ')') {
        i++;
    }

    emit_css_url(css + value_start, value_end - value_start, state);
    return i;
}

static size_t parse_css_unquoted_value(const char* css, size_t len, size_t i, CssExtract* state) {
    size_t value_start = i;
    bool found_closing_paren = false;
    i = scan_css_value_until(css, len, i, ')', &found_closing_paren);

    emit_css_url(css + value_start, i - value_start, state);

    if (found_closing_paren) {
        i++;
    }
    return i;
}

static size_t parse_css_url_function(const char* css, size_t len, size_t i, CssExtract* state) {
    while (i < len && isspace((unsigned char)css[i])) {
        i++;
    }
    if (i >= len)
        return i;

    if (css[i] == '\'' || css[i] == '"') {
        char quote = css[i];
        return parse_css_quoted_value(css, len, i + 1, quote, state);
    }

    return parse_css_unquoted_value(css, len, i, state);
}

static size_t parse_css_import_rule(const char* css, size_t len, size_t i, CssExtract* state) {
    if (i >= len || css[i] != '@') {
        return i;
    }

    size_t import_start = i + 1;
    if (!has_ascii_case_prefix(css, len, import_start, "import")) {
        return i + 1;
    }
    if ((import_start + 6) < len && is_css_identifier_char((unsigned char)css[import_start + 6])) {
        return i + 1;
    }

    size_t j = skip_css_whitespace_and_comments(css, len, import_start + 6);
    if (j < len && (css[j] == '\'' || css[j] == '"')) {
        char quote = css[j];
        size_t value_start = j + 1;
        j = skip_css_quoted_string(css, len, j);
        if (j > value_start && j <= len && css[j - 1] == quote) {
            emit_css_url(css + value_start, j - value_start - 1, state);
        }
    }
    else if (has_ascii_case_prefix(css, len, j, "url")) {
        size_t k = j + 3;
        while (k < len && isspace((unsigned char)css[k])) {
            k++;
        }
        if (k < len && css[k] == '(') {
            j = parse_css_url_function(css, len, k + 1, state);
        }
    }

    while (j < len) {
        if ((j + 1) < len && css[j] == '/' && css[j + 1] == '*') {
            j = skip_css_comment(css, len, j);
            continue;
        }
        if (css[j] == '\'' || css[j] == '"') {
            j = skip_css_quoted_string(css, len, j);
            continue;
        }
        if (css[j] == ';') {
            j++;
            break;
        }
        j++;
    }
    return j;
}

int bx_fetch_css_extract_links(const char* css_data, size_t len, BxFetchLinkCallback cb, void* userdata) {
    if (!cb)
        errno = EINVAL;
    if (!cb || !document_parser_input_valid(css_data, len))
        return -1;

    CssExtract state = {.cb = cb, .userdata = userdata};
    size_t i = 0;
    while (i < len && !state.error) {
        if (css_data[i] == '/' && (i + 1) < len && css_data[i + 1] == '*') {
            i = skip_css_comment(css_data, len, i);
            continue;
        }

        if (css_data[i] == '@') {
            i = parse_css_import_rule(css_data, len, i, &state);
            continue;
        }

        if (css_data[i] == '\'' || css_data[i] == '"') {
            i = skip_css_quoted_string(css_data, len, i);
            continue;
        }

        bool maybe_url = (i + 2) < len && (css_data[i] == 'u' || css_data[i] == 'U') && (css_data[i + 1] == 'r' || css_data[i + 1] == 'R') && (css_data[i + 2] == 'l' || css_data[i + 2] == 'L');
        if (!maybe_url) {
            i++;
            continue;
        }

        if (i > 0 && is_css_identifier_char((unsigned char)css_data[i - 1])) {
            i++;
            continue;
        }

        size_t j = i + 3;
        while (j < len && isspace((unsigned char)css_data[j])) {
            j++;
        }
        if (j >= len || css_data[j] != '(') {
            i++;
            continue;
        }

        i = parse_css_url_function(css_data, len, j + 1, &state);
    }

    bx_text_buffer_destroy(&state.url);
    if (state.error) {
        errno = state.error;
        return -1;
    }
    return 0;
}

/* HTML and body occupy the other two slots in bx's 4096-element limit. */
#define HTML_STACK_SIZE 4094u

typedef struct {
    BxFetchHtmlBaseCallback base;
    BxFetchHtmlLinkCallback link;
    BxFetchLinkRewriteCallback rewrite;
    void* context;
    bool base_seen;
    bool reset_base;
    lxa2_html_source cursor;
    size_t copied;
    struct bx_text_buffer output;
} HtmlVisit;

static bool html_name(lxa2_span span, const char* name) {
    return span.size == strlen(name) && !memcmp(span.data, name, span.size);
}

static int html_error(lxa2_status st) {
    errno = st == LXA2_LIMIT ? EFBIG : st == LXA2_NOMEM ? ENOMEM :
            st == LXA2_CANCELLED ? ECANCELED : st == LXA2_UNSUPPORTED ? ENOTSUP : EINVAL;
    return -1;
}

static lxa2_status append_output(HtmlVisit* visit, const char* data, size_t size) {
    if (size > BX_FETCH_DOCUMENT_PARSE_MAX_BYTES - visit->output.length) return LXA2_LIMIT;
    return bx_text_buffer_append_span(&visit->output, data, size) ? LXA2_OK : LXA2_NOMEM;
}

static lxa2_status append_value(void* context, lxa2_span bytes) {
    return append_output(context, (const char*)bytes.data, bytes.size);
}

/* Attribute names and quote delimiters are ASCII. */
static lxa2_status write_ascii(HtmlVisit* v, const char* data, size_t size) {
    bool be = v->cursor.encoding == LXA2_SOURCE_UTF16BE;
    if (!be && v->cursor.encoding != LXA2_SOURCE_UTF16LE) return append_output(v, data, size);
    char units[128];
    while (size) {
        size_t n = size > sizeof(units)/2 ? sizeof(units)/2 : size;
        for (size_t i = 0; i < n; ++i) {
            units[i*2 + be] = data[i];
            units[i*2 + !be] = 0;
        }
        lxa2_status st = append_output(v, units, n*2);
        if (st != LXA2_OK) return st;
        size -= n;
        data += n;
    }
    return LXA2_OK;
}

static lxa2_status replace_attribute(HtmlVisit* v, const lxa2_html_attr* attr, const char* value) {
    size_t begin, end;
    lxa2_status st = lxa2_html_source_locate(&v->cursor, attr->begin, &begin);
    if (st == LXA2_OK) st = lxa2_html_source_locate(&v->cursor, attr->end, &end);
    if (st != LXA2_OK) return st;
    if (begin < v->copied || end < begin) return LXA2_STATE;
    st = append_output(v, (const char*)v->cursor.input.data + v->copied, begin - v->copied);
    if (st == LXA2_OK) st = write_ascii(v, (const char*)attr->name.data, attr->name.size);
    if (st == LXA2_OK) st = write_ascii(v, "=\"", 2);
    if (st == LXA2_OK) {
        lxa2_span utf8 = {(const unsigned char*)value, strlen(value)};
        st = lxa2_html_source_escape_value(v->cursor.encoding, utf8, append_value, v);
    }
    if (st == LXA2_OK) st = write_ascii(v, "\"", 1);
    v->copied = end;
    return st;
}

static lxa2_status visit_attributes(void* context, lxa2_span tag,
                                    const lxa2_html_attr* attrs, size_t count) {
    HtmlVisit* v = context;
    bool base = html_name(tag, "base");
    for (size_t i = 0; i < count; ++i) {
        const lxa2_html_attr* a = &attrs[i];
        bool href = html_name(a->name, "href");
        if (!href && (base || !html_name(a->name, "src"))) continue;
        if (base && v->reset_base && v->rewrite) {
            lxa2_status st = replace_attribute(v, a, "./");
            if (st != LXA2_OK) return st;
            continue;
        }
        if (base ? (!v->base || v->base_seen) : (!v->link && !v->rewrite)) continue;
        /* Callbacks borrow a terminated string; tokenizer spans need not be terminated. */
        char local[256];
        char* url = local;
        if (a->value.size < sizeof(local)) {
            if (a->value.size) memcpy(local, a->value.data, a->value.size);
            local[a->value.size] = '\0';
        } else {
            url = strndup((const char*)a->value.data, a->value.size);
            if (!url) return LXA2_NOMEM;
        }
        lxa2_status st = LXA2_OK;
        if (base) {
            v->base_seen = true;
            if (v->base(v->context, url)) st = LXA2_CANCELLED;
        } else if (v->link) {
            v->link(v->context, url, href && html_name(tag, "a") ? BX_FETCH_HTML_LINK_NAVIGATION : BX_FETCH_HTML_LINK_REQUISITE);
        } else {
            char* replacement = v->rewrite(v->context, url);
            if (replacement) st = replace_attribute(v, a, replacement);
            free(replacement);
        }
        if (url != local) free(url);
        if (st != LXA2_OK) return st;
    }
    return LXA2_OK;
}

/* During base discovery only the first base href can publish a callback.
 * Other attributed starts still pass through the parser and its work checks. */
static lxa2_status visit_base(void* context, lxa2_span tag,
                              const lxa2_html_attr* attrs, size_t count) {
    HtmlVisit* v = context;
    if (!v->base || v->base_seen || !html_name(tag, "base")) return LXA2_OK;
    return visit_attributes(context, tag, attrs, count);
}

static lxa2_status select_and_visit(const char* data, size_t len, unsigned char* stack, HtmlVisit* v) {
    size_t cap = BX_FETCH_DOCUMENT_PARSE_MAX_BYTES;
    uint64_t work = UINT64_C(1000000) + UINT64_C(128) * len;
    return lxa2_html_source_extract_body_work((lxa2_span){(const uint8_t*)data, len}, cap, cap, cap,
        stack, HTML_STACK_SIZE, work, v->link ? visit_attributes : visit_base, v, &v->cursor);
}

int bx_fetch_html_extract_links(const char* data, size_t len, BxFetchHtmlLinkCallback cb,
                                void* userdata, BxFetchHtmlBaseCallback base_cb) {
    if (!cb) return html_error(LXA2_ARGUMENT);
    if (!document_parser_input_valid(data, len)) return -1;
    unsigned char stack[HTML_STACK_SIZE];
    HtmlVisit v = {.link = base_cb ? NULL : cb, .base = base_cb, .context = userdata};
    lxa2_status st = select_and_visit(data, len, stack, &v);
    if (st == LXA2_OK && base_cb) {
        v.link = cb;
        v.base = NULL;
        size_t cap = BX_FETCH_DOCUMENT_PARSE_MAX_BYTES;
        st = lxa2_html_source_visit_body(&v.cursor, cap, cap, stack, sizeof(stack), visit_attributes, &v);
    }
    return st == LXA2_OK ? 0 : html_error(st);
}

char* bx_fetch_html_convert_links(const char* data, size_t len, BxFetchLinkRewriteCallback cb,
                                  void* userdata, BxFetchHtmlBaseCallback base_cb, size_t* output_len) {
    if (output_len) *output_len = 0;
    if (!cb) { errno = EINVAL; return NULL; }
    if (!document_parser_input_valid(data, len)) return NULL;
    unsigned char stack[HTML_STACK_SIZE];
    HtmlVisit v = {.base = base_cb, .context = userdata};
    lxa2_status st = select_and_visit(data, len, stack, &v);
    if (st == LXA2_OK) {
        size_t cap = BX_FETCH_DOCUMENT_PARSE_MAX_BYTES;
        v.base = NULL;
        v.reset_base = base_cb != NULL;
        v.rewrite = cb;
        /* Offset translation advances v.cursor, not the tokenizer's replay cursor. */
        lxa2_html_source source = v.cursor;
        st = lxa2_html_source_visit_body(&source, cap, cap, stack, sizeof(stack), visit_attributes, &v);
    }
    if (st == LXA2_OK) st = append_output(&v, data + v.copied, len - v.copied);
    if (st != LXA2_OK) {
        bx_text_buffer_destroy(&v.output);
        html_error(st);
        return NULL;
    }
    if (output_len) *output_len = v.output.length;
    return bx_text_buffer_take(&v.output);
}
