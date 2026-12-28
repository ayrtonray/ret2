#ifndef RET2_LIVE_LOG_H
#define RET2_LIVE_LOG_H

#include <stddef.h>
#include <stdint.h>

#define LIVE_HEADER_SIZE 32
#define LIVE_REC_HEADER 29
#define LIVE_REC_MIN (LIVE_REC_HEADER + 4)
#define LIVE_ACT_SIZE 24
#define LIVE_CKPT_SIZE 40

enum {
	LIVE_REC_INPUT = 1,
	LIVE_REC_BOUND,
	LIVE_REC_ACT_START,
	LIVE_REC_ACT_DONE,
	LIVE_REC_CHECKPOINT
};

void live_put32(unsigned char *p, uint32_t x);
void live_put64(unsigned char *p, uint64_t x);
uint32_t live_get32(const unsigned char *p);
uint64_t live_get64(const unsigned char *p);
uint32_t live_crc32(const unsigned char *p, size_t n);
void live_encode_header(unsigned char out[LIVE_HEADER_SIZE]);
int live_write_all(int fd, const void *buf, size_t len);
int live_read_file(const char *path, unsigned char **out, size_t *outlen);
int live_validate_header(const unsigned char *buf, size_t len, size_t *good);

#endif
