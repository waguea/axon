#include "axon.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	struct axon_device *dev;
	struct axon_info info;
	int32_t a[32], b[32], out[32];
	int32_t ma[20], mb[15], mout[12];
	int32_t out1[32], out2[32];
	struct axon_wait_result wr;
	uint64_t tag1, tag2;
	int64_t expect;
	unsigned i, row, col, idx;
	int ret;

	dev = axon_open(argc > 1 ? argv[1] : "/dev/axon0");
	if (!dev) {
		perror("axon_open");
		return 1;
	}
	ret = axon_get_info(dev, &info);
	if (ret) {
		fprintf(stderr, "axon_get_info: %s\n", axon_error_string(ret));
		return 2;
	}
	for (i = 0; i < 32; i++) {
		a[i] = (int32_t)i - 7;
		b[i] = 1000 + (int32_t)i;
		out[i] = -1;
	}

	ret = axon_copy(dev, a, out, 32);
	if (ret) {
		fprintf(stderr, "axon_copy: %s\n", axon_error_string(ret));
		return 2;
	}
	for (i = 0; i < 32; i++) {
		if (out[i] != a[i]) {
			fprintf(stderr, "COPY mismatch i=%u\n", i);
			return 2;
		}
	}

	memset(out, 0xff, sizeof(out));
	ret = axon_vadd(dev, a, b, out, 32);
	if (ret) {
		fprintf(stderr, "axon_vadd: %s\n", axon_error_string(ret));
		return 2;
	}
	for (i = 0; i < 32; i++) {
		if (out[i] != a[i] + b[i]) {
			fprintf(stderr, "VADD mismatch i=%u\n", i);
			return 2;
		}
	}

	expect = 0;
	for (i = 0; i < 32; i++)
		expect += (int64_t)a[i] * b[i];
	ret = axon_dot(dev, a, b, 32, out);
	if (ret) {
		fprintf(stderr, "axon_dot: %s\n", axon_error_string(ret));
		return 2;
	}
	if (out[0] != (int32_t)expect) {
		fprintf(stderr, "DOT mismatch got=%d expect=%lld\n",
			out[0], (long long)expect);
		return 2;
	}

	for (i = 0; i < 20; i++)
		ma[i] = (int32_t)i + 1;
	for (i = 0; i < 15; i++)
		mb[i] = (int32_t)(i % 3) + 2;
	memset(mout, 0xff, sizeof(mout));
	ret = axon_matmul(dev, ma, mb, mout, 4, 5, 3);
	if (ret) {
		fprintf(stderr, "axon_matmul: %s\n", axon_error_string(ret));
		return 2;
	}
	for (row = 0; row < 4; row++) {
		for (col = 0; col < 3; col++) {
			expect = 0;
			for (idx = 0; idx < 5; idx++)
				expect += (int64_t)ma[row * 5 + idx] * mb[idx * 3 + col];
			if (mout[row * 3 + col] != (int32_t)expect) {
				fprintf(stderr, "MATMUL mismatch row=%u col=%u\n",
					row, col);
				return 2;
			}
		}
	}

	memset(out1, 0, sizeof(out1));
	memset(out2, 0, sizeof(out2));
	ret = axon_submit(dev, AXON_OP_VADD, a, b, out1, 32, 0,
			  AXON_SUBMIT_DEFER, &tag1);
	if (ret) {
		fprintf(stderr, "axon_submit(VADD): %s\n", axon_error_string(ret));
		return 2;
	}
	ret = axon_submit(dev, AXON_OP_COPY, a, NULL, out2, 32, 0,
			  AXON_SUBMIT_DEFER, &tag2);
	if (ret) {
		fprintf(stderr, "axon_submit(COPY): %s\n", axon_error_string(ret));
		return 2;
	}
	ret = axon_kick(dev);
	if (ret) {
		fprintf(stderr, "axon_kick: %s\n", axon_error_string(ret));
		return 2;
	}
	ret = axon_wait(dev, tag1, 1000, 0, &wr);
	if (ret || wr.status) {
		fprintf(stderr, "axon_wait(VADD): %s status=%d\n",
			axon_error_string(ret), wr.status);
		return 2;
	}
	for (i = 0; i < 32; i++) {
		if (out1[i] != a[i] + b[i]) {
			fprintf(stderr, "ASYNC VADD mismatch i=%u\n", i);
			return 2;
		}
	}
	ret = axon_wait(dev, tag2, 1000, 0, &wr);
	if (ret || wr.status) {
		fprintf(stderr, "axon_wait(COPY): %s status=%d\n",
			axon_error_string(ret), wr.status);
		return 2;
	}
	for (i = 0; i < 32; i++) {
		if (out2[i] != a[i]) {
			fprintf(stderr, "ASYNC COPY mismatch i=%u\n", i);
			return 2;
		}
	}

	printf("AXON SDK OK version=0x%08x caps=0x%08x\n",
	       info.version, info.caps);
	axon_close(dev);
	return 0;
}
