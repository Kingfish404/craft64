static const char message[] = "hello from C\n";

void _start(void);
void _start(void) {
    register long fd __asm__("x0") = 1;
    register const char *data __asm__("x1") = message;
    register long size __asm__("x2") = sizeof(message) - 1;
    register long number __asm__("x8") = 64;
    __asm__ volatile("svc #0" : "+r"(fd) : "r"(data), "r"(size), "r"(number) : "memory");
    fd = 0;
    number = 93;
    __asm__ volatile("svc #0" : : "r"(fd), "r"(number) : "memory");
    __builtin_unreachable();
}
