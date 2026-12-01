#ifndef AXON_SDK_H
#define AXON_SDK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct axon_device;

struct axon_info {
	uint32_t version;
	uint32_t caps;
	uint32_t max_len;
	uint32_t ring_size;
};

struct axon_device *axon_open(const char *path);
void axon_close(struct axon_device *dev);
int axon_get_info(struct axon_device *dev, struct axon_info *info);
int axon_copy(struct axon_device *dev, const int32_t *src, int32_t *dst, uint32_t len);
int axon_vadd(struct axon_device *dev, const int32_t *a, const int32_t *b,
	      int32_t *dst, uint32_t len);
int axon_dot(struct axon_device *dev, const int32_t *a, const int32_t *b,
	     uint32_t len, int32_t *result);
int axon_matmul(struct axon_device *dev, const int32_t *a, const int32_t *b,
		int32_t *c, uint32_t m, uint32_t k, uint32_t n);

#define AXON_OP_COPY   0u
#define AXON_OP_VADD   1u
#define AXON_OP_DOT    2u
#define AXON_OP_MATMUL 3u

#define AXON_SUBMIT_DEFER  (1u << 0)
#define AXON_WAIT_NONBLOCK (1u << 0)

struct axon_wait_result {
	int32_t status;
	uint32_t err_detail;
};

int axon_submit(struct axon_device *dev, uint32_t opcode, const int32_t *a,
		const int32_t *b, int32_t *dst, uint32_t len, uint32_t dims,
		uint32_t flags, uint64_t *tag);
int axon_wait(struct axon_device *dev, uint64_t tag, uint32_t timeout_ms,
	      uint32_t flags, struct axon_wait_result *result);
int axon_kick(struct axon_device *dev);

const char *axon_error_string(int err);

#ifdef __cplusplus
}
#endif

#endif
