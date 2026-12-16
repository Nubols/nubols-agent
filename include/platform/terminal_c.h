#ifndef NUBOLS_PLATFORM_TERMINAL_C_H
#define NUBOLS_PLATFORM_TERMINAL_C_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int nubols_term_is_tty(int fd);
int nubols_term_columns(int ifd, int ofd);
int nubols_term_enable_raw(int fd);
void nubols_term_disable_raw(int fd);
int nubols_term_wait_readable(int fd, int timeout_ms);
int nubols_term_read(int fd, void* data, size_t size);
int nubols_term_write(int fd, const void* data, size_t size);
void nubols_term_install_resize_handler(void (*callback)(void));
void nubols_term_remove_resize_handler(void);
void nubols_term_restrict_file(const char* path);

#ifdef __cplusplus
}
#endif

#endif
