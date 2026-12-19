#ifndef C64_LINUX_CALLS_H
#define C64_LINUX_CALLS_H
#include "os/linux/personality.h"

typedef int64_t c64_linux_call(c64_process *, const uint64_t [6]);
c64_linux_call c64_getcwd, c64_dup, c64_dup3, c64_fcntl, c64_unlinkat, c64_statfs, c64_fstatfs,
	c64_ftruncate, c64_pipe2, c64_getdents64, c64_lseek, c64_fd_readv, c64_pwrite64, c64_readlinkat,
	c64_fsync, c64_fdatasync,
	c64_statx, c64_ioctl, c64_sysinfo, c64_uname, c64_affinity, c64_prctl, c64_prlimit,
	c64_exit_task, c64_robust_list, c64_get_robust_list, c64_futex, c64_sigaction, c64_sigmask, c64_altstack, c64_tgkill,
	c64_mremap, c64_madvise, c64_clock_getres, c64_nanosleep, c64_clock_nanosleep, c64_gettimeofday;
int64_t c64_altstack_buf(c64_process *p, uint8_t altstack[24], const uint64_t a[6], uint64_t sp);
int64_t c64_fd_metadata(c64_process *p, int host, bool pipe, uint64_t address, bool extended);
int64_t c64_fd_filesystem(c64_process *p, int host, uint64_t address);
int64_t c64_copyin(c64_process *p, uint64_t address, void *data, size_t size);
int64_t c64_copyout(c64_process *p, uint64_t address, const void *data, size_t size);
#endif
