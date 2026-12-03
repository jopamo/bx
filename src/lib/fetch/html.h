#ifndef BX_FETCH_HTML_H
#define BX_FETCH_HTML_H

/* BX_FETCH_HEADER_OWNER: crawl */
/* BX_FETCH_HEADER_CONSUMERS: crawl, core */

/*
 * Layering contract:
 * - HTML/CSS link extraction and rewrite stays in crawl parsing code.
 * - Core provides policy decisions via callbacks and does not parse markup
 *   directly.
 *
 * Ownership and lifetime:
 * - Keep the complete input alive and unchanged until the call returns, including
 *   while base/link/rewrite callbacks run.
 * - Callback URL arguments are borrowed and only valid during the callback.
 * - BxFetchLinkRewriteCallback must return a heap string on rewrite; ownership of
 *   the returned string is transferred to the parser.
 * - bx_fetch_html_convert_links() returns a heap buffer owned by the caller.
 */

#include <stddef.h>
#include <stdbool.h>

/*
 * Parsing requires a complete document and never falls back to a prefix.
 * Callers must reject larger inputs before allocating a parser buffer; parser
 * entry points enforce the same boundary for direct API use. The liblexa2
 * source selector and document builder accept different HTML subsets. An
 * unsupported operation fails with ENOTSUP; there is no legacy fallback.
 */
#ifndef BX_FETCH_DOCUMENT_PARSE_LIMIT_TEXT
#define BX_FETCH_DOCUMENT_PARSE_LIMIT_TEXT "16 MiB"
#endif
#ifndef BX_FETCH_DOCUMENT_PARSE_MAX_BYTES
#define BX_FETCH_DOCUMENT_PARSE_MAX_BYTES ((size_t)16 * 1024u * 1024u)
#endif

/* `url` is transient; copy it if it must outlive the callback. */
typedef void (*BxFetchLinkCallback)(void* userdata, const char* url);

typedef enum {
    BX_FETCH_HTML_LINK_NAVIGATION = 0,
    BX_FETCH_HTML_LINK_REQUISITE,
} BxFetchHtmlLinkKind;

/* `url` is transient; copy it if it must outlive the callback. */
typedef void (*BxFetchHtmlLinkCallback)(void* userdata, const char* url, BxFetchHtmlLinkKind kind);
/* Called once, before links, for the first base[href]. Nonzero aborts parsing. */
typedef int (*BxFetchHtmlBaseCallback)(void* userdata, const char* href);

/*
 * `url` is transient input.
 * Return NULL to keep the original URL, or a heap-allocated replacement string.
 */
typedef char* (*BxFetchLinkRewriteCallback)(void* userdata, const char* url);

/* Extract effective source attributes in source order, excluding template
 * contents. Recovery does not add or reorder events. Distinguish navigation
 * links from embedded requisites; callers own URL resolution. */
int bx_fetch_html_extract_links(const char* html_data, size_t len, BxFetchHtmlLinkCallback cb, void* userdata, BxFetchHtmlBaseCallback base_cb);
/* Rewrite effective source attributes in source order, excluding templates.
 * Replacement URLs must be valid UTF-8. Escape them in the confirmed source
 * encoding; fail with ENOTSUP if no faithful spelling exists. Preserve
 * original bytes outside replaced spans.
 * Returned buffer is heap-allocated and must be freed by the caller.
 * Optional output_len receives its byte length, or zero on failure. */
/* With base_cb, base hrefs become "./" after resolving their original value. */
char* bx_fetch_html_convert_links(const char* html_data, size_t len, BxFetchLinkRewriteCallback cb, void* userdata, BxFetchHtmlBaseCallback base_cb, size_t* output_len);
/* Converts one complete HTML document to bounded UTF-8 Markdown.
 * absolute_links resolves links/images against base_url and the first HTML
 * base href. Explicit schemes and unresolvable references remain unchanged. */
char* bx_fetch_html_to_markdown(const char* base_url, const char* html_data, size_t len, bool absolute_links, size_t* output_len);
/* False when bx was built without an HTML parser. */
int bx_fetch_html_markdown_supported(void);
/* Extraction returns lexical references; callers own URL resolution. */
int bx_fetch_css_extract_links(const char* css_data, size_t len, BxFetchLinkCallback cb, void* userdata);

#endif  // BX_FETCH_HTML_H
