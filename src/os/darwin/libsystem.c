#define _GNU_SOURCE
#include "os/darwin/libsystem.h"
#include "core/base/endian.h"
#include "os/format/macho/macho.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	const char *name;
	uint16_t id;
} sym_entry;

static const sym_entry k_func_syms[] = {
	{"___chkstk_darwin", DSYM_CHKSTK},
	{"_malloc", DSYM_MALLOC},
	{"_calloc", DSYM_CALLOC},
	{"_realloc", DSYM_REALLOC},
	{"_free", DSYM_FREE},
	{"_malloc_size", DSYM_MALLOC_SIZE},
	{"_exit", DSYM_EXIT},
	{"__exit", DSYM__EXIT},
	{"_abort", DSYM_ABORT},
	{"___stack_chk_fail", DSYM_STACK_CHK_FAIL},
	{"___assert_rtn", DSYM_ASSERT_RTN},
	{"_atexit", DSYM_ATEXIT},
	{"___error", DSYM_ERROR},
	{"__NSGetEnviron", DSYM_NSGETENVIRON},
	{"___mb_cur_max", DSYM_MB_CUR_MAX},
	{"___udivti3", DSYM_UDIVTI3},
	{"_getenv", DSYM_GETENV},
	{"_setenv", DSYM_SETENV},
	{"_unsetenv", DSYM_UNSETENV},
	{"_qsort", DSYM_QSORT},
	{"_getopt", DSYM_GETOPT},
	{"_setlocale", DSYM_SETLOCALE},
	{"_nl_langinfo", DSYM_NL_LANGINFO},
	{"_sysconf", DSYM_SYSCONF},
	{"_signal", DSYM_SIGNAL},
	{"_perror", DSYM_PERROR},
	{"_strerror", DSYM_STRERROR},
	{"_dlopen", DSYM_DLOPEN},
	{"_dlsym", DSYM_DLSYM},
	{"_dlclose", DSYM_DLCLOSE},
	{"_pthread_mutex_init", DSYM_PTHREAD_OK},
	{"_pthread_mutex_destroy", DSYM_PTHREAD_OK},
	{"_pthread_mutex_lock", DSYM_PTHREAD_OK},
	{"_pthread_mutex_unlock", DSYM_PTHREAD_OK},
	{"_pthread_cond_init", DSYM_PTHREAD_OK},
	{"_pthread_cond_destroy", DSYM_PTHREAD_OK},
	{"_pthread_cond_signal", DSYM_PTHREAD_OK},
	{"_pthread_cond_wait", DSYM_PTHREAD_OK},
	{"_pthread_cond_timedwait", DSYM_PTHREAD_OK},
	{"_pthread_attr_init", DSYM_PTHREAD_OK},
	{"_pthread_attr_destroy", DSYM_PTHREAD_OK},
	{"_pthread_attr_setdetachstate", DSYM_PTHREAD_OK},
	{"_pthread_create", DSYM_PTHREAD_CREATE},
	{"_memcpy", DSYM_MEMCPY},
	{"___memcpy_chk", DSYM_MEMCPY},
	{"_memmove", DSYM_MEMMOVE},
	{"___memmove_chk", DSYM_MEMMOVE},
	{"_memset", DSYM_MEMSET},
	{"___memset_chk", DSYM_MEMSET},
	{"_bzero", DSYM_BZERO},
	{"_memset_pattern16", DSYM_MEMSET_PATTERN16},
	{"_memchr", DSYM_MEMCHR},
	{"_memcmp", DSYM_MEMCMP},
	{"_strlen", DSYM_STRLEN},
	{"_strcpy", DSYM_STRCPY},
	{"___strcpy_chk", DSYM_STRCPY},
	{"_strncpy", DSYM_STRNCPY},
	{"___strncpy_chk", DSYM_STRNCPY},
	{"_strcat", DSYM_STRCAT},
	{"___strcat_chk", DSYM_STRCAT},
	{"_strcmp", DSYM_STRCMP},
	{"_strncmp", DSYM_STRNCMP},
	{"_strcasecmp", DSYM_STRCASECMP},
	{"_strncasecmp", DSYM_STRNCASECMP},
	{"_strcoll", DSYM_STRCOLL},
	{"_strchr", DSYM_STRCHR},
	{"_strrchr", DSYM_STRRCHR},
	{"_strstr", DSYM_STRSTR},
	{"_strspn", DSYM_STRSPN},
	{"_strtok", DSYM_STRTOK},
	{"_strdup", DSYM_STRDUP},
	{"_atoi", DSYM_ATOI},
	{"_atol", DSYM_ATOL},
	{"_strtol", DSYM_STRTOL},
	{"_strtoul", DSYM_STRTOUL},
	{"_strtod", DSYM_STRTOD},
	{"_wcslen", DSYM_WCSLEN},
	{"_wcscpy", DSYM_WCSCPY},
	{"_wcscat", DSYM_WCSCAT},
	{"_mbstowcs", DSYM_MBSTOWCS},
	{"___maskrune", DSYM_MASKRUNE},
	{"___tolower", DSYM_TOLOWER},
	{"___toupper", DSYM_TOUPPER},
	{"_printf", DSYM_PRINTF},
	{"_fprintf", DSYM_FPRINTF},
	{"_vfprintf", DSYM_VFPRINTF},
	{"_sprintf", DSYM_SPRINTF},
	{"_snprintf", DSYM_SNPRINTF},
	{"_vsnprintf", DSYM_VSNPRINTF},
	{"___sprintf_chk", DSYM_SPRINTF_CHK},
	{"___snprintf_chk", DSYM_SPRINTF_CHK},
	{"_sscanf", DSYM_SSCANF},
	{"_puts", DSYM_PUTS},
	{"_putchar", DSYM_PUTCHAR},
	{"_getchar", DSYM_GETCHAR},
	{"_fputs", DSYM_FPUTS},
	{"_fputc", DSYM_FPUTC},
	{"_putc", DSYM_FPUTC},
	{"_fgetc", DSYM_FGETC},
	{"_getc", DSYM_FGETC},
	{"_fgets", DSYM_FGETS},
	{"_fopen", DSYM_FOPEN},
	{"_fdopen", DSYM_FDOPEN},
	{"_tmpfile", DSYM_TMPFILE},
	{"_fclose", DSYM_FCLOSE},
	{"_fread", DSYM_FREAD},
	{"_fwrite", DSYM_FWRITE},
	{"_fseek", DSYM_FSEEK},
	{"_ftell", DSYM_FTELL},
	{"_fflush", DSYM_FFLUSH},
	{"_feof", DSYM_FEOF},
	{"_ferror", DSYM_FERROR},
	{"_clearerr", DSYM_CLEARERR},
	{"_fileno", DSYM_FILENO},
	{"_open", DSYM_OPEN},
	{"_close", DSYM_CLOSE},
	{"_read", DSYM_READ},
	{"_write", DSYM_WRITE},
	{"_lseek", DSYM_LSEEK},
	{"_dup", DSYM_DUP},
	{"_dup2", DSYM_DUP2},
	{"_pipe", DSYM_PIPE},
	{"_ioctl", DSYM_IOCTL},
	{"_isatty", DSYM_ISATTY},
	{"_poll", DSYM_POLL},
	{"_select", DSYM_SELECT},
	{"___darwin_check_fd_set_overflow", DSYM_FD_SET_CHK},
	{"_tcgetattr", DSYM_TCGETATTR},
	{"_tcsetattr", DSYM_TCSETATTR},
	{"_ttyname", DSYM_TTYNAME},
	{"_stat", DSYM_STAT},
	{"_lstat", DSYM_LSTAT},
	{"_fstat", DSYM_FSTAT},
	{"_readlink", DSYM_READLINK},
	{"_realpath", DSYM_REALPATH},
	{"_realpath$DARWIN_EXTSN", DSYM_REALPATH},
	{"_remove", DSYM_REMOVE},
	{"_unlink", DSYM_UNLINK},
	{"_rename", DSYM_RENAME},
	{"_mkdir", DSYM_MKDIR},
	{"_symlink", DSYM_SYMLINK},
	{"_chdir", DSYM_CHDIR},
	{"_getcwd", DSYM_GETCWD},
	{"_utimes", DSYM_UTIMES},
	{"_opendir", DSYM_OPENDIR},
	{"_readdir", DSYM_READDIR},
	{"_closedir", DSYM_CLOSEDIR},
	{"_getpid", DSYM_GETPID},
	{"_getuid", DSYM_GETUID},
	{"_getpwuid", DSYM_GETPWUID},
	{"_getgrgid", DSYM_GETGRGID},
	{"_gethostname", DSYM_GETHOSTNAME},
	{"_setuid", DSYM_SETUID},
	{"_setgid", DSYM_SETGID},
	{"_kill", DSYM_KILL},
	{"_sigaction", DSYM_SIGACTION},
	{"_setitimer", DSYM_SETITIMER},
	{"_fork", DSYM_FORK},
	{"_execve", DSYM_EXECVE},
	{"_waitpid", DSYM_WAITPID},
	{"_popen", DSYM_POPEN},
	{"_pclose", DSYM_PCLOSE},
	{"_system", DSYM_SYSTEM},
	{"_socket", DSYM_NET_FAIL},
	{"_connect", DSYM_NET_FAIL},
	{"_bind", DSYM_NET_FAIL},
	{"_listen", DSYM_NET_FAIL},
	{"_accept", DSYM_NET_FAIL},
	{"_send", DSYM_NET_FAIL},
	{"_recv", DSYM_NET_FAIL},
	{"_gethostbyname", DSYM_NET_FAIL},
	{"_rand", DSYM_RAND},
	{"_random", DSYM_RAND},
	{"_srand", DSYM_SRAND},
	{"_srandom", DSYM_SRAND},
	{"_time", DSYM_TIME},
	{"_localtime", DSYM_LOCALTIME},
	{"_localtime_r", DSYM_LOCALTIME_R},
	{"_gmtime", DSYM_GMTIME},
	{"_strftime", DSYM_STRFTIME},
	{"_gettimeofday", DSYM_GETTIMEOFDAY},
	{"_clock", DSYM_CLOCK},
	{"_clock_gettime", DSYM_CLOCK_GETTIME},
	{"_nanosleep", DSYM_NANOSLEEP},
	{"_usleep", DSYM_USLEEP},
	{"_acos", DSYM_ACOS},
	{"_acosh", DSYM_ACOSH},
	{"_asin", DSYM_ASIN},
	{"_asinh", DSYM_ASINH},
	{"_atan", DSYM_ATAN},
	{"_atan2", DSYM_ATAN2},
	{"_atanh", DSYM_ATANH},
	{"_cbrt", DSYM_CBRT},
	{"_ceil", DSYM_CEIL},
	{"_cos", DSYM_COS},
	{"_cosh", DSYM_COSH},
	{"_exp", DSYM_EXP},
	{"_expm1", DSYM_EXPM1},
	{"_fabs", DSYM_FABS},
	{"_floor", DSYM_FLOOR},
	{"_fmod", DSYM_FMOD},
	{"_hypot", DSYM_HYPOT},
	{"_log", DSYM_LOG},
	{"_log10", DSYM_LOG10},
	{"_log1p", DSYM_LOG1P},
	{"_log2", DSYM_LOG2},
	{"_modf", DSYM_MODF},
	{"_pow", DSYM_POW},
	{"_sin", DSYM_SIN},
	{"_sinh", DSYM_SINH},
	{"_sqrt", DSYM_SQRT},
	{"_tan", DSYM_TAN},
	{"_tanh", DSYM_TANH},
	{"_trunc", DSYM_TRUNC},
	{"_initscr", DSYM_NC_INITSCR},
	{"_endwin", DSYM_NC_ENDWIN},
	{"_newterm", DSYM_NC_NEWTERM},
	{"_set_term", DSYM_NC_SET_TERM},
	{"_delscreen", DSYM_NC_DELSCREEN},
	{"_newwin", DSYM_NC_NEWWIN},
	{"_newpad", DSYM_NC_NEWPAD},
	{"_delwin", DSYM_NC_DELWIN},
	{"_mvwin", DSYM_NC_MVWIN},
	{"_wresize", DSYM_NC_WRESIZE},
	{"_cbreak", DSYM_NC_CBREAK},
	{"_echo", DSYM_NC_LEAVEOK},
	{"_noecho", DSYM_NC_NOECHO},
	{"_nonl", DSYM_NC_NONL},
	{"_curs_set", DSYM_NC_CURS_SET},
	{"_leaveok", DSYM_NC_LEAVEOK},
	{"_scrollok", DSYM_NC_LEAVEOK},
	{"_intrflush", DSYM_NC_LEAVEOK},
	{"_mvcur", DSYM_NC_LEAVEOK},
	{"_beep", DSYM_NC_LEAVEOK},
	{"_has_key", DSYM_NC_LEAVEOK},
	{"_clearok", DSYM_NC_CLEAROK},
	{"_nodelay", DSYM_NC_NODELAY},
	{"_wtimeout", DSYM_NC_WTIMEOUT},
	{"_keypad", DSYM_NC_KEYPAD},
	{"_start_color", DSYM_NC_START_COLOR},
	{"_has_colors", DSYM_NC_HAS_COLORS},
	{"_use_default_colors", DSYM_NC_USE_DEFAULT_COLORS},
	{"_init_pair", DSYM_NC_INIT_PAIR},
	{"_wattr_on", DSYM_NC_WATTR_ON},
	{"_wattr_off", DSYM_NC_WATTR_OFF},
	{"_wattrset", DSYM_NC_WATTRSET},
	{"_wbkgdset", DSYM_NC_WBKGDSET},
	{"_wmove", DSYM_NC_WMOVE},
	{"_waddch", DSYM_NC_WADDCH},
	{"_waddnstr", DSYM_NC_WADDNSTR},
	{"_mvwprintw", DSYM_NC_MVWPRINTW},
	{"_wclear", DSYM_NC_WCLEAR},
	{"_werase", DSYM_NC_WERASE},
	{"_wclrtoeol", DSYM_NC_LEAVEOK},
	{"_wborder", DSYM_NC_WBORDER},
	{"_copywin", DSYM_NC_COPYWIN},
	{"_redrawwin", DSYM_NC_REDRAWWIN},
	{"_wrefresh", DSYM_NC_WREFRESH},
	{"_wnoutrefresh", DSYM_NC_WREFRESH},
	{"_doupdate", DSYM_NC_LEAVEOK},
	{"_wgetch", DSYM_NC_WGETCH},
	{"_napms", DSYM_NC_NAPMS},
	{"_resizeterm", DSYM_NC_RESIZETERM},
	{"_savetty", DSYM_NC_SAVETTY},
	{"_resetty", DSYM_NC_RESETTY},
};

uint32_t c64_darwin_ctype_mask(int ch) {
	if (ch < 0 || ch > 127)
		return 0u;
	uint32_t m = 0u;
	if (isalpha(ch))
		m |= 0x00000100u; /* _CTYPE_A */
	if (iscntrl(ch))
		m |= 0x00000200u; /* _CTYPE_C */
	if (isdigit(ch))
		m |= 0x00000400u; /* _CTYPE_D */
	if (isgraph(ch))
		m |= 0x00000800u; /* _CTYPE_G */
	if (islower(ch))
		m |= 0x00001000u; /* _CTYPE_L */
	if (ispunct(ch))
		m |= 0x00002000u; /* _CTYPE_P */
	if (isspace(ch))
		m |= 0x00004000u; /* _CTYPE_S */
	if (isupper(ch))
		m |= 0x00008000u; /* _CTYPE_U */
	if (isxdigit(ch))
		m |= 0x00010000u; /* _CTYPE_X */
	if (ch == ' ' || ch == '\t')
		m |= 0x00020000u; /* _CTYPE_B */
	if (isprint(ch))
		m |= 0x00040000u | 0x40000000u; /* _CTYPE_R | _CTYPE_SW1 */
	return m;
}

c64_status c64_darwin_prepare_runtime_pages(c64_vm *vm) {
	if (!vm)
		return C64_ERR_ARGUMENT;
	c64_status st =
		c64_darwin_vm_map(vm, C64_DARWIN_STUB_BASE, C64_DARWIN_STUB_SIZE,
						C64_PERM_READ | C64_PERM_WRITE);
	if (st != C64_OK)
		return st;
	uint8_t *stubs = calloc(1u, C64_DARWIN_STUB_SIZE);
	if (!stubs)
		return C64_ERR_NOMEM;
	/* Slot 0: exit trampoline (movz x16, #1; svc #0x80; brk #0; nop). */
	c64_store_le32(stubs + 0u, 0xd2800030u); /* movz x16, #1 */
	c64_store_le32(stubs + 4u, 0xd4001001u); /* svc #0x80 */
	c64_store_le32(stubs + 8u, 0xd4200000u); /* brk #0 (also call sentinel) */
	c64_store_le32(stubs + 12u, 0xd503201fu); /* nop */
	/* Slot 1: ___chkstk_darwin (pure ret — preserves all registers). */
	c64_store_le32(stubs + 16u, 0xd65f03c0u); /* ret */
	c64_store_le32(stubs + 20u, 0xd503201fu);
	c64_store_le32(stubs + 24u, 0xd503201fu);
	c64_store_le32(stubs + 28u, 0xd503201fu);
	/* Slots 2..DSYM_COUNT-1: movz x16, #id; movk x16, #0x8001, lsl #16; svc #0x80; ret */
	for (uint32_t id = 2u; id < (uint32_t)DSYM_COUNT; ++id) {
		uint8_t *slot = stubs + (size_t)id * 16u;
		c64_store_le32(slot + 0u, 0xd2800010u | ((id & 0xffffu) << 5));
		c64_store_le32(slot + 4u, 0xf2a00010u | ((uint32_t)C64_DARWIN_LIBSYS_TAG << 5));
		c64_store_le32(slot + 8u, 0xd4001001u);
		c64_store_le32(slot + 12u, 0xd65f03c0u);
	}
	st = c64_vm_write(vm, C64_DARWIN_STUB_BASE, stubs, C64_DARWIN_STUB_SIZE, nullptr);
	free(stubs);
	if (st != C64_OK)
		return st;
	st = c64_darwin_vm_protect(vm, C64_DARWIN_STUB_BASE, C64_DARWIN_STUB_SIZE,
								C64_PERM_READ | C64_PERM_EXEC);
	if (st != C64_OK)
		return st;

	st = c64_darwin_vm_map(vm, C64_DARWIN_DATA_BASE, C64_DARWIN_DATA_SIZE,
							C64_PERM_READ | C64_PERM_WRITE);
	if (st != C64_OK)
		return st;
	uint8_t *data = calloc(1u, C64_DARWIN_DATA_SIZE);
	if (!data)
		return C64_ERR_NOMEM;
	c64_store_le64(data + C64_DARWIN_OFF_STACK_GUARD, UINT64_C(0x55aa33ccdeadbe00));
	c64_store_le64(data + C64_DARWIN_OFF_STDINP, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_FILES);
	c64_store_le64(data + C64_DARWIN_OFF_STDOUTP,
					C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_FILES + 16u);
	c64_store_le64(data + C64_DARWIN_OFF_STDERRP,
					C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_FILES + 32u);
	c64_store_le32(data + C64_DARWIN_OFF_OPTIND, 1u);
	c64_store_le32(data + C64_DARWIN_OFF_OPTERR, 1u);
	c64_store_le32(data + C64_DARWIN_OFF_MB_CUR_MAX, 1u);
	memcpy(data + C64_DARWIN_OFF_LOCALE_C, "C", 2u);
	memcpy(data + C64_DARWIN_OFF_CODESET, "UTF-8", 6u);
	/* Populate Apple _RuneLocale at C64_DARWIN_OFF_RUNE_LOCALE. */
	uint8_t *rl = data + C64_DARWIN_OFF_RUNE_LOCALE;
	memcpy(rl, "RuneMagA", 8u);
	memcpy(rl + 8u, "NONE", 5u);
	for (int ch = 0; ch < 256; ++ch) {
		c64_store_le32(rl + 0x3cu + (size_t)ch * 4u, c64_darwin_ctype_mask(ch));
		c64_store_le32(rl + 0x43cu + (size_t)ch * 4u,
						(uint32_t)(ch < 128 ? tolower(ch) : ch));
		c64_store_le32(rl + 0x83cu + (size_t)ch * 4u,
						(uint32_t)(ch < 128 ? toupper(ch) : ch));
	}
	st = c64_vm_write(vm, C64_DARWIN_DATA_BASE, data, C64_DARWIN_DATA_SIZE, nullptr);
	free(data);
	return st;
}

c64_status c64_darwin_bind_symbol(c64_vm *vm, const char *name, uint64_t *out_va) {
	(void)vm;
	if (!name || !out_va)
		return C64_ERR_ARGUMENT;
	if (!strcmp(name, "___stack_chk_guard")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STACK_GUARD;
		return C64_OK;
	}
	if (!strcmp(name, "_environ")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_ENVIRON;
		return C64_OK;
	}
	if (!strcmp(name, "___stdinp")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STDINP;
		return C64_OK;
	}
	if (!strcmp(name, "___stdoutp")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STDOUTP;
		return C64_OK;
	}
	if (!strcmp(name, "___stderrp")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STDERRP;
		return C64_OK;
	}
	if (!strcmp(name, "_optarg")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTARG;
		return C64_OK;
	}
	if (!strcmp(name, "_optind")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTIND;
		return C64_OK;
	}
	if (!strcmp(name, "_opterr")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTERR;
		return C64_OK;
	}
	if (!strcmp(name, "_optopt")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTOPT;
		return C64_OK;
	}
	if (!strcmp(name, "_optreset")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTRESET;
		return C64_OK;
	}
	if (!strcmp(name, "__DefaultRuneLocale")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_RUNE_LOCALE;
		return C64_OK;
	}
	if (!strcmp(name, "_LINES")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_NC_LINES;
		return C64_OK;
	}
	if (!strcmp(name, "_COLS")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_NC_COLS;
		return C64_OK;
	}
	if (!strcmp(name, "_stdscr")) {
		*out_va = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_NC_STDSCR;
		return C64_OK;
	}
	for (size_t i = 0; i < sizeof(k_func_syms) / sizeof(k_func_syms[0]); ++i) {
		if (!strcmp(name, k_func_syms[i].name)) {
			*out_va = C64_DARWIN_STUB_BASE + (uint64_t)k_func_syms[i].id * 16u;
			return C64_OK;
		}
	}
	/* Strip macOS symbol variant suffixes ($INODE64, $UNIX2003, $DARWIN_EXTSN). */
	const char *dollar = strchr(name, '$');
	if (dollar && (size_t)(dollar - name) < 120u) {
		char base[128];
		size_t n = (size_t)(dollar - name);
		memcpy(base, name, n);
		base[n] = '\0';
		for (size_t i = 0; i < sizeof(k_func_syms) / sizeof(k_func_syms[0]); ++i) {
			if (!strcmp(base, k_func_syms[i].name)) {
				*out_va = C64_DARWIN_STUB_BASE + (uint64_t)k_func_syms[i].id * 16u;
				return C64_OK;
			}
		}
	}
	*out_va = C64_DARWIN_STUB_BASE + (uint64_t)DSYM_UNIMPL * 16u;
	return C64_OK;
}

/* ---- Process Runtime Lifecycle ---- */

void c64_darwin_set_errno(c64_darwin_process *p, int darwin_err) {
	uint8_t raw[4];
	c64_store_le32(raw, (uint32_t)darwin_err);
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_ERRNO, raw, 4u, nullptr);
}

c64_status c64_darwin_libsystem_init(c64_darwin_process *p, uint64_t envp_va) {
	p->envp_va = envp_va;
	p->heap.bump_cur = C64_DARWIN_HEAP_BASE;
	p->heap.mapped_end = C64_DARWIN_HEAP_BASE;
	p->heap.large_cur = C64_DARWIN_HEAP_BASE + UINT64_C(0x40000000);
	p->files[0] = stdin;
	p->files[1] = stdout;
	p->files[2] = stderr;
	uint8_t raw[8];
	c64_store_le64(raw, envp_va);
	/* Write _environ if runtime data page was mapped by the loader. */
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_ENVIRON, raw, 8u, nullptr);
	return C64_OK;
}

void c64_darwin_libsystem_destroy(c64_darwin_process *p) {
	c64_darwin_ncurses_destroy(p);
	for (size_t i = 3u; i < C64_DARWIN_FILE_LIMIT; ++i) {
		if (p->files[i] && p->file_owned[i])
			fclose(p->files[i]);
		p->files[i] = nullptr;
		p->file_owned[i] = false;
	}
	for (size_t i = 0; i < C64_DARWIN_DIR_LIMIT; ++i) {
		if (p->dirs[i]) {
			closedir(p->dirs[i]);
			p->dirs[i] = nullptr;
		}
	}
	free(p->heap.table);
	p->heap.table = nullptr;
	for (size_t i = 0; i < C64_DARWIN_HEAP_BINS; ++i) {
		free(p->heap.bins[i].items);
		p->heap.bins[i].items = nullptr;
	}
}

/* ---- Portable 128-bit Unsigned Division (___udivti3) ---- */

static void udiv128(uint64_t n_lo, uint64_t n_hi, uint64_t d_lo, uint64_t d_hi, uint64_t *q_lo,
					uint64_t *q_hi) {
	if (d_hi == 0 && d_lo == 0) {
		*q_lo = 0;
		*q_hi = 0;
		return;
	}
	uint64_t ql = 0, qh = 0, rl = 0, rh = 0;
	for (int bit = 127; bit >= 0; --bit) {
		rh = (rh << 1) | (rl >> 63);
		rl <<= 1;
		uint64_t nbit = bit >= 64 ? ((n_hi >> (bit - 64)) & 1u) : ((n_lo >> bit) & 1u);
		rl |= nbit;
		if (rh > d_hi || (rh == d_hi && rl >= d_lo)) {
			uint64_t borrow = rl < d_lo ? 1u : 0u;
			rl -= d_lo;
			rh -= d_hi + borrow;
			if (bit >= 64)
				qh |= UINT64_C(1) << (bit - 64);
			else
				ql |= UINT64_C(1) << bit;
		}
	}
	*q_lo = ql;
	*q_hi = qh;
}

/* ---- Guest Callback Helper (for qsort and atexit) ---- */

static bool darwin_nested_on_exit(void *opaque, c64_engine *e, const c64_report_view *view) {
	(void)e;
	c64_darwin_process *p = opaque;
	if (view->kind == C64_EXIT_SYSCALL)
		return c64_darwin_dispatch_svc(p, view->svc_immediate);
	return false;
}

static int darwin_call_compar(c64_darwin_process *p, uint64_t fn, uint64_t a, uint64_t b) {
	c64_call_frame frame = {
		.sentinel_pc = C64_DARWIN_CALL_SENTINEL,
		.on_exit = darwin_nested_on_exit,
		.opaque = p,
	};
	frame.x[0] = a;
	frame.x[1] = b;
	c64_report_view view = {0};
	if (c64_engine_call(p->engine, (c64_guest_pc){fn}, &frame, &view) != C64_OK)
		return 0;
	return (int)(int32_t)frame.x[0];
}

static void darwin_run_atexit(c64_darwin_process *p) {
	if (p->running_atexit)
		return;
	p->running_atexit = true;
	while (p->atexit_len > 0) {
		uint64_t fn = p->atexit_fns[--p->atexit_len];
		c64_call_frame frame = {
			.sentinel_pc = C64_DARWIN_CALL_SENTINEL,
			.on_exit = darwin_nested_on_exit,
			.opaque = p,
		};
		c64_report_view view = {0};
		(void)c64_engine_call(p->engine, (c64_guest_pc){fn}, &frame, &view);
	}
}

static void darwin_qsort_rec(c64_darwin_process *p, uint64_t base, size_t lo, size_t hi,
							size_t width, uint64_t compar, uint8_t *tmp_a, uint8_t *tmp_b) {
	while (lo + 1u < hi) {
		size_t mid = lo + (hi - lo) / 2u;
		/* Swap pivot to hi - 1. */
		if (mid != hi - 1u) {
			(void)c64_vm_read(p->vm, base + mid * width, tmp_a, width, nullptr);
			(void)c64_vm_read(p->vm, base + (hi - 1u) * width, tmp_b, width, nullptr);
			(void)c64_vm_write(p->vm, base + mid * width, tmp_b, width, nullptr);
			(void)c64_vm_write(p->vm, base + (hi - 1u) * width, tmp_a, width, nullptr);
		}
		uint64_t pivot = base + (hi - 1u) * width;
		size_t store = lo;
		for (size_t i = lo; i < hi - 1u; ++i) {
			if (darwin_call_compar(p, compar, base + i * width, pivot) < 0) {
				if (i != store) {
					(void)c64_vm_read(p->vm, base + i * width, tmp_a, width, nullptr);
					(void)c64_vm_read(p->vm, base + store * width, tmp_b, width, nullptr);
					(void)c64_vm_write(p->vm, base + i * width, tmp_b, width, nullptr);
					(void)c64_vm_write(p->vm, base + store * width, tmp_a, width, nullptr);
				}
				++store;
			}
		}
		if (store != hi - 1u) {
			(void)c64_vm_read(p->vm, base + store * width, tmp_a, width, nullptr);
			(void)c64_vm_read(p->vm, pivot, tmp_b, width, nullptr);
			(void)c64_vm_write(p->vm, base + store * width, tmp_b, width, nullptr);
			(void)c64_vm_write(p->vm, pivot, tmp_a, width, nullptr);
		}
		if (store - lo < hi - (store + 1u)) {
			darwin_qsort_rec(p, base, lo, store, width, compar, tmp_a, tmp_b);
			lo = store + 1u;
		} else {
			darwin_qsort_rec(p, base, store + 1u, hi, width, compar, tmp_a, tmp_b);
			hi = store;
		}
	}
}

/* ---- Guest getopt ---- */

static int darwin_getopt(c64_darwin_process *p, int argc, uint64_t argv_va, uint64_t optstr_va) {
	uint8_t raw[8];
	(void)c64_vm_read(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTIND, raw, 4u, nullptr);
	int optind_val = (int)(int32_t)c64_load_le32(raw);
	(void)c64_vm_read(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTRESET, raw, 4u, nullptr);
	int optreset_val = (int)(int32_t)c64_load_le32(raw);
	if (optind_val <= 0 || optreset_val) {
		optind_val = 1;
		p->getopt_next = 0;
		c64_store_le32(raw, 0u);
		(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTRESET, raw, 4u, nullptr);
	}
	c64_store_le64(raw, 0u);
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTARG, raw, 8u, nullptr);

	char *optstr = c64_darwin_read_cstr(p->vm, optstr_va, 4096u);
	if (!optstr)
		return -1;
	uint64_t cur = p->getopt_next;
	if (!cur) {
		if (optind_val >= argc) {
			free(optstr);
			return -1;
		}
		uint64_t arg_ptr = 0;
		if (c64_vm_read(p->vm, argv_va + (uint64_t)optind_val * 8u, raw, 8u, nullptr) != C64_OK) {
			free(optstr);
			return -1;
		}
		arg_ptr = c64_load_le64(raw);
		if (!arg_ptr) {
			free(optstr);
			return -1;
		}
		uint8_t b0 = 0, b1 = 0, b2 = 0;
		(void)c64_vm_read(p->vm, arg_ptr, &b0, 1u, nullptr);
		(void)c64_vm_read(p->vm, arg_ptr + 1u, &b1, 1u, nullptr);
		if (b0 != '-' || b1 == 0) {
			free(optstr);
			return -1;
		}
		if (b1 == '-') {
			(void)c64_vm_read(p->vm, arg_ptr + 2u, &b2, 1u, nullptr);
			if (b2 == 0) {
				++optind_val;
				c64_store_le32(raw, (uint32_t)optind_val);
				(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTIND, raw, 4u,
									nullptr);
				free(optstr);
				return -1;
			}
		}
		cur = arg_ptr + 1u;
	}
	uint8_t ch = 0, next_ch = 0;
	(void)c64_vm_read(p->vm, cur, &ch, 1u, nullptr);
	(void)c64_vm_read(p->vm, cur + 1u, &next_ch, 1u, nullptr);
	c64_store_le32(raw, (uint32_t)ch);
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTOPT, raw, 4u, nullptr);
	const char *spec = ch ? strchr(optstr, (int)ch) : nullptr;
	int ret = (int)ch;
	if (!spec || ch == ':') {
		ret = '?';
		if (next_ch) {
			p->getopt_next = cur + 1u;
		} else {
			p->getopt_next = 0;
			++optind_val;
		}
	} else if (spec[1] == ':') {
		if (next_ch) {
			c64_store_le64(raw, cur + 1u);
			(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTARG, raw, 8u,
								nullptr);
			p->getopt_next = 0;
			++optind_val;
		} else if (optind_val + 1 < argc) {
			++optind_val;
			(void)c64_vm_read(p->vm, argv_va + (uint64_t)optind_val * 8u, raw, 8u, nullptr);
			(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTARG, raw, 8u,
								nullptr);
			p->getopt_next = 0;
			++optind_val;
		} else {
			p->getopt_next = 0;
			++optind_val;
			ret = optstr[0] == ':' ? ':' : '?';
		}
	} else {
		if (next_ch) {
			p->getopt_next = cur + 1u;
		} else {
			p->getopt_next = 0;
			++optind_val;
		}
	}
	c64_store_le32(raw, (uint32_t)optind_val);
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_OPTIND, raw, 4u, nullptr);
	free(optstr);
	return ret;
}

/* ---- Guest getenv ---- */

static uint64_t darwin_getenv(c64_darwin_process *p, uint64_t name_va) {
	char *name = c64_darwin_read_cstr(p->vm, name_va, 4096u);
	if (!name || !*name) {
		free(name);
		return 0u;
	}
	size_t nlen = strlen(name);
	uint8_t raw[8];
	uint64_t env_va = p->envp_va;
	if (c64_vm_read(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_ENVIRON, raw, 8u, nullptr) ==
		C64_OK) {
		uint64_t cur = c64_load_le64(raw);
		if (cur)
			env_va = cur;
	}
	if (env_va) {
		for (uint64_t i = 0; i < 4096u; ++i) {
			if (c64_vm_read(p->vm, env_va + i * 8u, raw, 8u, nullptr) != C64_OK)
				break;
			uint64_t entry = c64_load_le64(raw);
			if (!entry)
				break;
			char *kv = c64_darwin_read_cstr(p->vm, entry, 65536u);
			if (kv && !strncmp(kv, name, nlen) && kv[nlen] == '=') {
				free(kv);
				free(name);
				return entry + nlen + 1u;
			}
			free(kv);
		}
	}
	/* Fallback to host environment when running in desktop/CLI mode. */
	if (p->config.desktop) {
		const char *hv = getenv(name);
		free(name);
		if (!hv)
			return 0u;
		return c64_darwin_guest_strdup(p, hv);
	}
	free(name);
	return 0u;
}

/* ---- Main Dispatch ---- */

void c64_darwin_libsystem_call(c64_darwin_process *p, uint16_t sym_id) {
	c64_guest_context *c = &p->engine->context;
	if (sym_id >= DSYM_MEMCPY && sym_id <= DSYM_TOUPPER) {
		c64_darwin_libsystem_str_call(p, sym_id);
		return;
	}
	if (sym_id >= DSYM_PRINTF && sym_id <= DSYM_FILENO) {
		c64_darwin_libsystem_stdio_call(p, sym_id);
		return;
	}
	if (sym_id >= DSYM_NC_FIRST && sym_id <= DSYM_NC_LAST) {
		(void)c64_darwin_ncurses_call(p, sym_id);
		return;
	}
	if (sym_id >= DSYM_OPEN && sym_id < DSYM_COUNT) {
		(void)c64_darwin_libsystem_posix_call(p, sym_id);
		return;
	}
	switch (sym_id) {
	case DSYM_MALLOC:
		c->x[0] = c64_darwin_heap_alloc(p, c->x[0], false);
		return;
	case DSYM_CALLOC: {
		uint64_t nm = c->x[0], sz = c->x[1];
		if (sz && nm > UINT64_MAX / sz) {
			c->x[0] = 0u;
			return;
		}
		c->x[0] = c64_darwin_heap_alloc(p, nm * sz, true);
		return;
	}
	case DSYM_REALLOC:
		c->x[0] = c64_darwin_heap_realloc(p, c->x[0], c->x[1]);
		return;
	case DSYM_FREE:
		c64_darwin_heap_free(p, c->x[0]);
		return;
	case DSYM_MALLOC_SIZE:
		c->x[0] = c64_darwin_heap_size(p, c->x[0]);
		return;
	case DSYM_EXIT:
	case DSYM__EXIT: {
		uint8_t code = (uint8_t)(c->x[0] & 0xffu);
		if (sym_id == DSYM_EXIT)
			darwin_run_atexit(p);
		p->exited = true;
		p->exit_status = code;
		c64_engine_process_exit(p->engine, code);
		return;
	}
	case DSYM_ABORT:
	case DSYM_STACK_CHK_FAIL:
	case DSYM_ASSERT_RTN:
		p->exited = true;
		p->exit_status = 134u;
		c64_engine_process_exit(p->engine, 134u);
		return;
	case DSYM_ATEXIT:
		if (p->atexit_len < C64_DARWIN_ATEXIT_LIMIT) {
			p->atexit_fns[p->atexit_len++] = c->x[0];
			c->x[0] = 0u;
		} else {
			c->x[0] = (uint64_t)(int64_t)-1;
		}
		return;
	case DSYM_ERROR:
		c->x[0] = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_ERRNO;
		return;
	case DSYM_NSGETENVIRON:
		c->x[0] = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_ENVIRON;
		return;
	case DSYM_MB_CUR_MAX:
		c->x[0] = 1u;
		return;
	case DSYM_UDIVTI3:
		udiv128(c->x[0], c->x[1], c->x[2], c->x[3], &c->x[0], &c->x[1]);
		return;
	case DSYM_GETENV:
		c->x[0] = darwin_getenv(p, c->x[0]);
		return;
	case DSYM_SETENV: {
		char *k = c64_darwin_read_cstr(p->vm, c->x[0], 4096u);
		char *v = c64_darwin_read_cstr(p->vm, c->x[1], 65536u);
		int r = (k && v && p->config.desktop) ? setenv(k, v, (int)(int32_t)c->x[2]) : 0;
		free(k);
		free(v);
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_UNSETENV: {
		char *k = c64_darwin_read_cstr(p->vm, c->x[0], 4096u);
		int r = (k && p->config.desktop) ? unsetenv(k) : 0;
		free(k);
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_QSORT: {
		uint64_t base = c->x[0], nel = c->x[1], width = c->x[2], compar = c->x[3];
		if (nel > 1u && width > 0 && width <= 65536u && compar) {
			uint8_t *ta = malloc((size_t)width);
			uint8_t *tb = malloc((size_t)width);
			if (ta && tb)
				darwin_qsort_rec(p, base, 0u, (size_t)nel, (size_t)width, compar, ta, tb);
			free(ta);
			free(tb);
		}
		return;
	}
	case DSYM_GETOPT:
		c->x[0] = (uint64_t)(int64_t)darwin_getopt(p, (int)(int32_t)c->x[0], c->x[1], c->x[2]);
		return;
	case DSYM_SETLOCALE:
		c->x[0] = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_LOCALE_C;
		return;
	case DSYM_NL_LANGINFO:
		c->x[0] = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_CODESET;
		return;
	case DSYM_SYSCONF: {
		int name = (int)(int32_t)c->x[0];
		if (name == 29) /* Darwin _SC_PAGESIZE */
			c->x[0] = C64_DARWIN_PAGE_SIZE;
		else if (name == 3) /* Darwin _SC_CLK_TCK */
			c->x[0] = 100u;
		else if (name == 58) /* Darwin _SC_NPROCESSORS_ONLN */
			c->x[0] = 1u;
		else
			c->x[0] = (uint64_t)(int64_t)-1;
		return;
	}
	case DSYM_SIGNAL:
		c->x[0] = 0u; /* SIG_DFL */
		return;
	case DSYM_PERROR: {
		char *msg = c64_darwin_read_cstr(p->vm, c->x[0], 4096u);
		if (msg && *msg) {
			(void)c64_darwin_fwrite_slot(p, 2, msg, strlen(msg));
			(void)c64_darwin_fwrite_slot(p, 2, ": ", 2u);
		}
		(void)c64_darwin_fwrite_slot(p, 2, "error\n", 6u);
		free(msg);
		return;
	}
	case DSYM_STRERROR: {
		int err = (int)(int32_t)c->x[0];
		const char *s = strerror(err);
		if (!s)
			s = "Unknown error";
		size_t n = strlen(s) + 1u;
		if (n > 256u)
			n = 256u;
		(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STR_SCRATCH, s, n, nullptr);
		c->x[0] = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STR_SCRATCH;
		return;
	}
	case DSYM_DLOPEN:
	case DSYM_DLSYM:
		c->x[0] = 0u;
		return;
	case DSYM_DLCLOSE:
	case DSYM_PTHREAD_OK:
		c->x[0] = 0u;
		return;
	case DSYM_PTHREAD_CREATE:
		c->x[0] = C64_DARWIN_EAGAIN;
		return;
	default:
		(void)c64_darwin_fwrite_slot(p, 2, "craft64: unimplemented Darwin libSystem symbol\n", 47u);
		p->exited = true;
		p->exit_status = 127u;
		c64_engine_process_exit(p->engine, 127u);
		return;
	}
}

static const c64_macho_hooks darwin_macho_hooks = {
	.prepare_runtime_pages = c64_darwin_prepare_runtime_pages,
	.bind_symbol = c64_darwin_bind_symbol,
};

void c64_darwin_register_macho_hooks(void) {
	c64_macho_set_default_hooks(&darwin_macho_hooks);
}
