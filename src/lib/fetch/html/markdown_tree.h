#ifndef BX_FETCH_MARKDOWN_TREE_H
#define BX_FETCH_MARKDOWN_TREE_H

#include "lib/text_buffer.h"
#include <liblexa2/document.h>
#include <string.h>

/* A child starts at first and the next sibling at view.after. The limit
 * belongs to the parent: never follow a sibling into the next subtree. */
typedef struct {
    lxa2_node view;
    uint32_t first, limit;
} MdNode;

static inline lxa2_status md_at(const lxa2_dom* tree, uint32_t id, uint32_t limit, MdNode* out) {
    *out = (MdNode){0};
    if (id >= limit) return LXA2_OK;
    out->first = id + 1;
    out->limit = limit;
    return lxa2_read(tree, id, &out->view);
}

static inline lxa2_status md_child(const lxa2_dom* tree, MdNode n, MdNode* out) {
    lxa2_status st = md_at(tree, n.first, n.view.after, out);
    if (st == LXA2_OK && out->limit && out->view.kind == LXA2_TEMPLATE_CONTENT)
        *out = (MdNode){0}; /* Owned fragment, not a document child. */
    return st;
}

static inline lxa2_status md_next(const lxa2_dom* tree, MdNode n, MdNode* out) {
    return md_at(tree, n.view.after, n.limit, out);
}

static inline lxa2_status md_attribute(const lxa2_dom* tree, MdNode n, const char* name,
                                       lxa2_attr* out) {
    size_t len = strlen(name);
    *out = (lxa2_attr){0};
    for (uint32_t i = 0; i < n.view.attributes; ++i) {
        lxa2_attr attr;
        lxa2_status st = lxa2_attribute(tree, n.first - 1, i, &attr);
        if (st != LXA2_OK) return st;
        if (attr.name.size == len && !memcmp(attr.name.data, name, len)) {
            *out = attr;
            break;
        }
    }
    return LXA2_OK;
}

static inline lxa2_status md_text(const lxa2_dom* tree, MdNode n, struct bx_text_buffer* out,
                                  size_t limit) {
    for (uint32_t i = n.first; i < n.view.after; ++i) {
        lxa2_node v;
        lxa2_status st = lxa2_read(tree, i, &v);
        if (st != LXA2_OK) return st;
        if (v.kind == LXA2_TEMPLATE_CONTENT) {
            i = v.after - 1;
            continue;
        }
        if (v.kind != LXA2_TEXT) continue;
        if (v.data.size > limit - out->length) return LXA2_LIMIT;
        if (!bx_text_buffer_append_span(out, (const char*)v.data.data, v.data.size))
            return LXA2_NOMEM;
    }
    return LXA2_OK;
}
#endif
