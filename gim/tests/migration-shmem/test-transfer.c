/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "gim_mig_transfer.h"

_Static_assert(sizeof(struct gim_mig_shmem_info) == 48, "query ABI");
_Static_assert(sizeof(struct gim_mig_shmem_buffer) == 24, "buffer ABI");
_Static_assert(sizeof(struct gim_mig_shmem_mode) == 24, "mode ABI");
_Static_assert(sizeof(struct gim_mig_shmem_span) == 40, "span ABI");
_Static_assert(offsetof(struct gim_mig_shmem_span, generation) == 8, "compat ABI");

static uint32_t random_state = 0x13c05a21;

static unsigned int random_u32(void)
{
	random_state ^= random_state << 13;
	random_state ^= random_state >> 17;
	random_state ^= random_state << 5;
	return random_state;
}

static void frame(unsigned char *p, size_t n, unsigned int salt)
{
	__u64 length = n;
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = (i * 31 + salt) & 255;
	memcpy(p + 8, &length, sizeof(length));
}

static void fragmented_headers(void)
{
	unsigned char data[128];
	size_t split, i;

	frame(data, sizeof(data), 1);
	/* Every two-piece split, including the eight bytes of the u64 length. */
	for (split = 1; split < sizeof(data); split++) {
		struct gim_mig_stream stream = { 0 };

		assert(!gim_mig_stream_feed(&stream, data, split, 64, 1024, 64));
		assert(!gim_mig_stream_complete(&stream));
		assert(!gim_mig_stream_feed(&stream, data + split,
			sizeof(data) - split, 64, 1024, 64));
		assert(gim_mig_stream_complete(&stream));
		assert(stream.bytes == sizeof(data));
	}
	for (split = 1; split <= sizeof(data); split++) {
		struct gim_mig_stream stream = { 0 };

		for (i = 0; i < sizeof(data); i += split) {
			size_t n = sizeof(data) - i < split ? sizeof(data) - i : split;

			assert(!gim_mig_stream_feed(&stream, data + i, n, 64, 1024, 64));
		}
		assert(gim_mig_stream_complete(&stream));
		assert(stream.bytes == sizeof(data));
	}
	/* A frame containing only the prefix must still progress to the next frame. */
	frame(data, 16, 3);
	frame(data + 16, 16, 7);
	{
		struct gim_mig_stream stream = { 0 };

		assert(!gim_mig_stream_feed(&stream, data, 32, 16, 16, 16));
		assert(gim_mig_stream_complete(&stream));
		assert(stream.bytes == 32);
	}
}

static void multiple_frames(void)
{
	unsigned char data[64 + 256 + 1024];
	unsigned int run;

	frame(data, 64, 1);
	frame(data + 64, 256, 2);
	frame(data + 320, 1024, 3);
	for (run = 0; run < 10000; run++) {
		struct gim_mig_stream stream = { 0 };
		size_t offset = 0;

		while (offset < sizeof(data)) {
			size_t n = 1 + random_u32() % 277;

			if (n > sizeof(data) - offset)
				n = sizeof(data) - offset;
			assert(!gim_mig_stream_feed(&stream, data + offset, n, 64, 1024, 64));
			offset += n;
		}
		assert(gim_mig_stream_complete(&stream));
		assert(stream.bytes == sizeof(data));
	}
}

static void rejected_frames(void)
{
	const __u64 lengths[] = { 0, 15, 16, 63, 65, 1025, UINT64_MAX };
	unsigned char data[64];
	size_t i;

	for (i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		struct gim_mig_stream stream = { 0 };

		frame(data, sizeof(data), 0);
		memcpy(data + 8, &lengths[i], sizeof(lengths[i]));
		assert(!gim_mig_stream_feed(&stream, data, 15, 64, 1024, 64));
		assert(gim_mig_stream_feed(&stream, data + 15, 1, 64, 1024, 64) == -EINVAL);
	}
	{
		struct gim_mig_stream stream = { .bytes = UINT64_MAX - 3 };

		assert(gim_mig_stream_feed(&stream, data, 4, 64, 1024, 64) == -EINVAL);
		assert(gim_mig_stream_feed(&stream, data, 1, 64, 1024, 0) == -EINVAL);
	}
	{
		struct gim_mig_stream stream = { 0 };

		frame(data, sizeof(data), 0);
		assert(!gim_mig_stream_feed(&stream, data, 63, 64, 1024, 64));
		assert(!gim_mig_stream_complete(&stream));
		assert(stream.frame_remaining == 1);
		assert(!gim_mig_stream_feed(&stream, data + 63, 1, 64, 1024, 64));
		assert(gim_mig_stream_complete(&stream));
	}
}

static void leases(void)
{
	struct gim_mig_shmem_span lease = {
		.argsz = sizeof(lease), .generation = 9, .token = 24, .offset = 4096, .length = 91,
	};
	struct gim_mig_shmem_span request = lease;

	assert(gim_mig_span_matches(&lease, &request));
	request.generation++;
	assert(!gim_mig_span_matches(&lease, &request));
	request = lease;
	request.token++;
	assert(!gim_mig_span_matches(&lease, &request));
	request = lease;
	request.length--; /* Partial COMMIT/RELEASE is deliberately unsupported. */
	assert(!gim_mig_span_matches(&lease, &request));
	request = lease;
	request.offset++;
	assert(!gim_mig_span_matches(&lease, &request));
	request = lease;
	request.flags = GIM_MIG_SHMEM_SPAN_EOF;
	assert(!gim_mig_span_matches(&lease, &request));
	lease.token = 0;
	request.token = 0;
	request.flags = 0;
	assert(!gim_mig_span_matches(&lease, &request));
}

static void wrapped_stream(void)
{
	unsigned char input[64 * 31], output[sizeof(input)], ring[256];
	struct gim_mig_stream stream = { 0 };
	size_t produced = 0, consumed = 0, read = 0, write = 0, rounds = 0, i;

	for (i = 0; i < sizeof(input); i += 64)
		frame(input + i, 64, i);
	while (consumed < sizeof(input)) {
		size_t n = gim_mig_ring_writable(read, write, sizeof(ring), 64);

		assert(++rounds < 10000);
		assert(n + gim_mig_ring_readable(read, write, sizeof(ring)) == sizeof(ring) - 64);
		if (n > sizeof(ring) - write)
			n = sizeof(ring) - write;
		if (n > sizeof(input) - produced)
			n = sizeof(input) - produced;
		if (n > 1 + random_u32() % 61)
			n = 1;
		memcpy(ring + write, input + produced, n);
		produced += n;
		write = (write + n) & (sizeof(ring) - 1);
		n = gim_mig_ring_readable(read, write, sizeof(ring));
		if (n > sizeof(ring) - read)
			n = sizeof(ring) - read;
		if (n > 1 + random_u32() % 17)
			n = 1;
		assert(!gim_mig_stream_feed(&stream, ring + read, n, 64, 1024, 64));
		memcpy(output + consumed, ring + read, n);
		consumed += n;
		read = (read + n) & (sizeof(ring) - 1);
	}
	assert(gim_mig_stream_complete(&stream));
	assert(!memcmp(input, output, sizeof(input)));
	assert(read == write);
}

int main(void)
{
	fragmented_headers();
	multiple_frames();
	rejected_frames();
	leases();
	wrapped_stream();
	puts("PASS: production stream parser, ring accounting, and span validation");
	return 0;
}
