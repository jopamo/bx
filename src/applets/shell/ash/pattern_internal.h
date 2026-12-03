#ifndef BX_APPLETS_SHELL_ASH_PATTERN_INTERNAL_H
#define BX_APPLETS_SHELL_ASH_PATTERN_INTERNAL_H

#include <wchar.h>
#include "applets/shell/ash/pattern.h"

size_t ash_pattern_character(const char* text, wint_t* character);
enum ash_pattern_match_result ash_pattern_bracket(const struct ash_pattern_span* span, const char* single, wint_t character, bool fold, int flags, bool bash_names);
enum ash_pattern_match_result ash_pattern_match_extglob(const struct ash_pattern* pattern, const char* value, bool fold, int flags);

#endif
