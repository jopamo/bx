#ifndef BX_APPLETS_SHELL_ASH_PATHNAME_EXPANSION_H
#define BX_APPLETS_SHELL_ASH_PATHNAME_EXPANSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Lexical eligibility belongs to a whole field, not a directory component.
 * The backslash state carries across adjacent expansion spans. */
struct ash_pathname_syntax {
    bool escaped;
    bool open_bracket;
    bool candidate;
};

void ash_pathname_scan_span(struct ash_pathname_syntax* syntax, const char* pattern, size_t length, bool quoted_slashes);

struct ash_pathname_matches {
    char** values;
    size_t count;
    size_t capacity;
};

enum ash_pathname_expansion_result {
    ASH_PATHNAME_EXPANSION_ERROR = -1,
    ASH_PATHNAME_EXPANSION_NO_MATCH = 0,
    ASH_PATHNAME_EXPANSION_MATCH,
};

/*
 * Patterns use the shell pattern compiler's backslash-quoted representation.
 * On MATCH, output owns the sorted path vector. NO_MATCH leaves output
 * empty so the expansion policy adapter can preserve or remove the original field.
 */
bool ash_pathname_pattern_may_expand(const char* pattern);
/* With CHECK_LITERAL_CANDIDATES the caller has already classified the field,
 * before dropping shell quotes on pathname separators. A NULL sort setting
 * selects locale name order without fetching metadata. */
enum ash_pathname_expansion_result ash_pathname_expand(const char* pattern, uint32_t flags, const char* sort, struct ash_pathname_matches* output);
void ash_pathname_matches_destroy(struct ash_pathname_matches* matches);

#endif /* BX_APPLETS_SHELL_ASH_PATHNAME_EXPANSION_H */
