#define _GNU_SOURCE
#include "host/linux/host.h"
#ifdef __linux__
#include <errno.h>
#include <linux/if_alg.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/* The kernel selects the available SHA-256 implementation. Each operation
   owns its socket and hashes the same byte stream as the portable backend. */
bool c64_host_sha256(const c64_byte_span *parts, size_t count, c64_digest *out) {
#ifdef __linux__
    int family = socket(AF_ALG, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (family < 0)
        return false;
    struct sockaddr_alg alg = {.salg_family = AF_ALG, .salg_type = "hash", .salg_name = "sha256"};
    int op = bind(family, (const struct sockaddr *)&alg, sizeof(alg)) == 0
                 ? accept4(family, nullptr, nullptr, SOCK_CLOEXEC)
                 : -1;
    close(family);
    if (op < 0)
        return false;
    bool ok = true;
    for (size_t i = 0; i < count && ok; ++i) {
        c64_byte_span bytes = parts[i];
        while (bytes.size) {
            size_t chunk = bytes.size < 1024 * 1024 ? bytes.size : 1024 * 1024;
            ssize_t n = send(op, bytes.data, chunk, MSG_MORE | MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                ok = false;
                break;
            }
            bytes.data += n;
            bytes.size -= (size_t)n;
        }
    }
    if (ok) {
        ssize_t n;
        do
            n = read(op, out->bytes, sizeof(out->bytes));
        while (n < 0 && errno == EINTR);
        ok = n == (ssize_t)sizeof(out->bytes);
    }
    close(op);
    return ok;
#else
    (void)parts;
    (void)count;
    (void)out;
    return false;
#endif
}
