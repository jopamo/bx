#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <wchar.h>
#include <stdint.h>
#include <unistd.h>

#include "applets.h"
#include "bx/diag.h"
#include "bx/libbx.h"
#include "lib/cli_common.h"
#include "lib/fopen_dash.h"
#include "lib/line_writer.h"
#include "lib/option_scan.h"

enum cut_mode { CUT_MODE_BYTES, CUT_MODE_CHARS, CUT_MODE_FIELDS, CUT_MODE_NONE };

enum {
    BX_CUT_OPT_COMPLEMENT = 256,
    BX_CUT_OPT_OUTPUT_DELIMITER,
    BX_CUT_OPT_HELP,
    BX_CUT_OPT_VERSION,
};

struct range {
    size_t start;
    size_t end;
};

struct bx_cut_options {
    enum cut_mode mode;
    struct range* ranges;
    size_t num_ranges;
    char delimiter;
    bool only_delimited;
    bool complement;
    const char* output_delimiter;
    char default_output_delimiter[2];
    bool zero_terminated;
    bool show_help;
    bool show_version;
};

static void bx_cut_print_help(FILE* stream, const char* progname) {
    fprintf(stream, "Usage: %s OPTION... [FILE]...\n", progname);
    fprintf(stream, "Print selected parts of lines from each FILE to standard output.\n");
    fprintf(stream, "\n");
    fprintf(stream, "With no FILE, or when FILE is -, read standard input.\n");
    fprintf(stream, "\n");
    fprintf(stream, "Mandatory arguments to long options are mandatory for short options too.\n");
    fprintf(stream, "  -b, --bytes=LIST         select only these bytes\n");
    fprintf(stream, "  -c, --characters=LIST    select only these characters\n");
    fprintf(stream, "  -d, --delimiter=DELIM    use DELIM instead of TAB for field delimiter\n");
    fprintf(stream, "  -f, --fields=LIST        select only these fields; also print any line\n");
    fprintf(stream, "                             that contains no delimiter character, unless\n");
    fprintf(stream, "                             the -s option is specified\n");
    fprintf(stream, "  -n                       (ignored)\n");
    fprintf(stream, "      --complement         complement the set of selected bytes, characters\n");
    fprintf(stream, "                             or fields\n");
    fprintf(stream, "  -s, --only-delimited     do not print lines not containing delimiters\n");
    fprintf(stream, "      --output-delimiter=STRING  use STRING as the output delimiter\n");
    fprintf(stream, "                            the default is to use the input delimiter\n");
    fprintf(stream, "  -z, --zero-terminated    line delimiter is NUL, not newline\n");
    fprintf(stream, "      --help     display this help and exit\n");
    fprintf(stream, "      --version  output version information and exit\n");
    fprintf(stream, "\n");
    fprintf(stream, "Use one, and only one of -b, -c or -f.  Each LIST is made up of one\n");
    fprintf(stream, "range, or many ranges separated by commas.  Selected input is written\n");
    fprintf(stream, "in the same order that it is read, and is written exactly once.\n");
    fprintf(stream, "Each range is one of:\n");
    fprintf(stream, "\n");
    fprintf(stream, "  N     N'th byte, character or field, counted from 1\n");
    fprintf(stream, "  N-    from N'th byte, character or field, to end of line\n");
    fprintf(stream, "  N-M   from N'th to M'th (inclusive) byte, character or field\n");
    fprintf(stream, "  -M    from first to M'th (inclusive) byte, character or field\n");
}

static int compare_ranges(const void* a, const void* b) {
    const struct range* ra = a;
    const struct range* rb = b;
    if (ra->start < rb->start)
        return -1;
    if (ra->start > rb->start)
        return 1;
    return 0;
}

static void bx_cut_free_ranges(struct bx_cut_options* options) {
    free(options->ranges);
    options->ranges = NULL;
    options->num_ranges = 0;
}

static bool cut_parse_list_number(const char* text, size_t* value_out) {
    if (text == NULL || text[0] == '\0' || text[0] == '-' || value_out == NULL) {
        return false;
    }

    errno = 0;
    char* end = NULL;
    uintmax_t value = strtoumax(text, &end, 10);
    if (errno != 0 || end == text || end == NULL || *end != '\0' ||
        value == 0 || value > (uintmax_t)SIZE_MAX) {
        return false;
    }

    *value_out = (size_t)value;
    return true;
}

static bool parse_list(const char* list, struct bx_cut_options* options, struct bx_diag_ctx* diag) {
    char* copy = xstrdup(list);
    size_t count = 1;
    for (const char* c = list; *c; c++)
        if (*c == ',')
            count++;

    options->ranges = xmalloc(count * sizeof(struct range));
    options->num_ranges = 0;

    char* tok_start = copy;
    while (tok_start) {
        char* tok_end = strchr(tok_start, ',');
        if (tok_end)
            *tok_end = '\0';

        if (*tok_start != '\0') {
            struct range r = {0, SIZE_MAX};
            char* dash = strchr(tok_start, '-');
            if (dash) {
                *dash = '\0';
                char* start_s = tok_start;
                char* end_s = dash + 1;

                if (*start_s != '\0') {
                    size_t val = 0;
                    if (!cut_parse_list_number(start_s, &val)) {
                        bx_diag(diag, "invalid byte, character or field list");
                        bx_cut_free_ranges(options);
                        free(copy);
                        return false;
                    }
                    r.start = val;
                }
                else {
                    r.start = 1;
                }

                if (*end_s != '\0') {
                    size_t val = 0;
                    if (!cut_parse_list_number(end_s, &val)) {
                        bx_diag(diag, "invalid byte, character or field list");
                        bx_cut_free_ranges(options);
                        free(copy);
                        return false;
                    }
                    r.end = val;
                }
            }
            else {
                size_t val = 0;
                if (!cut_parse_list_number(tok_start, &val)) {
                    bx_diag(diag, "invalid byte, character or field list");
                    bx_cut_free_ranges(options);
                    free(copy);
                    return false;
                }
                r.start = r.end = val;
            }

            if (r.start > r.end && r.end != SIZE_MAX) {
                bx_diag(diag, "invalid decreasing range");
                bx_cut_free_ranges(options);
                free(copy);
                return false;
            }

            options->ranges[options->num_ranges++] = r;
        }

        tok_start = tok_end ? tok_end + 1 : NULL;
    }

    free(copy);

    if (options->num_ranges == 0) {
        bx_diag(diag, "missing list of fields");
        bx_cut_free_ranges(options);
        return false;
    }

    // Sort and merge ranges
    qsort(options->ranges, options->num_ranges, sizeof(struct range), compare_ranges);

    size_t j = 0;
    for (size_t i = 1; i < options->num_ranges; i++) {
        if (options->ranges[i].start <= options->ranges[j].end || (options->ranges[j].end != SIZE_MAX && options->ranges[i].start == options->ranges[j].end + 1)) {
            if (options->ranges[i].end > options->ranges[j].end || options->ranges[i].end == SIZE_MAX) {
                options->ranges[j].end = options->ranges[i].end;
            }
        }
        else {
            j++;
            options->ranges[j] = options->ranges[i];
        }
    }
    options->num_ranges = j + 1;

    return true;
}

static bool bx_cut_parse_options(int argc, char** argv, struct bx_cut_options* options,
                                 const char** paths, size_t* count, struct bx_diag_ctx* diag) {
    static const struct bx_option_spec specs[] = {
        {'b', 'b', "bytes", BX_OPTION_REQUIRED_VALUE},
        {'c', 'c', "characters", BX_OPTION_REQUIRED_VALUE},
        {'d', 'd', "delimiter", BX_OPTION_REQUIRED_VALUE},
        {'f', 'f', "fields", BX_OPTION_REQUIRED_VALUE},
        {'n', 'n', NULL, BX_OPTION_NO_VALUE},
        {'s', 's', "only-delimited", BX_OPTION_NO_VALUE},
        {'z', 'z', "zero-terminated", BX_OPTION_NO_VALUE},
        {BX_CUT_OPT_COMPLEMENT, 0, "complement", BX_OPTION_NO_VALUE},
        {BX_CUT_OPT_OUTPUT_DELIMITER, 0, "output-delimiter", BX_OPTION_REQUIRED_VALUE},
        {BX_CUT_OPT_HELP, 0, "help", BX_OPTION_NO_VALUE},
        {BX_CUT_OPT_VERSION, 0, "version", BX_OPTION_NO_VALUE},
    };

    const char* list_str = NULL;
    struct bx_option_cursor cursor;
    bx_option_cursor_init(&cursor, argv, argc > 0 ? 1u : 0u, (size_t)argc,
                          BX_OPTION_ORDERED | BX_OPTION_ABBREVIATE, specs, sizeof(specs) / sizeof(specs[0]));
    struct bx_option_result option;
    while ((option = bx_option_next(&cursor)).event != BX_OPTION_END) {
        if (option.event == BX_OPTION_OPERAND) {
            paths[(*count)++] = option.token;
            continue;
        }
        if (option.event != BX_OPTION_MATCH) {
            if (option.event == BX_OPTION_MISSING_VALUE && option.short_name)
                bx_diag(diag, "option requires an argument -- '%c'", option.short_name);
            else if (option.event == BX_OPTION_MISSING_VALUE)
                bx_diag(diag, "option '%s' requires an argument", option.token);
            else if (option.short_name)
                bx_diag(diag, "invalid option -- '%c'", option.short_name);
            else
                bx_diag(diag, "unrecognized option '%s'", option.token);
            return false;
        }

        switch (option.spec->id) {
            case 'b':
                if (options->mode != CUT_MODE_NONE) {
                    bx_diag(diag, "only one type of list may be specified");
                    return false;
                }
                options->mode = CUT_MODE_BYTES;
                list_str = option.value;
                break;
            case 'c':
                if (options->mode != CUT_MODE_NONE) {
                    bx_diag(diag, "only one type of list may be specified");
                    return false;
                }
                options->mode = CUT_MODE_CHARS;
                list_str = option.value;
                break;
            case 'f':
                if (options->mode != CUT_MODE_NONE) {
                    bx_diag(diag, "only one type of list may be specified");
                    return false;
                }
                options->mode = CUT_MODE_FIELDS;
                list_str = option.value;
                break;
            case 'd':
                if (!option.value[0] || option.value[1]) {
                    bx_diag(diag, "the delimiter must be a single character");
                    return false;
                }
                options->delimiter = option.value[0];
                break;
            case 'n':
                break;  // ignored
            case 's':
                options->only_delimited = true;
                break;
            case 'z':
                options->zero_terminated = true;
                break;
            case BX_CUT_OPT_COMPLEMENT:
                options->complement = true;
                break;
            case BX_CUT_OPT_OUTPUT_DELIMITER:
                options->output_delimiter = option.value;
                break;
            case BX_CUT_OPT_HELP:
                options->show_help = true;
                return true;
            case BX_CUT_OPT_VERSION:
                options->show_version = true;
                return true;
        }
    }

    if (options->mode == CUT_MODE_NONE) {
        bx_diag(diag, "you must specify a list of bytes, characters, or fields");
        return false;
    }

    if (!parse_list(list_str, options, diag))
        return false;

    if (!options->output_delimiter) {
        options->default_output_delimiter[0] = options->delimiter;
        options->output_delimiter = (options->mode == CUT_MODE_FIELDS) ? options->default_output_delimiter : "";
    }

    return true;
}

/* Positions increase within a record; merged ranges never need revisiting. */
static bool bx_cut_selected(const struct bx_cut_options* options, size_t pos, size_t* range) {
    while (*range < options->num_ranges && pos > options->ranges[*range].end)
        (*range)++;
    bool selected = *range < options->num_ranges && pos >= options->ranges[*range].start;
    return selected != options->complement;
}

static bool bx_cut_write_error(struct bx_diag_ctx* diag) {
    bx_diag(diag, "write error: %s", strerror(errno));
    return false;
}

static bool bx_cut_write(
    struct bx_line_writer* writer,
    const void* data,
    size_t length,
    struct bx_diag_ctx* diag
) {
    if (!bx_line_writer_write(writer, data, length)) {
        return bx_cut_write_error(diag);
    }
    return true;
}

static bool bx_cut_write_record_delimiter(
    struct bx_line_writer* writer,
    const struct bx_cut_options* options,
    struct bx_diag_ctx* diag
) {
    if (!bx_line_writer_putc(writer, options->zero_terminated ? '\0' : '\n')) {
        return bx_cut_write_error(diag);
    }
    return true;
}

static bool bx_cut_line_bytes(
    const char* line,
    size_t len,
    struct bx_cut_options* options,
    struct bx_line_writer* writer,
    struct bx_diag_ctx* diag
) {
    if (!options->complement) {
        for (size_t i = 0; i < options->num_ranges; i++) {
            size_t start = options->ranges[i].start;
            size_t end = options->ranges[i].end;

            if (start > len) {
                break;
            }
            if (end > len) {
                end = len;
            }
            if (start <= end && !bx_cut_write(writer, line + start - 1u, end - start + 1u, diag)) {
                return false;
            }
        }
    }
    else {
        size_t next = 1;

        for (size_t i = 0; i < options->num_ranges && next <= len; i++) {
            size_t start = options->ranges[i].start;
            size_t end = options->ranges[i].end;

            if (start > next) {
                size_t write_end = start - 1u;
                if (write_end > len) {
                    write_end = len;
                }
                if (!bx_cut_write(writer, line + next - 1u, write_end - next + 1u, diag)) {
                    return false;
                }
            }
            if (end == SIZE_MAX) {
                next = len + 1u;
                break;
            }
            if (end + 1u > next) {
                next = end + 1u;
            }
        }
        if (next <= len && !bx_cut_write(writer, line + next - 1u, len - next + 1u, diag)) {
            return false;
        }
    }

    return bx_cut_write_record_delimiter(writer, options, diag);
}

static bool bx_cut_line_chars(const char* line, size_t len, struct bx_cut_options* options,
                              struct bx_line_writer* writer, struct bx_diag_ctx* diag) {
    mbstate_t state = {0};
    size_t range = 0;
    for (size_t offset = 0, pos = 1; offset < len; pos++) {
        size_t width = mbrlen(line + offset, len - offset, &state);
        if (width == (size_t)-1 || width == (size_t)-2) {
            /* Preserve an ill-formed byte as one position and resynchronize. */
            memset(&state, 0, sizeof(state));
            width = 1;
        }
        else if (!width)
            width = 1;
        if (bx_cut_selected(options, pos, &range) && !bx_cut_write(writer, line + offset, width, diag))
            return false;
        offset += width;
    }
    return bx_cut_write_record_delimiter(writer, options, diag);
}

/* Avoid a memchr call per short field, but bound the scalar prefix. */
static const char* bx_cut_next_delimiter(const char* start, const char* end, char delimiter) {
    for (size_t i = 0; i < 8; i++) {
        if (start == end)
            return NULL;
        if (*start == delimiter)
            return start;
        start++;
    }
    return memchr(start, delimiter, (size_t)(end - start));
}

static bool cut_line(
    char* line,
    ssize_t len,
    struct bx_cut_options* options,
    struct bx_line_writer* writer,
    struct bx_diag_ctx* diag
) {
    if (len > 0 && line[len - 1] == (options->zero_terminated ? '\0' : '\n')) {
        len--;
    }
    size_t content_len = (size_t)len;

    if (options->mode == CUT_MODE_CHARS && MB_CUR_MAX > 1)
        return bx_cut_line_chars(line, content_len, options, writer, diag);
    if (options->mode != CUT_MODE_FIELDS) {
        return bx_cut_line_bytes(line, content_len, options, writer, diag);
    }

    const char* end = line + content_len;
    const char* delimiter = memchr(line, options->delimiter, content_len);
    if (delimiter == NULL) {
        if (!options->only_delimited) {
            if (!bx_cut_write(writer, line, content_len, diag)) {
                return false;
            }
            return bx_cut_write_record_delimiter(writer, options, diag);
        }
        return true;
    }

    size_t range = 0;
    bool first = true;
    const char* start = line;
    for (size_t field = 1;; field++) {
        const char* stop = delimiter != NULL ? delimiter : end;
        if (bx_cut_selected(options, field, &range)) {
            if (!first && !bx_line_writer_puts(writer, options->output_delimiter))
                return bx_cut_write_error(diag);
            if (!bx_cut_write(writer, start, (size_t)(stop - start), diag))
                return false;
            first = false;
        }
        if (delimiter == NULL || (!options->complement && field == options->ranges[options->num_ranges - 1].end))
            break;
        start = delimiter + 1;
        delimiter = bx_cut_next_delimiter(start, end, options->delimiter);
    }
    return bx_cut_write_record_delimiter(writer, options, diag);
}

int bx_cut_main(int argc, char** argv) {
    struct bx_cut_options options = {.mode = CUT_MODE_NONE, .delimiter = '\t'};
    struct bx_diag_ctx diag = {.progname = "cut"};
    const char** paths = argc > 1 ? calloc((size_t)(argc - 1), sizeof(*paths)) : NULL;
    if (argc > 1 && paths == NULL) {
        bx_diag(&diag, "memory exhausted");
        return diag.exit_status;
    }
    size_t count = 0;

    if (!bx_cut_parse_options(argc, argv, &options, paths, &count, &diag))
        goto done;
    if (options.show_help) {
        bx_cut_print_help(stdout, diag.progname);
        goto done;
    }
    if (options.show_version) {
        bx_cli_print_version(diag.progname);
        goto done;
    }

    if (options.mode == CUT_MODE_CHARS && !setlocale(LC_CTYPE, "")) {
        bx_diag(&diag, "cannot select character locale");
        goto done;
    }

    int delimiter = options.zero_terminated ? '\0' : '\n';

    char* line = NULL;
    size_t line_cap = 0;
    bool ok = true;
    char output_buffer[8192];
    struct bx_line_writer writer;
    bx_line_writer_init(&writer, STDOUT_FILENO, output_buffer, sizeof(output_buffer));

    size_t files = count == 0 ? 1u : count;
    for (size_t i = 0; ok && i < files; i++) {
        const char* filename = count == 0 ? "-" : paths[i];
        bool is_stdio = false;
        FILE* f = bx_fopen_dash(filename, "r", &is_stdio);
        if (!f) {
            bx_diag(&diag, "%s: %s", filename, strerror(errno));
            continue;
        }

        ssize_t len;
        while ((len = getdelim(&line, &line_cap, delimiter, f)) != -1) {
            if (!cut_line(line, len, &options, &writer, &diag)) {
                ok = false;
                break;
            }
        }

        bx_fclose_nonstdio(f, is_stdio);
    }

    if (ok && bx_line_writer_error(&writer) == 0 && !bx_line_writer_flush(&writer)) {
        bx_cut_write_error(&diag);
    }

    free(line);
done:
    free(paths);
    bx_cut_free_ranges(&options);
    return diag.exit_status;
}
