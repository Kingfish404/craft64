/* Minimal versioned libz.so.1 ABI shim for crashpad_handler CLI tests when
   an AArch64 sysroot provides only toolchain glibc libraries. */
int compress(void) { return -1; }
unsigned long compressBound(unsigned long n) { return n + (n >> 12) + 13; }
int deflateInit_(void) { return -1; }
int deflateInit2_(void) { return -1; }
int deflate(void) { return -1; }
int deflateEnd(void) { return 0; }
int inflateInit_(void) { return -1; }
int inflate(void) { return -1; }
int inflateEnd(void) { return 0; }
