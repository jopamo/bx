#ifndef BX_FETCH_HTML_LORE_MARKDOWN_H
#define BX_FETCH_HTML_LORE_MARKDOWN_H

#include <stdbool.h>

#include "lib/fetch/html/markdown_tree.h"

bool bx_fetch_lore_markdown_url_matches(const char* base_url);
lxa2_status bx_fetch_lore_markdown_skip_node(const lxa2_dom* nodes, MdNode node, bool* after_reply, bool* skip);
#endif
