/* See LICENSE file for copyright and license details. */

#include <stdlib.h>

int is_number(const char *str, size_t buf_max_len);
void get_current_time(char *const buffer, int size);
size_t truncate_valid_utf8(char *str, size_t buf_max_len);

/* buffer manipulation helpers */
void reset_buffer(char *buf, size_t size);
void append_buffer(char *src, const char *dst, size_t size);
void copy_buffer(char *dst, const char *src, size_t size);
size_t remove_from_buffer(char *buf, char to_remove);

/* simple popen2 implementation */
void process_open(const char *program, int *pipe_out, pid_t *pid_out);
