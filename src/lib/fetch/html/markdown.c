#include "lib/fetch/html.h"
#include "lib/fetch/html/lore_markdown.h"
#include "lib/fetch/html/site_markdown.h"
#include "lib/fetch/url.h"
#include "lib/markdown/writer.h"
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const lxa2_dom* nodes;
    BxMarkdownWriter* output;
    const char* link_base;
    BxFetchMarkdownSite site;
    bool lore;
    size_t list_depth;
    size_t ordered_index[32];
    bool ordered[32];
    bool in_list_item;
} NativeMarkdown;

static bool native_markdown_status(lxa2_status status) {
    if (status == LXA2_OK)
        return true;
    errno = status == LXA2_NOMEM ? ENOMEM :
            status == LXA2_LIMIT ? EFBIG :
            status == LXA2_UNSUPPORTED ? ENOTSUP : EINVAL;
    return false;
}

static bool native_markdown_name(lxa2_span name, const char* expected) {
    size_t length = strlen(expected);
    return name.size == length && memcmp(name.data, expected, length) == 0;
}

static bool native_markdown_case_name(lxa2_span value, const char* expected) {
    size_t length = strlen(expected);
    if (value.size != length)
        return false;
    for (size_t i = 0; i < length; i++) {
        if (tolower((unsigned char)value.data[i]) != tolower((unsigned char)expected[i]))
            return false;
    }
    return true;
}

static lxa2_span native_markdown_trim(lxa2_span value) {
    while (value.size && isspace((unsigned char)value.data[0])) {
        value.data++;
        value.size--;
    }
    while (value.size && isspace((unsigned char)value.data[value.size - 1u]))
        value.size--;
    return value;
}

static bool native_markdown_css_equals(lxa2_span value, const char* expected) {
    value = native_markdown_trim(value);
    size_t length = strlen(expected);
    if (value.size < length
        || !native_markdown_case_name((lxa2_span){value.data, length}, expected))
        return false;
    value.data += length;
    value.size -= length;
    value = native_markdown_trim(value);
    return !value.size || native_markdown_case_name(value, "!important");
}

static bool native_markdown_style_hidden(lxa2_span style) {
    for (size_t pos = 0; pos < style.size;) {
        size_t end = pos;
        while (end < style.size && style.data[end] != ';') end++;
        size_t colon = pos;
        while (colon < end && style.data[colon] != ':') colon++;
        if (colon < end) {
            lxa2_span name = native_markdown_trim(
                (lxa2_span){style.data + pos, colon - pos});
            lxa2_span value = native_markdown_trim(
                (lxa2_span){style.data + colon + 1u, end - colon - 1u});
            if ((native_markdown_case_name(name, "display")
                 && native_markdown_css_equals(value, "none"))
                || (native_markdown_case_name(name, "visibility")
                    && native_markdown_css_equals(value, "hidden")))
                return true;
        }
        pos = end < style.size ? end + 1u : end;
    }
    return false;
}

static bool native_markdown_node(NativeMarkdown* context, MdNode node, size_t depth, bool* after_site_marker);

static bool native_markdown_children(NativeMarkdown* context, MdNode parent,
                                     size_t depth) {
    MdNode child;
    if (!native_markdown_status(md_child(context->nodes, parent, &child)))
        return false;
    bool after_site_marker = false;
    while (child.limit) {
        if (!native_markdown_node(context, child, depth, &after_site_marker))
            return false;
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, child, &next)))
            return false;
        child = next;
    }
    return true;
}

static bool native_markdown_has_text(NativeMarkdown* context, MdNode node,
                                     bool* present) {
    struct bx_text_buffer text = {0};
    lxa2_status status = md_text(
        context->nodes, node, &text, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    *present = false;
    if (status == LXA2_OK) {
        for (size_t i = 0; i < text.length; i++) {
            if (!isspace((unsigned char)text.data[i])) {
                *present = true;
                break;
            }
        }
    }
    bx_text_buffer_destroy(&text);
    return native_markdown_status(status);
}

static bool native_markdown_wrapped(NativeMarkdown* context, MdNode node,
                                    size_t depth, const char* marker) {
    struct bx_text_buffer text = {0};
    lxa2_status status = md_text(
        context->nodes, node, &text, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    if (status != LXA2_OK) {
        bx_text_buffer_destroy(&text);
        return native_markdown_status(status);
    }
    bool content = false;
    for (size_t i = 0; i < text.length; i++) {
        if (!isspace((unsigned char)text.data[i])) {
            content = true;
            break;
        }
    }
    bool leading = text.length && isspace((unsigned char)text.data[0]);
    bool trailing = text.length && isspace((unsigned char)text.data[text.length - 1u]);
    bx_text_buffer_destroy(&text);
    if (!content)
        return native_markdown_children(context, node, depth + 1);
    BxMarkdownWriter nested;
    bx_markdown_writer_init(&nested, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    NativeMarkdown nested_context = *context;
    nested_context.output = &nested;
    bool ok = native_markdown_children(&nested_context, node, depth + 1);
    size_t length = 0;
    char* fragment = ok ? bx_markdown_writer_take(&nested, &length) : NULL;
    int failure = errno;
    bx_markdown_writer_clear(&nested);
    if (!fragment) {
        errno = failure ? failure : EINVAL;
        return false;
    }
    if (length && fragment[length - 1u] == '\n')
        fragment[--length] = '\0';
    size_t marker_length = strlen(marker);
    ok = (!leading || bx_markdown_writer_text(context->output, " ", 1u))
        && bx_markdown_writer_raw(context->output, marker, marker_length)
        && bx_markdown_writer_raw(context->output, fragment, length)
        && bx_markdown_writer_raw(context->output, marker, marker_length)
        && (!trailing || bx_markdown_writer_text(context->output, " ", 1u));
    free(fragment);
    return ok;
}

static bool native_markdown_code(NativeMarkdown* context, MdNode node,
                                 bool block) {
    struct bx_text_buffer text = {0};
    lxa2_status status = md_text(
        context->nodes, node, &text, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    if (status != LXA2_OK) {
        bx_text_buffer_destroy(&text);
        return native_markdown_status(status);
    }
    bool present = false;
    for (size_t i = 0; i < text.length; i++) {
        if (!isspace((unsigned char)text.data[i])) {
            present = true;
            break;
        }
    }
    if (!present) {
        bx_text_buffer_destroy(&text);
        return true;
    }
    char language[65] = {0};
    status = LXA2_OK;
    if (block) {
        MdNode first;
        status = md_child(context->nodes, node, &first);
        if (status == LXA2_OK && first.limit && first.view.kind == LXA2_ELEMENT &&
            native_markdown_name(first.view.data, "code")) {
            lxa2_attr attr;
            status = md_attribute(context->nodes, first, "class", &attr);
            if (status == LXA2_OK && attr.name.data) {
                lxa2_span value = attr.value;
                static const char prefix[] = "language-";
                if (value.size > sizeof(prefix) - 1u
                    && memcmp(value.data, prefix, sizeof(prefix) - 1u) == 0) {
                    size_t dest = 0;
                    for (size_t source = sizeof(prefix) - 1u;
                         source < value.size && dest + 1u < sizeof(language); source++) {
                        unsigned char c = value.data[source];
                        if (!(isalnum(c) || c == '_' || c == '+' || c == '-'))
                            break;
                        language[dest++] = (char)c;
                    }
                }
            }
        }
    }
    bool ok = native_markdown_status(status);
    if (ok)
        ok = block
            ? bx_markdown_writer_code_block(context->output, language, (const char*)text.data, text.length)
            : bx_markdown_writer_code_span(context->output, (const char*)text.data, text.length);
    bx_text_buffer_destroy(&text);
    return ok;
}

static bool native_markdown_attribute(NativeMarkdown* context, MdNode node,
                                       const char* name, lxa2_span* value) {
    lxa2_attr attr;
    if (!native_markdown_status(md_attribute(context->nodes, node, name, &attr))) return false;
    *value = attr.value;
    return true;
}

/* One forward walk per sibling list; its marker does not cross a parent. */
static bool site_element(NativeMarkdown* context, MdNode node, lxa2_span name,
                         bool* after_manual, BxMarkdownAction* action) {
    *action = BX_MARKDOWN_KEEP;
    if (context->site == BX_FETCH_MARKDOWN_SITE_GENERIC)
        return true;
    if (*after_manual) {
        *action = BX_MARKDOWN_SKIP;
        return true;
    }
    lxa2_span classes, id = {0};
    if (!native_markdown_attribute(context, node, "class", &classes))
        return false;
    if ((context->site == BX_FETCH_MARKDOWN_SITE_RFC_EDITOR || context->site == BX_FETCH_MARKDOWN_SITE_WIKIPEDIA)
        && !native_markdown_attribute(context, node, "id", &id))
        return false;
    *action = bx_fetch_markdown_element(context->site, native_markdown_name(name, "hr"),
        classes.data, classes.size, id.data, id.size);
    if (*action == BX_MARKDOWN_END_MANUAL) {
        *after_manual = true;
        *action = BX_MARKDOWN_SKIP;
    }
    return true;
}

static bool native_markdown_hidden(NativeMarkdown* context, MdNode node,
                                   bool* hidden) {
    lxa2_attr attr;
    *hidden = false;
    if (!native_markdown_status(md_attribute(context->nodes, node, "hidden", &attr))) return false;
    if (attr.name.data) {
        *hidden = true;
        return true;
    }
    lxa2_span value;
    if (!native_markdown_attribute(context, node, "aria-hidden", &value))
        return false;
    if (value.data && native_markdown_case_name(native_markdown_trim(value), "true")) {
        *hidden = true;
        return true;
    }
    if (!native_markdown_attribute(context, node, "style", &value))
        return false;
    if (value.data && native_markdown_style_hidden(value)) {
        *hidden = true;
        return true;
    }
    if (!native_markdown_attribute(context, node, "role", &value))
        return false;
    if (value.data) {
        value = native_markdown_trim(value);
        static const char* const chrome[] = {
            "navigation", "banner", "contentinfo", "complementary", "search"
        };
        for (size_t i = 0; i < sizeof(chrome) / sizeof(*chrome); i++) {
            if (native_markdown_case_name(value, chrome[i])) {
                *hidden = true;
                return true;
            }
        }
    }
    return true;
}

static bool native_markdown_ignored(lxa2_span name) {
    static const char* const names[] = {
        "head", "script", "style", "template", "noscript", "svg", "canvas",
        "iframe", "nav", "aside", "footer", "form", "button", "input",
        "select", "textarea"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (native_markdown_name(name, names[i]))
            return true;
    }
    return false;
}

static bool native_markdown_heading(NativeMarkdown* context, MdNode node,
                                    size_t depth, size_t level) {
    bool present;
    if (!native_markdown_has_text(context, node, &present))
        return false;
    if (!present)
        return true;
    static const char hashes[] = "######";
    return bx_markdown_writer_newlines(context->output, 2u)
        && bx_markdown_writer_raw(context->output, hashes, level)
        && bx_markdown_writer_raw(context->output, " ", 1u)
        && native_markdown_children(context, node, depth + 1)
        && bx_markdown_writer_newlines(context->output, 2u);
}

static bool native_markdown_block(NativeMarkdown* context, MdNode node,
                                  size_t depth) {
    if (context->in_list_item)
        return native_markdown_children(context, node, depth + 1)
            && bx_markdown_writer_newlines(context->output, 1u);
    return bx_markdown_writer_newlines(context->output, 2u)
        && native_markdown_children(context, node, depth + 1)
        && bx_markdown_writer_newlines(context->output, 2u);
}

static bool native_markdown_has_h1(NativeMarkdown* context, MdNode node,
                                   size_t depth, bool* found, bool* after_site_marker) {
    if (depth > 256) {
        errno = EFBIG;
        return false;
    }
    lxa2_kind kind = node.view.kind;
    if (kind == LXA2_ELEMENT) {
        bool skip = false;
        if (context->lore && !native_markdown_status(
            bx_fetch_lore_markdown_skip_node(context->nodes, node, after_site_marker, &skip)))
            return false;
        if (skip)
            return true;
        lxa2_span name = node.view.data;
        BxMarkdownAction action;
        if (!site_element(context, node, name, after_site_marker, &action))
            return false;
        if (action == BX_MARKDOWN_SKIP || native_markdown_ignored(name))
            return true;
        if (!native_markdown_hidden(context, node, &skip))
            return false;
        if (skip)
            return true;
        if (native_markdown_name(name, "h1")
            && !native_markdown_has_text(context, node, found))
            return false;
        if (*found)
            return true;
    }
    if (kind != LXA2_ELEMENT)
        return true;
    MdNode child;
    if (!native_markdown_status(md_child(context->nodes, node, &child)))
        return false;
    bool after_child_marker = false;
    while (child.limit && !*found) {
        if (!native_markdown_has_h1(context, child, depth + 1, found, &after_child_marker))
            return false;
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, child, &next)))
            return false;
        child = next;
    }
    return true;
}

/* Search only direct children of the finished tree. Template contents and
 * sections detached during parsing must not supply document metadata. */
static bool markdown_find_child(NativeMarkdown* context, MdNode parent,
                                const char* tag, const char* attribute, MdNode* found) {
    *found = (MdNode){0};
    if (!parent.limit)
        return true;
    MdNode node;
    if (!native_markdown_status(md_child(context->nodes, parent, &node)))
        return false;
    while (node.limit) {
        lxa2_kind kind = node.view.kind;
        if (kind == LXA2_ELEMENT) {
            lxa2_span name = node.view.data;
            if (native_markdown_name(name, tag)) {
                if (!attribute) {
                    *found = node;
                    break;
                }
                lxa2_attr attr;
                if (!native_markdown_status(md_attribute(context->nodes, node, attribute, &attr)))
                    return false;
                if (attr.name.data) {
                    *found = node;
                    break;
                }
            }
        }
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, node, &next)))
            return false;
        node = next;
    }
    return true;
}

static bool native_markdown_destination(NativeMarkdown* context, lxa2_span value) {
    char* resolved = NULL;
    if (context->link_base) {
        char* reference = strndup(value.data ? (const char*)value.data : "", value.size);
        if (!reference) {
            errno = ENOMEM;
            return false;
        }
        errno = 0;
        if (!bx_fetch_url_has_explicit_scheme(reference))
            resolved = bx_fetch_url_resolve(context->link_base, reference);
        int error_number = errno;
        free(reference);
        if (!resolved && error_number == ENOMEM)
            return false;
    }
    if (resolved)
        value = (lxa2_span){(const uint8_t*)resolved, strlen(resolved)};
    bool angle = false;
    for (size_t i = 0; i < value.size; i++) {
        if (isspace((unsigned char)value.data[i]) || value.data[i] == '(' || value.data[i] == ')') {
            angle = true;
            break;
        }
    }
    bool ok = !angle || bx_markdown_writer_raw(context->output, "<", 1u);
    for (size_t i = 0; ok && i < value.size; i++) {
        char c = (char)value.data[i];
        if ((c == '\\' || (!angle && c == ')') || (angle && c == '>'))
            && !(ok = bx_markdown_writer_raw(context->output, "\\", 1u)))
            break;
        ok = bx_markdown_writer_raw(context->output, &c, 1u);
    }
    if (ok && angle)
        ok = bx_markdown_writer_raw(context->output, ">", 1u);
    free(resolved);
    return ok;
}

static char* native_markdown_fragment(NativeMarkdown* context, MdNode node,
                                      size_t depth, size_t* length) {
    BxMarkdownWriter nested;
    bx_markdown_writer_init(&nested, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    NativeMarkdown nested_context = *context;
    nested_context.output = &nested;
    bool rendered = native_markdown_children(&nested_context, node, depth + 1);
    char* fragment = rendered ? bx_markdown_writer_take(&nested, length) : NULL;
    int failure = errno;
    bx_markdown_writer_clear(&nested);
    if (!fragment) {
        errno = failure ? failure : EINVAL;
        return NULL;
    }
    if (*length && fragment[*length - 1u] == '\n')
        fragment[--*length] = '\0';
    return fragment;
}

static bool native_markdown_link(NativeMarkdown* context, MdNode node,
                                 size_t depth) {
    lxa2_span href;
    if (!native_markdown_attribute(context, node, "href", &href))
        return false;
    if (!href.data || !href.size)
        return native_markdown_children(context, node, depth + 1);
    struct bx_text_buffer text = {0};
    lxa2_status status = md_text(
        context->nodes, node, &text, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    bool leading = text.length && isspace((unsigned char)text.data[0]);
    bool trailing = text.length && isspace((unsigned char)text.data[text.length - 1u]);
    bx_text_buffer_destroy(&text);
    if (!native_markdown_status(status))
        return false;
    size_t length = 0;
    char* label = native_markdown_fragment(context, node, depth, &length);
    if (!label)
        return false;
    bool ok = true;
    if (length)
        ok = (!leading || bx_markdown_writer_text(context->output, " ", 1u))
            && bx_markdown_writer_raw(context->output, "[", 1u)
            && bx_markdown_writer_raw(context->output, label, length)
            && bx_markdown_writer_raw(context->output, "](", 2u)
            && native_markdown_destination(context, href)
            && bx_markdown_writer_raw(context->output, ")", 1u)
            && (!trailing || bx_markdown_writer_text(context->output, " ", 1u));
    free(label);
    return ok;
}

static bool native_markdown_image(NativeMarkdown* context, MdNode node) {
    lxa2_span src, alt;
    if (!native_markdown_attribute(context, node, "src", &src))
        return false;
    if (!src.data || !src.size)
        return true;
    if (!native_markdown_attribute(context, node, "alt", &alt))
        return false;
    bool content = false;
    for (size_t i = 0; i < alt.size; i++) {
        if (!isspace((unsigned char)alt.data[i])) {
            content = true;
            break;
        }
    }
    if (!content)
        return true;
    return bx_markdown_writer_raw(context->output, "![", 2u)
        && bx_markdown_writer_text(context->output, (const char*)alt.data, alt.size)
        && bx_markdown_writer_raw(context->output, "](", 2u)
        && native_markdown_destination(context, src)
        && bx_markdown_writer_raw(context->output, ")", 1u);
}

static bool native_markdown_list(NativeMarkdown* context, MdNode node,
                                 size_t depth, bool ordered) {
    if (context->list_depth >= sizeof(context->ordered) / sizeof(*context->ordered)) {
        errno = EFBIG;
        return false;
    }
    if (!bx_markdown_writer_newlines(context->output, context->list_depth ? 1u : 2u))
        return false;
    size_t index = context->list_depth++;
    context->ordered[index] = ordered;
    context->ordered_index[index] = 1u;
    if (ordered) {
        lxa2_span start;
        if (!native_markdown_attribute(context, node, "start", &start)) {
            context->list_depth--;
            return false;
        }
        size_t parsed = 0;
        bool valid = start.data && start.size;
        for (size_t i = 0; valid && i < start.size; i++) {
            uint8_t digit = start.data[i];
            if (!isdigit((unsigned char)digit) || parsed > (SIZE_MAX - (size_t)(digit - '0')) / 10u)
                valid = false;
            else
                parsed = parsed * 10u + (size_t)(digit - '0');
        }
        if (valid)
            context->ordered_index[index] = parsed;
    }
    bool rendered = native_markdown_children(context, node, depth + 1);
    context->list_depth--;
    return rendered && bx_markdown_writer_newlines(context->output,
                                                   context->list_depth ? 1u : 2u);
}

static bool native_markdown_list_item(NativeMarkdown* context, MdNode node,
                                      size_t depth) {
    if (!context->list_depth)
        return native_markdown_block(context, node, depth);
    size_t index = context->list_depth - 1u;
    if (!bx_markdown_writer_newlines(context->output, 1u))
        return false;
    for (size_t i = 0; i < index; i++) {
        if (!bx_markdown_writer_raw(context->output, "  ", 2u))
            return false;
    }
    if (context->ordered[index]) {
        char prefix[32];
        int length = snprintf(prefix, sizeof(prefix), "%zu. ",
                              context->ordered_index[index]++);
        if (length < 0 || (size_t)length >= sizeof(prefix)
            || !bx_markdown_writer_raw(context->output, prefix, (size_t)length))
            return false;
    }
    else if (!bx_markdown_writer_raw(context->output, "- ", 2u))
        return false;
    bool was_in_list_item = context->in_list_item;
    context->in_list_item = true;
    bool rendered = native_markdown_children(context, node, depth + 1);
    context->in_list_item = was_in_list_item;
    return rendered;
}

static bool native_markdown_blockquote(NativeMarkdown* context, MdNode node,
                                        size_t depth) {
    BxMarkdownWriter nested;
    bx_markdown_writer_init(&nested, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    NativeMarkdown nested_context = *context;
    nested_context.output = &nested;
    bool rendered = native_markdown_children(&nested_context, node, depth + 1);
    size_t length = 0;
    char* text = rendered ? bx_markdown_writer_take(&nested, &length) : NULL;
    int failure = errno;
    bx_markdown_writer_clear(&nested);
    if (!text) {
        errno = failure ? failure : EINVAL;
        return false;
    }
    bool ok = bx_markdown_writer_newlines(context->output, 2u);
    for (size_t start = 0; ok && start < length;) {
        size_t end = start;
        while (end < length && text[end] != '\n') end++;
        ok = bx_markdown_writer_raw(context->output, "> ", 2u)
            && bx_markdown_writer_raw(context->output, text + start, end - start)
            && bx_markdown_writer_newlines(context->output, 1u);
        start = end < length ? end + 1u : end;
    }
    free(text);
    return ok && bx_markdown_writer_newlines(context->output, 2u);
}

static bool native_markdown_visible_cell(NativeMarkdown* context, MdNode node,
                                         bool* after_manual, bool* visible) {
    lxa2_kind kind;
    *visible = false;
    kind = node.view.kind;
    if (kind != LXA2_ELEMENT)
        return true;
    lxa2_span name = node.view.data;
    BxMarkdownAction action;
    if (!site_element(context, node, name, after_manual, &action))
        return false;
    if (action == BX_MARKDOWN_SKIP || !(native_markdown_name(name, "td") || native_markdown_name(name, "th")))
        return true;
    bool hidden;
    if (!native_markdown_hidden(context, node, &hidden))
        return false;
    *visible = !hidden;
    return true;
}

static bool native_markdown_cell_span(NativeMarkdown* context, MdNode node,
                                      size_t* span) {
    lxa2_span value;
    if (!native_markdown_attribute(context, node, "colspan", &value))
        return false;
    *span = 1;
    if (!value.data || !value.size)
        return true;
    size_t parsed = 0;
    for (size_t i = 0; i < value.size; i++) {
        uint8_t digit = value.data[i];
        if (!isdigit((unsigned char)digit)
            || parsed > (SIZE_MAX - (size_t)(digit - '0')) / 10u)
            return true;
        parsed = parsed * 10u + (size_t)(digit - '0');
    }
    if (parsed && parsed <= 1000u)
        *span = parsed;
    return true;
}

static bool native_markdown_table_cell_text(NativeMarkdown* context,
                                             MdNode node, size_t depth, bool* after_manual) {
    if (depth > 256) {
        errno = EFBIG;
        return false;
    }
    lxa2_kind kind = node.view.kind;
    if (kind == LXA2_TEXT) {
        lxa2_span text = node.view.data;
        return bx_markdown_writer_text(context->output, (const char*)text.data, text.size);
    }
    if (kind != LXA2_ELEMENT)
        return true;
    lxa2_span name = node.view.data;
    bool hidden;
    BxMarkdownAction action;
    if (!native_markdown_hidden(context, node, &hidden)
        || !site_element(context, node, name, after_manual, &action))
        return false;
    if (hidden || action == BX_MARKDOWN_SKIP || native_markdown_ignored(name)
        || native_markdown_name(name, "img") || native_markdown_name(name, "image"))
        return true;
    if (native_markdown_name(name, "br")
        && !bx_markdown_writer_text(context->output, " ", 1u))
        return false;
    MdNode child;
    if (!native_markdown_status(md_child(context->nodes, node, &child)))
        return false;
    bool after_child_marker = false;
    while (child.limit) {
        if (!native_markdown_table_cell_text(context, child, depth + 1, &after_child_marker))
            return false;
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, child, &next)))
            return false;
        child = next;
    }
    return true;
}

static bool native_markdown_row_columns(NativeMarkdown* context, MdNode row,
                                        size_t* count) {
    *count = 0;
    MdNode cell;
    if (!native_markdown_status(md_child(context->nodes, row, &cell)))
        return false;
    bool after_manual = false;
    while (cell.limit) {
        bool visible;
        if (!native_markdown_visible_cell(context, cell, &after_manual, &visible))
            return false;
        if (visible) {
            size_t span;
            if (!native_markdown_cell_span(context, cell, &span))
                return false;
            if (span > BX_FETCH_DOCUMENT_PARSE_MAX_BYTES - *count) {
                errno = EFBIG;
                return false;
            }
            *count += span;
        }
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, cell, &next)))
            return false;
        cell = next;
    }
    return true;
}

static bool native_markdown_table_columns(NativeMarkdown* context,
                                           MdNode node, size_t depth,
                                           size_t* columns) {
    if (depth > 256) {
        errno = EFBIG;
        return false;
    }
    MdNode child;
    if (!native_markdown_status(md_child(context->nodes, node, &child)))
        return false;
    bool after_manual = false;
    while (child.limit) {
        lxa2_kind kind = child.view.kind;
        if (kind == LXA2_ELEMENT) {
            bool hidden, row, section;
            BxMarkdownAction action;
            lxa2_span name = child.view.data;
            if (!native_markdown_hidden(context, child, &hidden)
                || !site_element(context, child, name, &after_manual, &action))
                return false;
            if (!hidden && action != BX_MARKDOWN_SKIP) {
                row = native_markdown_name(name, "tr");
                section = native_markdown_name(name, "thead")
                    || native_markdown_name(name, "tbody") || native_markdown_name(name, "tfoot");
                size_t count = 0;
                if ((row && !native_markdown_row_columns(context, child, &count))
                    || (section && !native_markdown_table_columns(
                        context, child, depth + 1, &count)))
                    return false;
                if (count > *columns)
                    *columns = count;
            }
        }
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, child, &next)))
            return false;
        child = next;
    }
    return true;
}

static bool native_markdown_table_row(NativeMarkdown* context, MdNode row,
                                      size_t columns, bool first_row) {
    size_t count;
    if (!native_markdown_row_columns(context, row, &count))
        return false;
    if (!count)
        return true;
    if (!bx_markdown_writer_raw(context->output, "|", 1u))
        return false;
    MdNode cell;
    if (!native_markdown_status(md_child(context->nodes, row, &cell)))
        return false;
    bool after_manual = false;
    while (cell.limit) {
        bool visible;
        if (!native_markdown_visible_cell(context, cell, &after_manual, &visible))
            return false;
        if (visible) {
            size_t span;
            if (!native_markdown_cell_span(context, cell, &span)
                || !bx_markdown_writer_raw(context->output, " ", 1u)
                || !native_markdown_table_cell_text(context, cell, 0, &after_manual)
                || !bx_markdown_writer_raw(context->output, " |", 2u))
                return false;
            for (size_t i = 1; i < span; i++) {
                if (!bx_markdown_writer_raw(context->output, "  |", 3u))
                    return false;
            }
        }
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, cell, &next)))
            return false;
        cell = next;
    }
    for (size_t i = count; i < columns; i++) {
        if (!bx_markdown_writer_raw(context->output, "  |", 3u))
            return false;
    }
    if (!bx_markdown_writer_newlines(context->output, 1u))
        return false;
    if (!first_row)
        return true;
    for (size_t i = 0; i < columns; i++) {
        if (!bx_markdown_writer_raw(context->output, "| --- ", 6u))
            return false;
    }
    return bx_markdown_writer_raw(context->output, "|", 1u)
        && bx_markdown_writer_newlines(context->output, 1u);
}

static bool native_markdown_table_rows(NativeMarkdown* context, MdNode node,
                                       size_t depth, size_t columns, bool* first) {
    if (depth > 256) {
        errno = EFBIG;
        return false;
    }
    MdNode child;
    if (!native_markdown_status(md_child(context->nodes, node, &child)))
        return false;
    while (child.limit) {
        lxa2_kind kind = child.view.kind;
        if (kind == LXA2_ELEMENT) {
            lxa2_span name;
            bool hidden, row, section;
            name = child.view.data;
            if (!native_markdown_hidden(context, child, &hidden))
                return false;
            if (!hidden) {
                row = native_markdown_name(name, "tr");
                section = native_markdown_name(name, "thead")
                    || native_markdown_name(name, "tbody") || native_markdown_name(name, "tfoot");
                if (row) {
                    size_t count;
                    if (!native_markdown_row_columns(context, child, &count)
                        || !native_markdown_table_row(context, child, columns, *first))
                        return false;
                    if (count)
                        *first = false;
                }
                else if (section && !native_markdown_table_rows(
                    context, child, depth + 1, columns, first))
                    return false;
            }
        }
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, child, &next)))
            return false;
        child = next;
    }
    return true;
}

static bool native_markdown_table(NativeMarkdown* context, MdNode table,
                                  size_t depth) {
    size_t columns = 0;
    if (!native_markdown_table_columns(context, table, depth, &columns))
        return false;
    if (!columns)
        return true;
    if (!bx_markdown_writer_newlines(context->output, 2u))
        return false;
    MdNode child;
    if (!native_markdown_status(md_child(context->nodes, table, &child)))
        return false;
    while (child.limit) {
        if (child.view.kind == LXA2_ELEMENT && native_markdown_name(child.view.data, "caption")) {
            bool hidden;
            if (!native_markdown_hidden(context, child, &hidden))
                return false;
            if (!hidden && (!native_markdown_wrapped(context, child, depth, "**")
                            || !bx_markdown_writer_newlines(context->output, 1u)))
                return false;
        }
        MdNode next;
        if (!native_markdown_status(md_next(context->nodes, child, &next)))
            return false;
        child = next;
    }
    bool first = true;
    return native_markdown_table_rows(context, table, depth, columns, &first)
        && bx_markdown_writer_newlines(context->output, 2u);
}

static bool native_markdown_node(NativeMarkdown* context, MdNode node, size_t depth, bool* after_site_marker) {
    if (depth > 256) {
        errno = EFBIG;
        return false;
    }
    bool skip = false;
    if (context->lore && !native_markdown_status(
        bx_fetch_lore_markdown_skip_node(context->nodes, node, after_site_marker, &skip)))
        return false;
    if (skip)
        return true;
    lxa2_kind kind = node.view.kind;
    if (kind == LXA2_TEXT) {
        lxa2_span text = node.view.data;
        return bx_markdown_writer_text(context->output, (const char*)text.data, text.size);
    }
    if (kind != LXA2_ELEMENT)
        return true;
    lxa2_span name = node.view.data;
    BxMarkdownAction action;
    if (!site_element(context, node, name, after_site_marker, &action))
        return false;
    if (action == BX_MARKDOWN_SKIP || native_markdown_ignored(name))
        return true;
    bool hidden;
    if (!native_markdown_hidden(context, node, &hidden))
        return false;
    if (hidden)
        return true;
    if (action == BX_MARKDOWN_UNWRAP || native_markdown_name(name, "span") || native_markdown_name(name, "body"))
        return native_markdown_children(context, node, depth + 1);
    if (name.size == 2 && name.data[0] == 'h' && name.data[1] >= '1' && name.data[1] <= '6') {
        return native_markdown_heading(context, node, depth, (size_t)(name.data[1] - '0'));
    }
    if (native_markdown_name(name, "p") || native_markdown_name(name, "div")
        || native_markdown_name(name, "section") || native_markdown_name(name, "article")
        || native_markdown_name(name, "main") || native_markdown_name(name, "header")
        || native_markdown_name(name, "figure") || native_markdown_name(name, "figcaption")
        || native_markdown_name(name, "details") || native_markdown_name(name, "summary")) {
        return native_markdown_block(context, node, depth);
    }
    if (native_markdown_name(name, "br"))
        return bx_markdown_writer_raw(context->output, "\\\n", 2u);
    if (native_markdown_name(name, "hr"))
        return bx_markdown_writer_newlines(context->output, 2u)
            && bx_markdown_writer_raw(context->output, "---", 3u)
            && bx_markdown_writer_newlines(context->output, 2u);
    if (native_markdown_name(name, "strong") || native_markdown_name(name, "b"))
        return native_markdown_wrapped(context, node, depth, "**");
    if (native_markdown_name(name, "em") || native_markdown_name(name, "i"))
        return native_markdown_wrapped(context, node, depth, "*");
    if (native_markdown_name(name, "del") || native_markdown_name(name, "s")
        || native_markdown_name(name, "strike"))
        return native_markdown_wrapped(context, node, depth, "~~");
    if (native_markdown_name(name, "code") || native_markdown_name(name, "samp")
        || native_markdown_name(name, "kbd"))
        return native_markdown_code(context, node, false);
    if (native_markdown_name(name, "pre") || native_markdown_name(name, "listing"))
        return native_markdown_code(context, node, true);
    if (native_markdown_name(name, "a"))
        return native_markdown_link(context, node, depth);
    if (native_markdown_name(name, "img") || native_markdown_name(name, "image"))
        return native_markdown_image(context, node);
    if (native_markdown_name(name, "ul") || native_markdown_name(name, "ol"))
        return native_markdown_list(context, node, depth, native_markdown_name(name, "ol"));
    if (native_markdown_name(name, "li"))
        return native_markdown_list_item(context, node, depth);
    if (native_markdown_name(name, "dl"))
        return native_markdown_block(context, node, depth);
    if (native_markdown_name(name, "dt"))
        return bx_markdown_writer_newlines(context->output, 1u)
            && native_markdown_wrapped(context, node, depth, "**");
    if (native_markdown_name(name, "dd"))
        return bx_markdown_writer_newlines(context->output, 1u)
            && bx_markdown_writer_raw(context->output, ": ", 2u)
            && native_markdown_children(context, node, depth + 1);
    if (native_markdown_name(name, "blockquote"))
        return native_markdown_blockquote(context, node, depth);
    if (native_markdown_name(name, "table"))
        return native_markdown_table(context, node, depth);
    return native_markdown_children(context, node, depth + 1);
}

int bx_fetch_html_markdown_supported(void) {
    return 1;
}

char* bx_fetch_html_to_markdown(const char* base_url, const char* html_data,
                               size_t len, bool absolute_links, size_t* output_len) {
    if (output_len) *output_len = 0;
    if (!html_data) {
        errno = EINVAL;
        return NULL;
    }
    if (len > BX_FETCH_DOCUMENT_PARSE_MAX_BYTES) {
        errno = EFBIG;
        return NULL;
    }
    size_t cap = BX_FETCH_DOCUMENT_PARSE_MAX_BYTES;
    lxa2_limits limits = {.nodes = 2000000, .attributes = 2000000, .bytes = BX_FETCH_DOCUMENT_PARSE_MAX_BYTES};
    lxa2_document document;
    lxa2_span input = {(const uint8_t*)html_data, len};
    if (!native_markdown_status(lxa2_parse_document_bytes(input, cap, cap, cap, limits, &document)))
        return NULL;
    errno = 0;
    BxMarkdownWriter output;
    bx_markdown_writer_init(&output, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    NativeMarkdown context = {
        .nodes = document.tree,
        .output = &output,
        .link_base = absolute_links ? base_url : NULL,
        .site = bx_fetch_markdown_site_for_url(base_url),
        .lore = bx_fetch_lore_markdown_url_matches(base_url),
    };
    char* document_base = NULL;
    MdNode root = {.limit = lxa2_count(document.tree), .view.after = lxa2_count(document.tree)};
    MdNode html, head, body;
    bool ready = markdown_find_child(&context, root, "html", NULL, &html)
        && markdown_find_child(&context, html, "body", NULL, &body);
    if (ready && !body.limit) {
        errno = EINVAL;
        ready = false;
    }
    if (ready)
        ready = markdown_find_child(&context, html, "head", NULL, &head);
    if (ready && absolute_links && base_url) {
        MdNode base;
        ready = markdown_find_child(&context,
            head, "base", "href", &base);
        if (ready && base.limit) {
            lxa2_span href;
            ready = native_markdown_attribute(&context, base, "href", &href);
            if (ready) {
                char* reference = strndup(href.data ? (const char*)href.data : "", href.size);
                if (!reference) {
                    errno = ENOMEM;
                    ready = false;
                }
                else {
                    errno = 0;
                    document_base = bx_fetch_url_resolve(base_url, reference);
                    int failure = errno;
                    free(reference);
                    if (!document_base && failure == ENOMEM)
                        ready = false;
                    if (document_base)
                        context.link_base = document_base;
                }
            }
        }
    }
    bool has_h1 = false;
    bool rendered = ready && body.limit
        && native_markdown_has_h1(&context, body, 0, &has_h1, &(bool){false});
    if (rendered && !has_h1 && !context.lore) {
        MdNode title;
        rendered = markdown_find_child(&context,
            head, "title", NULL, &title)
            && (!title.limit || native_markdown_heading(&context, title, 0, 1u));
    }
    rendered = rendered && native_markdown_children(&context, body, 0);
    char* result = rendered ? bx_markdown_writer_take(&output, output_len) : NULL;
    int failure = errno;
    bx_markdown_writer_clear(&output);
    free(document_base);
    lxa2_destroy(document.tree);
    if (!result) errno = failure ? failure : EINVAL;
    return result;
}
