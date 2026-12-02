#include "lib/fetch/html/site_markdown.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

static bool url_host_matches(const char* url, const char* host, bool allow_subdomains) {
    if (!url)
        return false;
    const char* authority = strstr(url, "://");
    if (!authority)
        return false;
    authority += 3;
    const char* end = authority + strcspn(authority, "/?#");
    const char* port = memchr(authority, ':', (size_t)(end - authority));
    if (port)
        end = port;
    size_t authority_length = (size_t)(end - authority);
    size_t host_length = strlen(host);
    if (authority_length == host_length)
        return strncasecmp(authority, host, host_length) == 0;
    return allow_subdomains && authority_length > host_length && authority[authority_length - host_length - 1u] == '.' &&
           strncasecmp(end - host_length, host, host_length) == 0;
}

BxFetchMarkdownSite bx_fetch_markdown_site_for_url(const char* base_url) {
    if (url_host_matches(base_url, "docs.kernel.org", false))
        return BX_FETCH_MARKDOWN_SITE_KERNEL_SPHINX;
    if (url_host_matches(base_url, "man7.org", true))
        return BX_FETCH_MARKDOWN_SITE_MAN7;
    if (url_host_matches(base_url, "rfc-editor.org", true))
        return BX_FETCH_MARKDOWN_SITE_RFC_EDITOR;
    if (url_host_matches(base_url, "wikipedia.org", true))
        return BX_FETCH_MARKDOWN_SITE_WIKIPEDIA;
    return BX_FETCH_MARKDOWN_SITE_GENERIC;
}

/*
 * Site-specific presentation chrome is bx policy. Keep this separate from
 * the parser's generic element and attribute representation.
 */

static bool equals(const unsigned char* value, size_t length, const char* word) {
    return length == strlen(word) && memcmp(value, word, length) == 0;
}

BxMarkdownAction bx_fetch_markdown_element(BxFetchMarkdownSite site, bool hr,
    const unsigned char* classes, size_t length, const unsigned char* id, size_t id_length) {
    static const char* const kernel[] = {"language-selection", "headerlink", "footer"};
    static const char* const man7[] = {"end-man-text", "nav-bar", "nav-end", "sec-table", "section-dir",
                                      "top-link", "footer"};
    static const char* const rfc[] = {"pilcrow", "toplink"};
    static const char* const wiki[] = {"catlinks", "metadata", "mw-editsection", "mw-cite-backlink",
                                      "mw-jump-link", "mw-valign-text-top", "navbox", "noprint",
                                      "printfooter", "vector-column-end", "vector-column-start",
                                      "vector-header-container", "vertical-navbox"};
    const char* const* names;
    size_t count;
    switch (site) {
        case BX_FETCH_MARKDOWN_SITE_KERNEL_SPHINX:
            names = kernel;
            count = sizeof(kernel) / sizeof(*kernel);
            break;
        case BX_FETCH_MARKDOWN_SITE_MAN7:
            names = man7;
            count = sizeof(man7) / sizeof(*man7);
            break;
        case BX_FETCH_MARKDOWN_SITE_RFC_EDITOR:
            if (equals(id, id_length, "section-toc.1"))
                return BX_MARKDOWN_SKIP;
            names = rfc;
            count = sizeof(rfc) / sizeof(*rfc);
            break;
        case BX_FETCH_MARKDOWN_SITE_WIKIPEDIA:
            if (equals(id, id_length, "p-lang-btn"))
                return BX_MARKDOWN_SKIP;
            names = wiki;
            count = sizeof(wiki) / sizeof(*wiki);
            break;
        default:
            return BX_MARKDOWN_KEEP;
    }
    BxMarkdownAction action = BX_MARKDOWN_KEEP;
    for (size_t at = 0; at < length;) {
        if (isspace(classes[at])) {
            at++;
            continue;
        }
        size_t first = at++;
        while (at < length && !isspace(classes[at])) at++;
        const unsigned char* word = classes + first;
        size_t n = at - first;
        if (hr && site == BX_FETCH_MARKDOWN_SITE_MAN7 && equals(word, n, "end-man-text"))
            return BX_MARKDOWN_END_MANUAL;
        for (size_t i = 0; i < count; i++) {
            if (equals(word, n, names[i])) {
                /* A later class on this hr may be the sibling boundary. */
                if (!hr || site != BX_FETCH_MARKDOWN_SITE_MAN7)
                    return BX_MARKDOWN_SKIP;
                action = BX_MARKDOWN_SKIP;
                break;
            }
        }
        if (site == BX_FETCH_MARKDOWN_SITE_RFC_EDITOR && equals(word, n, "selfRef"))
            action = BX_MARKDOWN_UNWRAP;
    }
    return action;
}
