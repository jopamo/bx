#ifndef BX_FETCH_HTML_SITE_MARKDOWN_H
#define BX_FETCH_HTML_SITE_MARKDOWN_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    BX_FETCH_MARKDOWN_SITE_GENERIC = 0,
    BX_FETCH_MARKDOWN_SITE_KERNEL_SPHINX,
    BX_FETCH_MARKDOWN_SITE_MAN7,
    BX_FETCH_MARKDOWN_SITE_RFC_EDITOR,
    BX_FETCH_MARKDOWN_SITE_WIKIPEDIA,
} BxFetchMarkdownSite;

typedef enum {
    BX_MARKDOWN_KEEP, BX_MARKDOWN_SKIP, BX_MARKDOWN_UNWRAP, BX_MARKDOWN_END_MANUAL
} BxMarkdownAction;

BxFetchMarkdownSite bx_fetch_markdown_site_for_url(const char* base_url);

/* Classify one element from borrowed attributes. END_MANUAL also hides later
 * element siblings, but not text siblings or nodes in another parent. */
BxMarkdownAction bx_fetch_markdown_element(BxFetchMarkdownSite site, bool hr,
    const unsigned char* classes, size_t length, const unsigned char* id, size_t id_length);
#endif
