#include "lib/fetch/html/lore_markdown.h"

/*
 * public-inbox intentionally uses preformatted siblings instead of semantic
 * page regions. Keep its stable reply and mirror boilerplate rules out of the
 * generic HTML mapping.
 */
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include "lib/fetch/html.h"

bool bx_fetch_lore_markdown_url_matches(const char* base_url) {
    if (!base_url)
        return false;
    const char* authority = strstr(base_url, "://");
    if (!authority)
        return false;
    authority += 3;
    static const char host[] = "lore.kernel.org";
    size_t host_length = sizeof(host) - 1u;
    return strncasecmp(authority, host, host_length) == 0 && (authority[host_length] == '\0' || authority[host_length] == '/' || authority[host_length] == '?' || authority[host_length] == '#');
}

static bool lore_text_starts_with(lxa2_span text, const char* prefix) {
    size_t start = 0;
    while (start < text.size && isspace((unsigned char)text.data[start]))
        start++;
    size_t length = strlen(prefix);
    return text.size - start >= length && memcmp(text.data + start, prefix, length) == 0;
}

static bool lore_is_tag(MdNode node, const char* name) {
    return node.view.kind == LXA2_ELEMENT && node.view.data.size == strlen(name) &&
           !memcmp(node.view.data.data, name, node.view.data.size);
}

static lxa2_status lore_pre_is_junk(const lxa2_dom* nodes, MdNode node,
                                     bool* skip, bool* reply_marker) {
    *reply_marker = false;
    *skip = lore_is_tag(node, "pre");
    if (!*skip) return LXA2_OK;
    lxa2_attr id;
    lxa2_status status = md_attribute(nodes, node, "id", &id);
    if (status != LXA2_OK) return status;
    if (id.value.size == 1 && id.value.data[0] == 'R') {
        *reply_marker = true;
        return LXA2_OK;
    }
    struct bx_text_buffer text = {0};
    status = md_text(nodes, node, &text, BX_FETCH_DOCUMENT_PARSE_MAX_BYTES);
    *skip = status == LXA2_OK && lore_text_starts_with((lxa2_span){(const uint8_t*)text.data, text.length},
                                                      "This is a public inbox, see");
    bx_text_buffer_destroy(&text);
    return status;
}

lxa2_status bx_fetch_lore_markdown_skip_node(const lxa2_dom* nodes,
                                               MdNode node, bool* after_reply, bool* skip) {
    if (!nodes || !after_reply || !skip)
        return LXA2_ARGUMENT;
    *skip = false;
    if (!node.limit)
        return LXA2_OK;
    bool reply_marker;
    lxa2_status status = lore_pre_is_junk(nodes, node, skip, &reply_marker);
    if (status != LXA2_OK)
        return status;
    if (reply_marker)
        *after_reply = true;
    if (*skip)
        return LXA2_OK;
    if (*after_reply) {
        *after_reply = !lore_is_tag(node, "hr");
        *skip = true;
        return LXA2_OK;
    }
    if (node.view.kind == LXA2_TEXT) {
        *skip = lore_text_starts_with(node.view.data, "Be sure your reply has a Subject: header");
        return LXA2_OK;
    }
    if (!lore_is_tag(node, "hr")) return LXA2_OK;
    status = md_next(nodes, node, &node);
    while (status == LXA2_OK && node.limit) {
        if (node.view.kind == LXA2_TEXT) {
            lxa2_span text = node.view.data;
            bool whitespace = true;
            for (size_t i = 0; i < text.size; i++) {
                if (!isspace((unsigned char)text.data[i])) {
                    whitespace = false;
                    break;
                }
            }
            if (whitespace) {
                status = md_next(nodes, node, &node);
                continue;
            }
        }
        return lore_pre_is_junk(nodes, node, skip, &reply_marker);
    }
    return status;
}
