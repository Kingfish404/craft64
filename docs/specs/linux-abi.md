# ELF and Linux user ABI

The loader accepts little-endian ELF64 machine 183 with executable or shared-object type, a 64-byte file header and 56-byte program headers. It checks all file spans, load sizes, alignment, overlap, entry coverage, address arithmetic and interpreter path termination. Load ranges are staged before VM installation. The executable PIE bias is `0x40000000` and the interpreter PIE bias is `0x60000000`. The interpreter executes its own dynamic relocations. [ELF validation](../../src/os/format/elf/parse.c) / [Image mapping](../../src/os/format/elf/image.c)

The initial stack occupies eight 4 KiB pages below `0x1fffff000`, with 16-byte-aligned SP. It contains argc, argv, a null, envp, a null, auxv, strings and 16 random bytes. Pointer-sized fields are little-endian. Auxv supplies PHDR, PHENT, PHNUM, BASE, ENTRY, PAGESZ, PLATFORM, EXECFN, RANDOM and CLKTCK among other entries. HWCAP advertises FP, ASIMD and ATOMICS (`0x103`); HWCAP2 is zero. The library accepts explicit byte spans for arguments and environment, rejects embedded NUL and can select the host program independently of guest argv[0]. [Stack builder](../../src/os/format/elf/stack.c) / [Auxv fixture](../../tests/fixtures/aarch64-linux/auxv.c)

## Supported syscall numbers

`SVC #0` reads the number in X8, up to six arguments in X0-X5, and returns the result in X0. Unsupported numbers or nonzero SVC immediates return guest `-ENOSYS`. Each subsystem registers handlers in a constant table. The following table gives the complete dispatch surface. Tests exercise it directly with byte buffers as well as through ELF startup. [Dispatcher](../../src/os/linux/syscall.c) / [Linux ABI tests](../../tests/unit/linux.c)

| Nr | Call | Contract in this profile |
| ---: | --- | --- |
| 17 | `getcwd` | Return the two bytes of the guest working directory including the terminator. |
| 23 | `dup` | Share the open file description, offset and status flags in the lowest free slot. |
| 24 | `dup3` | Replace the destination slot and optionally set close-on-exec. |
| 25 | `fcntl` | Duplicate from a minimum slot, get or set descriptor flags, or get or set append and nonblocking status. |
| 29 | `ioctl` | Report ENOTTY on a valid virtual descriptor and EBADF on a closed slot. Desktop mode additionally marshals DRM version and capability queries, dumb buffer creation/mapping/destruction, GEM close, and PRIME handle/descriptor conversion on DRM character devices. PRIME descriptors are translated through the desktop FD table. |
| 35 | `unlinkat` | Remove a name created by this process in /tmp. Existing opens retain their data. |
| 43 | `statfs` | Resolve a rooted path and emit the 120-byte AArch64 filesystem record. |
| 44 | `fstatfs` | Emit filesystem geometry for a file, directory, pipe or synthetic standard stream. |
| 46 | `ftruncate` | Resize a writable scratch file up to 16 MiB. |
| 48 | `faccessat` | Check existence, read, execute and scratch write access within the root. |
| 56 | `openat` | Open a rooted input or a process-local scratch name and allocate the lowest free descriptor. |
| 57 | `close` | Release a descriptor and dispose of the open file description on its last reference. |
| 59 | `pipe2` | Create a 4 KiB pipe with optional nonblocking and close-on-exec flags. |
| 61 | `getdents64` | Write aligned little-endian directory entries and resume on the next call. |
| 62 | `lseek` | Update the shared file offset or rewind directory iteration. |
| 63 | `read` | Read a file, pipe or virtual stdin. A copy fault preserves the position. |
| 64 | `write` | Write a guest buffer to a captured stream, pipe or writable scratch file. |
| 66 | `writev` | Stage at most 1,024 iovecs before publishing their combined output. |
| 67 | `pread64` | Read at an explicit file offset and preserve the shared position. |
| 68 | `pwrite64` | Write scratch bytes at an explicit offset and preserve the shared position. |
| 79 | `newfstatat` | Return metadata for a rooted path or an open descriptor via AT_EMPTY_PATH. |
| 80 | `fstat` | Emit a 128-byte AArch64 stat record for a guest descriptor. |
| 82 | `fsync` | Flush a rooted file descriptor to its backing filesystem. |
| 83 | `fdatasync` | Flush file data on a rooted descriptor. |
| 93 | `exit` | End the single task using the low byte of X0. |
| 94 | `exit_group` | End the guest process with the same exit convention. |
| 96 | `set_tid_address` | Return the single task ID of 1. |
| 98 | `futex` | Validate a 32-bit guest futex and implement deterministic WAIT and WAKE with optional PRIVATE. |
| 99 | `set_robust_list` | Validate and register the 24-byte single-task robust-list head. |
| 101 | `nanosleep` | Sleep for a validated relative interval of at most one second. |
| 113 | `clock_gettime` | Emit a realtime or monotonic guest timespec. Default monotonic time is relative to startup. |
| 114 | `clock_getres` | Report one nanosecond of resolution for the two supported clocks. |
| 115 | `clock_nanosleep` | Accept a relative realtime or monotonic sleep with the same bound as nanosleep. |
| 123 | `sched_getaffinity` | Write a one-CPU mask for the current task and return its eight-byte size. |
| 131 | `tgkill` | Check both guest IDs. Self-abort exits with status 134. |
| 132 | `sigaltstack` | Validate, save and query the guest alternate stack descriptor. |
| 134 | `rt_sigaction` | Exchange AArch64 action bytes and validate the signal number and kernel sigset size. |
| 135 | `rt_sigprocmask` | Block, unblock or replace the guest mask while preserving the unblockable signals. |
| 160 | `uname` | Emit six fixed-width strings identifying Linux, craft64 and aarch64. |
| 167 | `prctl` | Implement PR_GET_NAME and PR_SET_NAME on the 16-byte task name. |
| 169 | `gettimeofday` | Emit realtime seconds and microseconds and an optional zero timezone. |
| 172 | `getpid` | Return the guest process ID of 1. |
| 173 | `getppid` | Return the guest parent ID of 0. |
| 174 | `getuid` | Return the virtual real user ID of 0. |
| 175 | `geteuid` | Return the virtual effective user ID of 0. |
| 176 | `getgid` | Return the virtual real group ID of 0. |
| 177 | `getegid` | Return the virtual effective group ID of 0. |
| 178 | `gettid` | Return the guest task ID of 1. |
| 179 | `sysinfo` | Emit a 112-byte single-task record with total and available guest pages. |
| 214 | `brk` | Query or change the process break. Failure returns the previous break. |
| 215 | `munmap` | Remove a rounded range after checking alignment and size. |
| 216 | `mremap` | Grow or shrink one anonymous mapping, with optional relocation and fixed destination. |
| 222 | `mmap` | Map private anonymous or rooted file pages, including staged fixed replacement. |
| 226 | `mprotect` | Change guest page permissions on a checked range. |
| 233 | `madvise` | Accept access hints or discard anonymous pages to zero while retaining their permissions. |
| 261 | `prlimit64` | Query the current stack limit of 8 MiB soft and unlimited hard. |
| 278 | `getrandom` | Validate the buffer and flags and return bounded host, injected or replay entropy. |
| 291 | `statx` | Emit a zero-initialized 256-byte AArch64 record with the basic stat mask. |

## Files and process services

The ELF interpreter and guest path lookups use pinned directory descriptors. A literal parent component is denied. During symlink expansion a pinned parent stack bounds traversal and an absolute target restarts at the lookup root. The guest working directory is `/`. File reads accept regular files and directories. Rooted stat also supports metadata for a symlink itself. [Rooted lookup](../../src/os/linux/rootfs.c) / [Descriptor operations](../../src/os/linux/fd.c)

A guest may create up to 64 names directly under `/tmp`. Each has anonymous backing in the staged directory and a 16 MiB size limit. Existing rootfs files, hard links and symlinks are protected from write and unlink. Names disappear at process teardown. Unlinking a scratch name preserves its open descriptors. A file descriptor owns its close-on-exec bit and shares the offset and status flags with duplicates. There are 256 slots. Empty pipes with a writer return EAGAIN and a closed final reader makes writes return EPIPE. [Scratch namespace](../../src/os/linux/scratch.c) / [Descriptor controls](../../src/os/linux/fd_control.c) / [Directory entries](../../src/os/linux/directory.c)

Individual reads, writes, vectored writes and entropy requests have a 16 MiB bound. Guest records use fixed little-endian AArch64 layouts. The library captures up to 64 MiB per output stream. Callers can supply an output hook for streaming, and clock and entropy hooks for replay. File mappings stage the source file bytes and zero-fill beyond EOF. Allocation is limited to 65,536 guest pages. Remap requires one homogeneous anonymous range. Moving it copies the readable prefix, zero-fills growth and validates a fixed destination before replacement. Anonymous discard preserves the original permissions. [VM calls](../../src/os/linux/vm_calls.c) / [Time services](../../src/os/linux/time.c) / [Stat layouts](../../src/os/linux/stat.c)

Futex wake finds zero peer tasks. Wait returns EAGAIN for a mismatched word or an untimed wait with no possible waker, and ETIMEDOUT for a matching word with a valid relative timeout. Sleep calls accept relative durations up to one second. The profile stores signal dispositions, mask and alternate stack. A self-directed SIGABRT or SIGKILL terminates the guest. General delivery, signal return and extra tasks are outside the measured profile. [Signals and synchronization](../../src/os/linux/sync.c) / [Application boundary probes](../ecosystem.md)
