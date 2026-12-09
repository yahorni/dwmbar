/* See LICENSE file for copyright and license details. */

#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

int is_number(const char *str, size_t buf_max_len) {
    size_t len = strnlen(str, buf_max_len);

    for (size_t i = 0; i < len; ++i)
        if (!isdigit(str[i])) return 0;

    return 1;
}

void get_current_time(char *const buffer, int size) {
    static const char *format = "%Y-%m-%d %H:%M:%S";

    time_t now = time(0);
#ifdef __STDC_LIB_EXT1__
    struct tm sTm;
    gmtime_s(&now, &sTm);
    strftime(buffer, size, format, &sTm);
#else
    struct tm *sTm;
    sTm = gmtime(&now);
    strftime(buffer, size, format, sTm);
#endif
}

size_t truncate_valid_utf8(char *str, size_t buf_max_len) {
    size_t len = strnlen(str, buf_max_len);
    size_t start = len - 1;

    while (start > 0 && ((unsigned char)str[start] & 0xC0) == 0x80)
        start--;

    unsigned char lead = (unsigned char)str[start];
    int expected;
    if ((lead & 0xE0) == 0xC0)
        expected = 1; /* 2-byte sequence */
    else if ((lead & 0xF0) == 0xE0)
        expected = 2; /* 3-byte sequence */
    else if ((lead & 0xF8) == 0xF0)
        expected = 3; /* 4-byte sequence */
    else if (lead < 0x80)
        expected = 0; /* ASCII */
    else
        expected = -1; /* invalid byte */

    if (expected >= 0 && (int)(len - 1 - start) == expected) /* complete character */
        return len;

    /* drop incomplete or invalid tail */
    str[start] = '\0';

    return len;
}

/* buffer manipulation helpers */

void reset_buffer(char *buf, size_t size) {
#ifdef __STDC_LIB_EXT1__
    memset_s(buf, size, 0, size);
#else
    memset(buf, 0, size);
#endif
}

void append_buffer(char *src, const char *dst, size_t size) {
#ifdef __STDC_LIB_EXT1__
    strncat_s(src, size, dst, size);
#else
    strncat(src, dst, size);
#endif
}

void copy_buffer(char *dst, const char *src, size_t size) {
#ifdef __STDC_LIB_EXT1__
    strncpy_s(dst, size, src, size);
#else
    strncpy(dst, src, size);
#endif
}

size_t remove_from_buffer(char *buf, char to_remove) {
    size_t new_size = 0;
    char *read = buf;
    char *write = buf;

    while (*read) {
        /* skip all char for removal */
        while (*read == to_remove)
            read++;

        /* stop at end, don't step past */
        if (*read == '\0') break;

        /* set next valid char instead of 'to_remove' */
        if (*write != *read) *write = *read;

        read++;
        write++;
        new_size++;
    }
    *write = '\0';
    return new_size;
}

/* simple popen2 implementation */

extern char **environ;

void process_open(const char *restrict program, int *restrict pipe_out, pid_t *restrict pid_out) {
    /* no stdin as we don't need to write to the process */
    char *argp[] = {"sh", "-c", NULL, NULL};
    int pipe_fds[2];
    pid_t pid;

    if (pipe2(pipe_fds, O_CLOEXEC) < 0) {
        *pid_out = -1;
        return;
    }

    switch (pid = fork()) {
    case -1: /* error */
        (void)close(pipe_fds[0]);
        (void)close(pipe_fds[1]);
        *pid_out = -1;
        return;
    case 0: /* child */
        (void)close(pipe_fds[0]);
        if (pipe_fds[1] != STDOUT_FILENO) {
            (void)dup2(pipe_fds[1], STDOUT_FILENO);
        }
        fcntl(STDOUT_FILENO, F_SETFD, 0);
        setpgid(0, 0);
        argp[2] = (char *)program;
        execve("/bin/sh", argp, environ);
        _exit(127);
    }

    /* parent */
    (void)close(pipe_fds[1]);

    *pipe_out = pipe_fds[0];
    *pid_out = pid;
}
