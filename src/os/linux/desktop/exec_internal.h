#ifndef C64_DESKTOP_EXEC_INTERNAL_H
#define C64_DESKTOP_EXEC_INTERNAL_H
#include "os/linux/desktop/internal.h"
#ifdef __linux__
#include <stddef.h>
#include <stdint.h>

typedef struct {
	char **v;
	size_t count;
} c64_exec_strings;

void c64_exec_free_strings(c64_exec_strings *s);
int c64_exec_read_strings(c64_process *p, uint64_t address, c64_exec_strings *out);
int c64_exec_run_host(c64_process *p, const char *program, char *const argv[], char *const env[],
					int image_fd, char *image_number, int launcher_fd, bool is_craft64_launcher);
bool c64_exec_is_arm64_elf_fd(int fd);
bool c64_exec_is_bin_path(const char *path);
int c64_exec_open_rootfs_arm64(const c64_process *p, const char *guest_path,
							char resolved[C64_PATH_LIMIT]);
bool c64_exec_parse_shebang(int fd, char interp[256], char interp_arg[256]);
int c64_exec_read_fd_all(int fd, uint8_t **out_bytes, size_t *out_size, bool *out_mapped);
int c64_exec_load_cached_interp(const c64_process *p, const char *interp_name, c64_byte_span *out,
								int *out_fd);
size_t c64_exec_format_host_cmdline(char *dst, size_t cap, const c64_process *p, const char *path,
									const c64_exec_strings *args);
int c64_exec_fallback(const c64_process *p, const char *reason);
size_t c64_exec_host_argv_len(void);
void c64_exec_write_host_argv(const char *cmdline, size_t len);
#endif
#endif
