#define _POSIX_C_SOURCE 200809L

#include "ret2_live_log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const unsigned char magic[8] = {
    0x72, 0x65, 0x74, 0x32, 0x6c, 0x76, 0x65, 0x00};

void
live_encode_header(unsigned char out[LIVE_HEADER_SIZE])
{
	memset(out, 0, LIVE_HEADER_SIZE);
	memcpy(out, magic, sizeof(magic));
	live_put32(out + 8, 1);
}

void
live_put32(unsigned char *p, uint32_t x)
{
	p[0] = (unsigned char)x;
	p[1] = (unsigned char)(x >> 8);
	p[2] = (unsigned char)(x >> 16);
	p[3] = (unsigned char)(x >> 24);
}

void
live_put64(unsigned char *p, uint64_t x)
{
	size_t i;

	for (i = 0; i < 8; i++)
		p[i] = (unsigned char)(x >> (8 * i));
}

uint32_t
live_get32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}

uint64_t
live_get64(const unsigned char *p)
{
	uint64_t x = 0;
	size_t i;

	for (i = 0; i < 8; i++)
		x |= (uint64_t)p[i] << (8 * i);
	return x;
}

uint32_t
live_crc32(const unsigned char *p, size_t n)
{
	uint32_t c = 0xffffffffU;
	size_t i;
	int k;

	for (i = 0; i < n; i++) {
		c ^= p[i];
		for (k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U)));
	}
	return ~c;
}

int
live_write_all(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len != 0) {
		ssize_t n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

int
live_read_file(const char *path, unsigned char **out, size_t *outlen)
{
	struct stat st;
	unsigned char *buf;
	size_t len, done = 0;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
	    (uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
		close(fd);
		return -1;
	}
	len = (size_t)st.st_size;
	buf = malloc(len == 0 ? 1 : len);
	if (buf == NULL) {
		close(fd);
		return -1;
	}
	while (done < len) {
		ssize_t n = read(fd, buf + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			free(buf);
			close(fd);
			return -1;
		}
		done += (size_t)n;
	}
	if (close(fd) != 0) {
		free(buf);
		return -1;
	}
	*out = buf;
	*outlen = len;
	return 0;
}

int
live_validate_header(const unsigned char *buf, size_t len, size_t *good)
{
	size_t off = LIVE_HEADER_SIZE;

	if (len < LIVE_HEADER_SIZE || memcmp(buf, magic, sizeof(magic)) != 0 ||
	    live_get32(buf + 8) != 1 || live_get32(buf + 12) != 0 ||
	    live_get64(buf + 16) != 0 || live_get64(buf + 24) != 0)
		return -1;
	while (off < len) {
		size_t rlen;
		unsigned char kind;
		uint64_t plen;
		uint32_t crc;

		if (len - off < 4) {
			*good = off;
			return 0;
		}
		rlen = live_get32(buf + off);
		if (rlen < LIVE_REC_MIN)
			return -1;
		if (rlen > len - off) {
			*good = off;
			return 0;
		}
		kind = buf[off + 4];
		plen = live_get64(buf + off + 17);
		if (plen > SIZE_MAX - LIVE_REC_MIN ||
		    LIVE_REC_MIN + (size_t)plen != rlen ||
		    kind < LIVE_REC_INPUT || kind > LIVE_REC_CHECKPOINT)
			return -1;
		if ((kind == LIVE_REC_BOUND && plen != 0) ||
		    ((kind == LIVE_REC_ACT_START ||
			 kind == LIVE_REC_ACT_DONE) &&
			plen != LIVE_ACT_SIZE) ||
		    (kind == LIVE_REC_CHECKPOINT && plen != LIVE_CKPT_SIZE))
			return -1;
		crc = live_get32(buf + off + rlen - 4);
		if (crc != live_crc32(buf + off, rlen - 4))
			return -1;
		off += rlen;
	}
	*good = off;
	return 0;
}
