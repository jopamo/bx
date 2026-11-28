#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "applets.h"
#include "bx/diag.h"
#include "lib/cli_common.h"
#include "lib/fd_ops.h"
#include "lib/option_scan.h"
#include "lib/size_parse.h"
#include "lib/xreadwrite.h"

enum cmp_status { CMP_EQUAL = 0, CMP_DIFFERENT = 1, CMP_ERROR = 2 };
enum cmp_mode { CMP_FIRST, CMP_LIST, CMP_SILENT };

struct cmp_input {
    const char* name;
    int fd;
    bool eof;
    off_t position;
    dev_t device;
    ino_t inode;
    uintmax_t size_left;
    size_t start, end;
    unsigned char data[16384];
};

/* GNU cmp accepts base-0 numbers and SI/IEC suffixes, saturating on overflow. */
static bool cmp_count(const char* text, uintmax_t* out) {
    while (isspace((unsigned char)*text))
        text++;
    if (*text == '-')
        return false;
    char* suffix;
    uintmax_t value = strtoumax(text, &suffix, 0);
    if (suffix == text) {
        if (*suffix == '\0')
            return false;
        value = 1;
    }
    uintmax_t factor = 1;
    if (*suffix != '\0') {
        if (strchr("kKMGTPEZY", *suffix) == NULL)
            return false;
        switch (bx_size_suffix_multiplier_result(suffix, &factor)) {
            case BX_SIZE_SUFFIX_PARSE_OK:
                break;
            case BX_SIZE_SUFFIX_PARSE_TOO_LARGE:
                *out = value == 0 ? 0 : UINTMAX_MAX;
                return true;
            default:
                return false;
        }
    }
    *out = value > UINTMAX_MAX / factor ? UINTMAX_MAX : value * factor;
    return true;
}

static int cmp_skip(struct cmp_input* input, uintmax_t skip) {
    struct stat st;
    input->position = -1;
    input->size_left = UINTMAX_MAX;
    if (fstat(input->fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t offset = (off_t)skip;
        if (skip >= INTMAX_MAX || offset < 0 || (uintmax_t)offset != skip) {
            input->eof = true;
            input->size_left = 0;
            return 0;
        }
        off_t pos = lseek(input->fd, offset, SEEK_CUR);
        if (pos >= 0) {
            input->position = pos;
            input->device = st.st_dev;
            input->inode = st.st_ino;
            /* Some pseudo-files (e.g. in procfs) report zero but have data. */
            if (st.st_size > 0)
                input->size_left = st.st_size > pos ? (uintmax_t)(st.st_size - pos) : 0;
            return 0;
        }
    }
    if (skip > INTMAX_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    if (skip == 0)
        return 0;

    while (skip != 0) {
        size_t count = skip < sizeof(input->data) ? (size_t)skip : sizeof(input->data);
        ssize_t n = bx_xread(input->fd, input->data, count);
        if (n == 0) {
            input->eof = true;
            return 0;
        }
        if (n < 0)
            return -1;
        skip -= (uintmax_t)n;
    }
    return 0;
}

static int cmp_refill(struct cmp_input* input, uintmax_t remaining) {
    if (input->eof || input->start != input->end)
        return 0;
    size_t count = remaining < sizeof(input->data) ? (size_t)remaining : sizeof(input->data);
    ssize_t n = bx_xread(input->fd, input->data, count);
    if (n < 0)
        return -1;
    input->start = 0;
    input->end = (size_t)n;
    input->eof = n == 0;
    return 0;
}

static void cmp_print_byte(unsigned char byte, char repr[5]) {
    if (byte >= 128) {
        *repr++ = 'M';
        *repr++ = '-';
        byte -= 128;
    }
    if (byte < 32 || byte == 127) {
        *repr++ = '^';
        byte = byte == 127 ? '?' : byte + 64;
    }
    *repr++ = (char)byte;
    *repr = '\0';
}

static bool cmp_stdout_is_null(void) {
    struct stat out, null_device;
    return fstat(STDOUT_FILENO, &out) == 0 && S_ISCHR(out.st_mode) &&
           stat("/dev/null", &null_device) == 0 && S_ISCHR(null_device.st_mode) &&
           out.st_rdev == null_device.st_rdev;
}

static int cmp_finish_output(struct bx_diag_ctx* diag, int status) {
    if (fflush(stdout) == EOF || ferror(stdout)) {
        bx_perror_path(diag, "standard output");
        return CMP_ERROR;
    }
    return status;
}

static int cmp_compare(struct cmp_input* a, struct cmp_input* b, enum cmp_mode mode,
                       bool print_bytes, uintmax_t limit, struct bx_diag_ctx* diag) {
    if (a->position >= 0 && a->position == b->position &&
        a->device == b->device && a->inode == b->inode)
        return CMP_EQUAL;

    bool discard = mode != CMP_SILENT && cmp_stdout_is_null();
    uintmax_t shortest = a->size_left < b->size_left ? a->size_left : b->size_left;
    if ((discard || mode == CMP_SILENT) && a->size_left != UINTMAX_MAX &&
        b->size_left != UINTMAX_MAX && a->size_left != b->size_left && shortest < limit)
        return CMP_DIFFERENT;

    int width = 1;
    if (mode == CMP_LIST) {
        for (uintmax_t max = shortest < limit ? shortest : limit; max >= 10; max /= 10)
            width++;
    }
    uintmax_t bytes = 0, line = 1;
    bool at_line_start = false;
    int status = CMP_EQUAL;
    while (bytes < limit) {
        struct cmp_input* failed = NULL;
        if (cmp_refill(a, limit - bytes) < 0)
            failed = a;
        else if (cmp_refill(b, limit - bytes) < 0)
            failed = b;
        if (failed != NULL) {
            bx_perror_path(diag, failed->name);
            return CMP_ERROR;
        }

        size_t left = a->end - a->start, right = b->end - b->start;
        size_t count = left < right ? left : right;
        if (count == 0) {
            if (left == right)
                break;
            if (mode != CMP_SILENT) {
                const char* name = left == 0 ? a->name : b->name;
                if (bytes == 0)
                    bx_diag(diag, "EOF on '%s' which is empty", name);
                else if (mode == CMP_FIRST && !discard)
                    bx_diag(diag, "EOF on '%s' after byte %" PRIuMAX ", %sline %" PRIuMAX,
                            name, bytes, at_line_start ? "" : "in ", line - at_line_start);
                else
                    bx_diag(diag, "EOF on '%s' after byte %" PRIuMAX, name, bytes);
            }
            return CMP_DIFFERENT;
        }

        const unsigned char* x = a->data + a->start;
        const unsigned char* y = b->data + b->start;
        bool differs = memcmp(x, y, count) != 0;
        if (differs && (mode == CMP_SILENT || discard))
            return CMP_DIFFERENT;
        if (differs || mode == CMP_FIRST) {
            for (size_t i = 0; i < count; i++) {
                if (differs && x[i] != y[i]) {
                    uintmax_t byte = bytes + i + 1;
                    unsigned first = x[i], second = y[i];
                    char x_repr[5], y_repr[5];
                    if (print_bytes) {
                        cmp_print_byte(x[i], x_repr);
                        cmp_print_byte(y[i], y_repr);
                    }
                    if (mode == CMP_FIRST) {
                        if (print_bytes)
                            printf("%s %s differ: byte %" PRIuMAX ", line %" PRIuMAX " is %3o %s %3o %s\n",
                                   a->name, b->name, byte, line, first, x_repr, second, y_repr);
                        else
                            printf("%s %s differ: char %" PRIuMAX ", line %" PRIuMAX "\n",
                                   a->name, b->name, byte, line);
                        return CMP_DIFFERENT;
                    }
                    int printed = print_bytes ?
                        printf("%*" PRIuMAX " %3o %-4s %3o %s\n", width, byte, first, x_repr, second, y_repr) :
                        printf("%*" PRIuMAX " %3o %3o\n", width, byte, first, second);
                    if (printed < 0)
                        return CMP_ERROR;
                    status = CMP_DIFFERENT;
                }
                if (mode == CMP_FIRST && x[i] == '\n' && line != UINTMAX_MAX)
                    line++;
            }
            at_line_start = x[count - 1] == '\n';
        }
        a->start += count;
        b->start += count;
        bytes += count;
    }
    return status;
}

int bx_cmp_main(int argc, char** argv) {
    static const struct bx_option_spec specs[] = {
        {'b', 'b', "print-bytes", BX_OPTION_NO_VALUE},
        {'b', 'c', "print-chars", BX_OPTION_NO_VALUE},
        {'i', 'i', "ignore-initial", BX_OPTION_REQUIRED_VALUE},
        {'l', 'l', "verbose", BX_OPTION_NO_VALUE},
        {'n', 'n', "bytes", BX_OPTION_REQUIRED_VALUE},
        {'s', 's', "silent", BX_OPTION_NO_VALUE},
        {'s', 0, "quiet", BX_OPTION_NO_VALUE},
        {'h', 0, "help", BX_OPTION_NO_VALUE},
        {'v', 'v', "version", BX_OPTION_NO_VALUE},
    };
    struct bx_diag_ctx diag = {.progname = "cmp"};
    uintmax_t skip[2] = {0, 0}, limit = INTMAX_MAX;
    enum cmp_mode mode = CMP_FIRST;
    bool print_bytes = false;
    enum { MAX_OPERANDS = 4 };
    const char* operands[MAX_OPERANDS];
    size_t count = 0;
    struct bx_option_cursor cursor;
    bx_option_cursor_init(&cursor, argv, 1, (size_t)argc, BX_OPTION_ORDERED | BX_OPTION_ABBREVIATE,
                          specs, sizeof(specs) / sizeof(specs[0]));
    struct bx_option_result result;
    while ((result = bx_option_next(&cursor)).event != BX_OPTION_END) {
        if (result.event == BX_OPTION_OPERAND) {
            if (count < MAX_OPERANDS)
                operands[count] = result.token;
            count++;
            continue;
        }
        if (result.event != BX_OPTION_MATCH) {
            if (result.event == BX_OPTION_MISSING_VALUE && result.short_name)
                bx_diag(&diag, "option requires an argument -- '%c'", result.short_name);
            else if (result.event == BX_OPTION_MISSING_VALUE)
                bx_diag(&diag, "option '%s' requires an argument", result.token);
            else if (result.event == BX_OPTION_UNEXPECTED_VALUE)
                bx_diag(&diag, "option '%s' doesn't allow an argument", result.token);
            else if (result.short_name)
                bx_diag(&diag, "invalid option -- '%c'", result.short_name);
            else
                bx_diag(&diag, "unrecognized option '%s'", result.token);
            return CMP_ERROR;
        }
        int ch = result.spec->id;
        switch (ch) {
            case 'b':
                print_bytes = true;
                break;
            case 'i': {
                const char* colon = strchr(result.value, ':');
                char* first = colon != NULL ? strndup(result.value, (size_t)(colon - result.value)) : NULL;
                uintmax_t offsets[2];
                bool valid = colon != NULL ?
                    first != NULL && cmp_count(first, &offsets[0]) &&
                        cmp_count(colon + 1, &offsets[1]) :
                    cmp_count(result.value, &offsets[0]);
                free(first);
                if (!valid) {
                    bx_diag(&diag, "invalid initial offset: '%s'", result.value);
                    return CMP_ERROR;
                }
                if (colon == NULL)
                    offsets[1] = offsets[0] > skip[0] ? offsets[0] : skip[0];
                for (size_t i = 0; i < 2; i++) {
                    if (offsets[i] > skip[i])
                        skip[i] = offsets[i];
                }
                break;
            }
            case 'n': {
                uintmax_t count_limit;
                if (!cmp_count(result.value, &count_limit)) {
                    bx_diag(&diag, "invalid byte limit: '%s'", result.value);
                    return CMP_ERROR;
                }
                if (count_limit < limit)
                    limit = count_limit;
                break;
            }
            case 'l':
            case 's':
                if ((ch == 'l' && mode == CMP_SILENT) || (ch == 's' && mode == CMP_LIST)) {
                    bx_diag(&diag, "-l and -s are incompatible");
                    return CMP_ERROR;
                }
                mode = ch == 'l' ? CMP_LIST : CMP_SILENT;
                break;
            case 'h':
                puts("usage: cmp [OPTIONS] FILE1 [FILE2 [SKIP1 [SKIP2]]]\n"
                     "  -b, --print-bytes         show differing byte values\n"
                     "  -i, --ignore-initial=N[:N] skip initial bytes in each input\n"
                     "  -l, --verbose             list all differing bytes in octal\n"
                     "  -n, --bytes=N             compare at most N bytes\n"
                     "  -s, --silent, --quiet     suppress normal output\n"
                     "  -v, --version             show version information\n"
                     "      --help                show this help\n"
                     "Missing FILE2 or '-' reads standard input. Counts accept suffixes like kB, K and KiB.\n"
                     "Exit status is 0 if equal, 1 if different, 2 on error.");
                return cmp_finish_output(&diag, CMP_EQUAL);
            case 'v':
                bx_cli_print_version(diag.progname);
                return cmp_finish_output(&diag, CMP_EQUAL);
            default:
                return CMP_ERROR;
        }
    }

    if (count < 1 || count > MAX_OPERANDS) {
        bx_diag(&diag, "expected one or two files and optional initial offsets");
        return CMP_ERROR;
    }
    for (size_t i = 2; i < count; i++) {
        uintmax_t offset;
        if (!cmp_count(operands[i], &offset)) {
            bx_diag(&diag, "invalid initial offset: '%s'", operands[i]);
            return CMP_ERROR;
        }
        if (offset > skip[i - 2])
            skip[i - 2] = offset;
    }
    struct cmp_input input[2] = {
        {.name = operands[0], .fd = -1},
        {.name = count > 1 ? operands[1] : "-", .fd = -1},
    };
    bool stdin_file[] = {strcmp(input[0].name, "-") == 0, strcmp(input[1].name, "-") == 0};
    int status = CMP_ERROR;
    for (size_t i = 0; i < 2; i++) {
        if (i == 1 && skip[0] == skip[1] && skip[0] <= INTMAX_MAX &&
            strcmp(input[0].name, input[1].name) == 0) {
            status = CMP_EQUAL;
            goto done;
        }
        input[i].fd = stdin_file[i] ? STDIN_FILENO : bx_fd_open_cloexec(input[i].name, O_RDONLY, 0);
        if (input[i].fd < 0) {
            if (mode != CMP_SILENT)
                bx_perror_path(&diag, input[i].name);
            goto done;
        }
    }
    for (size_t i = 0; i < 2; i++) {
        if (cmp_skip(&input[i], limit == 0 ? 0 : skip[i]) < 0) {
            bx_perror_path(&diag, input[i].name);
            goto done;
        }
    }
    status = cmp_compare(&input[0], &input[1], mode, print_bytes, limit, &diag);
    if (mode != CMP_SILENT)
        status = cmp_finish_output(&diag, status);
done:
    for (size_t i = 0; i < 2; i++) {
        if (!stdin_file[i] && input[i].fd >= 0)
            bx_fd_cleanup(&input[i].fd);
    }
    return status;
}
