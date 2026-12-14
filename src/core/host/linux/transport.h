#ifndef C64_HOST_LINUX_TRANSPORT_H
#define C64_HOST_LINUX_TRANSPORT_H

#include "craft64/types.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef bool (*c64_transport_hdr_fn)(const uint8_t *hdr, void *opaque, size_t *out_len);

bool c64_ipc_pair(int fd[2], bool stream);
bool c64_transport_send(int fd, const uint8_t *hdr, size_t hdr_len, c64_byte_span data, int right,
						int timeout);
bool c64_transport_recv(int fd, uint8_t *hdr, size_t hdr_len, c64_transport_hdr_fn parse,
						void *opaque, uint8_t *data, size_t capacity, size_t *length, int *right,
						int timeout);
int c64_payload_seal(c64_byte_span data);
void *c64_payload_map(int fd, size_t length);
bool c64_child_channel(int channel);
void c64_child_reap(pid_t pid, bool terminate);
bool c64_spawn_channel(const char *path, char *const argv[], int channel, pid_t *pid);

#endif
