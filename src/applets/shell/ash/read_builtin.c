#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "applets/shell/ash/command.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/field_split.h"
#include "applets/shell/ash/read_builtin.h"
#include "applets/shell/ash/shell_context.h"
#include "applets/shell/ash/traps.h"
#include "applets/shell/ash/variables.h"
#include "bx/diag.h"
#include "lib/size_parse.h"
#include "lib/text_buffer.h"
#include "lib/time_parse.h"

struct ash_read_line {
    struct bx_text_buffer text;
    struct bx_text_buffer quoted;
    const char* ifs;
    size_t ifs_length;
    bool bash;
};

static bool ash_read_space(const struct ash_read_line* line, size_t position) {
    if (position >= line->text.length || line->quoted.data[position])
        return false;
    unsigned char byte = (unsigned char)line->text.data[position];
    if (line->bash && (byte == '\r' || byte == '\f' || byte == '\v'))
        return strchr(line->ifs, byte) != NULL;
    return ash_ifs_whitespace(line->ifs, byte);
}

static size_t ash_read_delimiter(const struct ash_read_line* line, size_t position) {
    if (position == line->text.length || line->quoted.data[position])
        return 0u;
    size_t width = ash_ifs_delimiter_length(line->ifs, line->ifs_length, line->text.data + position, line->text.length - position);
    for (size_t i = 1u; i < width; i++) {
        if (line->quoted.data[position + i])
            return 0u;
    }
    return width;
}

/* Retain offsets: the final variable may need the original intervening delimiters. */
static bool ash_read_field(const struct ash_read_line* line, size_t* cursor, size_t* begin, size_t* end) {
    size_t position = *cursor;
    while (ash_read_space(line, position))
        position++;
    *begin = *end = position;
    if (position == line->text.length) {
        *cursor = position;
        return false;
    }
    mbstate_t state = {0};
    while (position < line->text.length && ash_read_delimiter(line, position) == 0u)
        position += ash_character_width(line->text.data + position, line->text.length - position, &state);
    *end = position;
    while (ash_read_space(line, position))
        position++;
    position += ash_read_delimiter(line, position);
    while (ash_read_space(line, position))
        position++;
    *cursor = position;
    return true;
}

static int ash_read_input(struct ash_shell* shell, int fd, struct ash_read_line* line, bool raw, char delimiter,
                          const struct timespec* deadline) {
    bool escaped = false;
    for (;;) {
        /* Do not read ahead into the next command when stdin also holds the script. */
        char byte;
        struct timespec remaining;
        if (deadline != NULL) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
                return -1;
            if (!bx_time_timespec_remaining(deadline, &now, &remaining)) {
                errno = EOVERFLOW;
                return -1;
            }
            if (remaining.tv_sec == 0 && remaining.tv_nsec == 0)
                return 128 + SIGALRM;
        }
        int wait = ash_trap_signal_wait_readable(shell, fd, deadline ? &remaining : NULL);
        if (wait < 0)
            return -1;
        if (wait > 0)
            return 128 + SIGALRM;
        ssize_t count = read(fd, &byte, 1u);
        if (count < 0)
            return -1;
        if (count == 0)
            return 1;
        if (!escaped && byte == delimiter)
            return 0;
        if (byte == '\0')
            continue;
        if (!raw && !escaped && byte == '\\') {
            escaped = true;
            continue;
        }
        if (escaped && byte == '\n') {
            escaped = false;
            continue;
        }
        if (!bx_text_buffer_append_char(&line->text, byte) || !bx_text_buffer_append_char(&line->quoted, escaped ? 1 : 0))
            return -1;
        escaped = false;
    }
}

static bool ash_read_select_fd(struct ash_shell* shell, const char* value, int* selected) {
    uintmax_t number;
    if (!bx_size_parse_uint(value, &number) || number > INT_MAX) {
        ash_diag(shell, "read: %s: invalid file descriptor specification", value);
        return false;
    }
    int fd = (int)number;
    /* Script and redirection-save descriptors are shell-owned (CLOEXEC).
     * Only borrow descriptors visible to child commands. */
    int flags = fcntl(fd, F_GETFD);
    int error = flags < 0 ? errno : (flags & FD_CLOEXEC) ? EBADF : 0;
    if (error == 0) {
        flags = fcntl(fd, F_GETFL);
        error = flags < 0 ? errno : (flags & O_ACCMODE) == O_WRONLY ? EBADF : 0;
    }
    if (error != 0) {
        ash_diag(shell, "read: %d: invalid file descriptor: %s", fd, bx_strerror(error));
        return false;
    }
    *selected = fd;
    return true;
}

int ash_read_builtin(struct ash_shell* shell, const struct ash_command* command) {
    bool raw = false;
    bool bash = ash_shell_policy_is_bash(&shell->policy);
    int fd = STDIN_FILENO;
    char delimiter = '\n';
    bool timed = false;
    uint64_t timeout_ns = 0u;
    size_t index = 1u;
    for (; index < command->word_count; index++) {
        const char* option = command->words[index];
        if (strcmp(option, "--") == 0) {
            index++;
            break;
        }
        if (option[0] != '-' || option[1] == '\0')
            break;
        for (size_t i = 1u; option[i]; i++) {
            if (option[i] == 'r') {
                raw = true;
            }
            else if (option[i] == 'd' || option[i] == 't' || (bash && option[i] == 'u')) {
                const char* value = option[i + 1u] ? option + i + 1u :
                    ++index < command->word_count ? command->words[index] : NULL;
                if (value == NULL) {
                    ash_diag(shell, "read: -%c requires an argument", option[i]);
                    return 2;
                }
                if (option[i] == 'd') {
                    delimiter = value[0];
                }
                else if (option[i] == 'u') {
                    if (!ash_read_select_fd(shell, value, &fd))
                        return 1;
                }
                else {
                    struct bx_time_duration_parse_result parsed;
                    struct timespec duration;
                    if (strspn(value, "0123456789.") != strlen(value) ||
                        !bx_time_parse_duration_seconds(value, NULL, &parsed) ||
                        !bx_time_seconds_to_timespec(parsed.seconds, &duration) ||
                        !bx_time_timespec_to_nanoseconds_u64(&duration, &timeout_ns)) {
                        if (bash) {
                            ash_diag(shell, "read: %s: invalid timeout specification", value);
                            return 1;
                        }
                        ash_diag(shell, "read: invalid timeout '%s'", value);
                        return 2;
                    }
                    if (parsed.seconds > 0.0 && timeout_ns == 0u)
                        timeout_ns = 1u;
                    timed = true;
                }
                break;
            }
            else {
                ash_diag(shell, "read: usage: read [-r] [-d DELIM] [-t SECONDS]%s [--] [NAME...]", bash ? " [-u FD]" : "");
                return 2;
            }
        }
    }
    for (size_t i = index; i < command->word_count; i++) {
        if (!ash_is_valid_name_span(command->words[i], strlen(command->words[i]))) {
            ash_diag(shell, "read: invalid name '%s'", command->words[i]);
            return 2;
        }
    }
    struct timespec deadline;
    if (timed) {
        if (timeout_ns == 0u) {
            const struct timespec immediate = {0};
            int wait = ash_trap_signal_wait_readable(shell, fd, &immediate);
            if (wait < 0 && errno != EINTR)
                ash_exec_error(shell, "read", errno);
            return wait == 0 ? 0 : 1;
        }
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            ash_exec_error(shell, "read: clock", errno);
            return 1;
        }
        if (!bx_time_timespec_add_nanoseconds(&now, timeout_ns, &deadline)) {
            ash_diag(shell, "read: timeout exceeds clock range");
            return 2;
        }
    }
    const char* current_ifs = ash_var_get(shell, "IFS");
    struct ash_read_line line = {
        .ifs = current_ifs != NULL ? current_ifs : " \t\n",
        .bash = bash,
    };
    size_t count = command->word_count - index;
    char** values = calloc(count != 0u ? count : 1u, sizeof(*values));
    int status = 1;
    if (values == NULL || !bx_text_buffer_append_text(&line.text, "")) {
        ash_diag_oom(shell);
        goto done;
    }
    line.ifs_length = strlen(line.ifs);
    status = ash_read_input(shell, fd, &line, raw, delimiter, timed ? &deadline : NULL);
    if (status < 0) {
        if (errno != EINTR)
            ash_exec_error(shell, "read", errno);
        status = 1;
        goto done;
    }
    values[0] = line.text.data;
    /* Split before assigning: destinations may change IFS or the active locale. */
    size_t cursor = 0u;
    for (size_t i = 0u; i < count; i++) {
        size_t begin, end;
        (void)ash_read_field(&line, &cursor, &begin, &end);
        if (i + 1u == count) {
            size_t next_begin, next_end;
            if (ash_read_field(&line, &cursor, &next_begin, &next_end)) {
                end = line.text.length;
                while (end > begin && ash_read_space(&line, end - 1u))
                    end--;
            }
        }
        values[i] = line.text.data + begin;
        line.text.data[end] = '\0';
    }
    for (size_t i = 0u; i < (count != 0u ? count : 1u); i++) {
        const char* name = count != 0u ? command->words[index + i] : "REPLY";
        if (!ash_var_assign_builtin(shell, name, strlen(name), values[i])) {
            if (line.bash) {
                /* Failure binding REPLY or an intermediate name stops the
                 * read with status 2. The final named assignment returns 1. */
                status = count != 0u && i + 1u == count ? 1 : 2;
                break;
            }
            if (status == 0)
                status = 1;
        }
    }
done:
    bx_text_buffer_destroy(&line.text);
    bx_text_buffer_destroy(&line.quoted);
    free(values);
    return status;
}
