#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

#include "applets/shell/ash/pattern_internal.h"

/* Lower positive string groups to character transitions and epsilon branches.
 * Edges are indices, not pointers into the growing instruction array. */
enum opcode { ACCEPT, BRANCH, LITERAL, ANY, BRACKET };
struct state {
    enum opcode op;
    size_t next, other;
    wint_t character;
    unsigned char byte; /* Preserve undecodable bytes, which all decode to WEOF. */
    const struct ash_pattern_span* bracket;
};
struct program {
    struct state* states;
    size_t count, capacity;
};

static size_t emit(struct program* p, struct state state) {
    if (p->count == p->capacity) {
        if (p->capacity > SIZE_MAX / sizeof(*p->states) / 2u) {
            errno = ENOMEM;
            return SIZE_MAX;
        }
        size_t capacity = p->capacity ? 2u * p->capacity : 16u;
        struct state* states = realloc(p->states, capacity * sizeof(*states));
        if (states == NULL)
            return SIZE_MAX;
        p->states = states;
        p->capacity = capacity;
    }
    p->states[p->count] = state;
    return p->count++;
}

/* Build each sequence back to front so its continuation is already known.
 * Only compiled group nesting (bounded by ASH_PATTERN_MAX_NESTING) recurses. */
static size_t sequence(struct program* p, const struct ash_pattern_sequence* seq, size_t next) {
    for (size_t i = seq->count; i != 0 && next != SIZE_MAX; --i) {
        const struct ash_pattern_term* term = &seq->terms[i - 1];
        switch (term->kind) {
            case ASH_PATTERN_LITERAL: {
                size_t first = p->count;
                const char* text = term->value.span.text;
                while (*text) {
                    wint_t wc;
                    size_t width = ash_pattern_character(text, &wc);
                    if (emit(p, (struct state){.op = LITERAL, .next = p->count + 1, .character = wc, .byte = (unsigned char)*text}) == SIZE_MAX)
                        return SIZE_MAX;
                    text += width;
                }
                p->states[p->count - 1].next = next;
                next = first;
                break;
            }
            case ASH_PATTERN_BRACKET:
                next = emit(p, (struct state){.op = BRACKET, .next = next, .bracket = &term->value.span});
                break;
            case ASH_PATTERN_ANY_CHARACTER:
                next = emit(p, (struct state){.op = ANY, .next = next});
                break;
            case ASH_PATTERN_ANY_STRING: {
                size_t loop = p->count;
                if (emit(p, (struct state){.op = ANY, .next = loop + 1}) == SIZE_MAX)
                    return SIZE_MAX;
                next = emit(p, (struct state){.op = BRANCH, .next = loop, .other = next});
                break;
            }
            case ASH_PATTERN_EXTGLOB_TERM: {
                enum ash_extglob_operator op = term->value.extglob.operator;
                if (op == ASH_EXTGLOB_NONE_OF) {
                    errno = ENOTSUP;
                    return SIZE_MAX;
                }
                size_t tail = next;
                bool repeat = op == ASH_EXTGLOB_ZERO_OR_MORE || op == ASH_EXTGLOB_ONE_OR_MORE;
                if (repeat && (tail = emit(p, (struct state){.op = BRANCH, .other = next})) == SIZE_MAX)
                    return SIZE_MAX;
                const struct ash_pattern_expression* group = term->value.extglob.expression;
                size_t entry = SIZE_MAX;
                for (size_t j = 0; j < group->count; ++j) {
                    size_t arm = sequence(p, &group->alternatives[j], tail);
                    if (arm == SIZE_MAX)
                        return SIZE_MAX;
                    entry = j == 0 ? arm : emit(p, (struct state){.op = BRANCH, .next = arm, .other = entry});
                    if (entry == SIZE_MAX)
                        return SIZE_MAX;
                }
                if (repeat)
                    p->states[tail].next = entry;
                if (op == ASH_EXTGLOB_ZERO_OR_MORE)
                    next = tail;
                else if (op == ASH_EXTGLOB_ZERO_OR_ONE)
                    next = emit(p, (struct state){.op = BRANCH, .next = entry, .other = next});
                else
                    next = entry;
                break;
            }
            default:
                errno = ENOTSUP;
                return SIZE_MAX;
        }
    }
    return next;
}

struct frontier {
    size_t* items;
    bool* present;
    size_t count;
};
static void add(struct frontier* f, size_t id) {
    if (!f->present[id]) {
        f->present[id] = true;
        f->items[f->count++] = id;
    }
}

static bool literal_matches(const struct state* s, wint_t wc, unsigned char byte, bool fold) {
    if (wc == WEOF || s->character == WEOF)
        return wc == s->character && byte == s->byte;
    return fold ? towlower(wc) == towlower(s->character) : wc == s->character;
}

static enum ash_pattern_match_result execute(const struct program* p, size_t entry, const char* value, bool fold, int flags, bool bash_names) {
    /* p already owns count (larger) instructions, so these products fit. */
    size_t* items = malloc(2 * p->count * sizeof(*items));
    bool* present = calloc(2 * p->count, sizeof(*present));
    if (items == NULL || present == NULL) {
        free(items);
        free(present);
        errno = ENOMEM;
        return ASH_PATTERN_MATCH_ERROR;
    }
    struct frontier current = {items, present, 0}, next = {items + p->count, present + p->count, 0};
    add(&current, entry);
    enum ash_pattern_match_result result = ASH_PATTERN_NO_MATCH;
    while (current.count != 0) {
        wint_t wc = 0;
        size_t width = *value ? ash_pattern_character(value, &wc) : 0;
        char single[MB_LEN_MAX + 1];
        memcpy(single, value, width);
        single[width] = '\0';
        /* Visit each reachable instruction at most once per character, even
         * if a repeated alternative can match the empty string. */
        for (size_t i = 0; i < current.count; ++i) {
            const struct state* s = &p->states[current.items[i]];
            if (s->op == BRANCH) {
                add(&current, s->next);
                add(&current, s->other);
            }
            else if (width == 0) {
                if (s->op == ACCEPT) {
                    result = ASH_PATTERN_MATCH;
                    goto done;
                }
            }
            else if (s->op == BRACKET) {
                enum ash_pattern_match_result r = ash_pattern_bracket(s->bracket, single, wc, fold, flags, bash_names);
                if (r == ASH_PATTERN_MATCH_ERROR) {
                    result = r;
                    goto done;
                }
                if (r == ASH_PATTERN_MATCH)
                    add(&next, s->next);
            }
            else if (s->op == ANY || (s->op == LITERAL && literal_matches(s, wc, (unsigned char)*value, fold))) {
                add(&next, s->next);
            }
        }
        for (size_t i = 0; i < current.count; ++i)
            current.present[current.items[i]] = false;
        current.count = 0;
        struct frontier swap = current;
        current = next;
        next = swap;
        value += width;
    }
done:
    free(items);
    free(present);
    return result;
}

enum ash_pattern_match_result ash_pattern_match_extglob(const struct ash_pattern* pattern, const char* value, bool fold, int flags) {
    struct program p = {0};
    size_t entry = emit(&p, (struct state){.op = ACCEPT});
    if (entry != SIZE_MAX)
        entry = sequence(&p, &pattern->root, entry);
    enum ash_pattern_match_result result = entry == SIZE_MAX ? (errno == ENOTSUP ? ASH_PATTERN_MATCH_UNSUPPORTED : ASH_PATTERN_MATCH_ERROR)
                                                             : execute(&p, entry, value, fold, flags, (pattern->options.flags & ASH_PATTERN_BASH_BRACKET_NAMES) != 0);
    free(p.states);
    return result;
}
