#include "compile/ipc/wire.h"
#include "core/base/endian.h"
#include <string.h>

static const char names[][8] = {"", "C64EXEC", "C64COMP", "C64VMAP", "C64VBUF", "C64VRUN", "C64VFIN"};

void c64_control_encode(const c64_control *c, size_t size, uint8_t out[static C64_CONTROL_BYTES]) {
	memset(out, 0, C64_CONTROL_BYTES);
	memcpy(out, names[c->channel], 8);
	c64_store_le32(out + 8, 1);
	c64_store_le32(out + 12, c->op);
	c64_store_le64(out + 16, c->generation);
	c64_store_le64(out + 24, c->id);
	c64_store_le32(out + 32, (uint32_t)size);
	c64_store_le32(out + 36, c->status);
	c64_store_le32(out + 40, c->reply);
}
bool c64_control_decode(const uint8_t in[static C64_CONTROL_BYTES], c64_control *c, size_t *size) {
	c64_channel channel = C64_BOOT;
	while (channel <= C64_FINALIZE && memcmp(in, names[channel], 8))
		++channel;
	uint64_t generation = c64_load_le64(in + 16), id = c64_load_le64(in + 24);
	uint32_t length = c64_load_le32(in + 32), status = c64_load_le32(in + 36), reply = c64_load_le32(in + 40);
	if (channel > C64_FINALIZE || c64_load_le32(in + 8) != 1 || !generation || !id ||
		length > C64_PACKET_MAX || status > C64_ERR_CANCELLED || reply > 1 ||
		(!reply && status) || c64_load_le32(in + 44))
		return false;
	*size = length;
	*c = (c64_control){channel, c64_load_le32(in + 12), generation, id, (c64_status)status, reply != 0};
	return true;
}

bool c64_send(int fd, const c64_control *c, c64_byte_span bytes, int right, int timeout) {
	if (!c || (bytes.size && !bytes.data) || c->channel < C64_BOOT || c->channel > C64_FINALIZE ||
		bytes.size > C64_PACKET_MAX)
		return false;
	uint8_t header[C64_CONTROL_BYTES];
	c64_control_encode(c, bytes.size, header);
	return c64_transport_send(fd, header, sizeof(header), bytes, right, timeout);
}

static bool parse_control_hdr(const uint8_t *hdr, void *opaque, size_t *out_len) {
	return c64_control_decode(hdr, (c64_control *)opaque, out_len);
}

bool c64_receive(int fd, c64_control *c, uint8_t *data, size_t capacity, size_t *length, int *right,
				int timeout) {
	uint8_t header[C64_CONTROL_BYTES];
	return c64_transport_recv(fd, header, sizeof(header), parse_control_hdr, c, data, capacity,
							length, right, timeout);
}
