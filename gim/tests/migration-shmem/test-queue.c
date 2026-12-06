/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "gim_mig_queue.h"

_Static_assert(sizeof(struct gim_mig_shmem_info) == 48, "unchanged v1 query ABI");
_Static_assert(sizeof(struct gim_mig_shmem_span) == 40, "unchanged span ABI");
_Static_assert(sizeof(struct gim_mig_shmem_multi_info) == 24, "multi query ABI");

static uint32_t random_state = 0x6178cd3;

static unsigned int random_u32(void)
{
	random_state ^= random_state << 13;
	random_state ^= random_state >> 17;
	random_state ^= random_state << 5;
	return random_state;
}

static struct gim_mig_shmem_span span_at(uint64_t token, size_t offset, size_t length)
{
	struct gim_mig_shmem_span span = {
		.argsz = sizeof(span), .generation = 11, .token = token,
		.offset = offset, .length = length,
	};

	return span;
}

static size_t drain(struct gim_mig_lease_queue *queue, struct gim_mig_stream *stream,
		unsigned char *ring, size_t size, size_t *cursor)
{
	struct gim_mig_lease *entry;
	size_t bytes = 0;

	while ((entry = gim_mig_queue_ready(queue))) {
		assert(entry->span.offset == *cursor);
		assert(!gim_mig_stream_feed(stream, ring + entry->span.offset,
			entry->span.length, 64, 1024, 64));
		*cursor = (*cursor + entry->span.length) & (size - 1);
		bytes += entry->span.length;
		gim_mig_queue_pop(queue);
	}
	return bytes;
}

static void fill_frames(unsigned char *data, size_t size)
{
	size_t offset = 0, i;

	while (offset < size) {
		__u64 length = (1 + random_u32() % 16) * 64;

		if (length > size - offset)
			length = size - offset;
		for (i = 0; i < length; i++)
			data[offset + i] = (offset + i) * 19 + 7;
		memcpy(data + offset + 8, &length, sizeof(length));
		offset += length;
	}
}

static void check_permutation(const unsigned int *order)
{
	const size_t lengths[] = { 7, 5, 4, 17, 31 };
	struct gim_mig_lease_queue queue;
	struct gim_mig_stream stream = { 0 };
	struct gim_mig_shmem_span spans[5];
	bool complete[5] = { false };
	unsigned char ring[128] = { 0 };
	__u64 length = 64;
	size_t cursor = 0, expected = 0, next = 0;
	unsigned int i;

	memcpy(ring + 8, &length, sizeof(length));
	gim_mig_queue_init(&queue, 5, 0);
	for (i = 0; i < 5; i++) {
		spans[i] = span_at(i + 1, queue.cursor, lengths[i]);
		assert(!gim_mig_queue_append(&queue, &spans[i], sizeof(ring)));
	}
	for (i = 0; i < 5; i++) {
		unsigned int index = order[i];

		assert(!gim_mig_queue_complete(&queue, &spans[index]));
		assert(gim_mig_queue_complete(&queue, &spans[index]) == -EINVAL);
		complete[index] = true;
		while (next < 5 && complete[next])
			expected += lengths[next++];
		drain(&queue, &stream, ring, sizeof(ring), &cursor);
		assert(stream.bytes == expected);
		assert(cursor == expected);
		assert(queue.count == 5 - next);
		assert(gim_mig_queue_complete(&queue, &spans[index]) == -EINVAL);
	}
	assert(gim_mig_stream_complete(&stream));
}

static void permutations(unsigned int *order, unsigned int depth)
{
	unsigned int i, tmp;

	if (depth == 5) {
		check_permutation(order);
		return;
	}
	for (i = depth; i < 5; i++) {
		tmp = order[depth];
		order[depth] = order[i];
		order[i] = tmp;
		permutations(order, depth + 1);
		tmp = order[depth];
		order[depth] = order[i];
		order[i] = tmp;
	}
}

static void saturation_and_cancel(void)
{
	struct gim_mig_lease_queue queue;
	struct gim_mig_shmem_span spans[GIM_MIG_MAX_LEASES], request;
	unsigned int i;

	gim_mig_queue_init(&queue, GIM_MIG_MAX_LEASES, 0);
	for (i = 0; i < GIM_MIG_MAX_LEASES; i++) {
		spans[i] = span_at(i + 1, i, 1);
		assert(!gim_mig_queue_append(&queue, &spans[i], 256));
	}
	for (i = GIM_MIG_MAX_LEASES - 1; i > 0; i--)
		assert(!gim_mig_queue_complete(&queue, &spans[i]));
	assert(!gim_mig_queue_ready(&queue));
	request = span_at(100, queue.cursor, 1);
	assert(gim_mig_queue_append(&queue, &request, 256) == -EAGAIN);
	assert(queue.count == GIM_MIG_MAX_LEASES);
	assert(!gim_mig_queue_complete(&queue, &spans[0]));
	for (i = 0; i < GIM_MIG_MAX_LEASES; i++) {
		assert(gim_mig_queue_ready(&queue)->span.token == i + 1);
		gim_mig_queue_pop(&queue);
	}
	assert(!queue.count && queue.cursor == GIM_MIG_MAX_LEASES);
	assert(!gim_mig_queue_append(&queue, &request, 256));
	/* Cancellation invalidates both unfinished and completed-but-pinned leases. */
	gim_mig_queue_init(&queue, 1, 0);
	assert(gim_mig_queue_complete(&queue, &request) == -EINVAL);
	request = span_at(1, 0, 16);
	request.generation++;
	assert(!gim_mig_queue_append(&queue, &request, 256));
	assert(gim_mig_queue_complete(&queue, &spans[0]) == -EINVAL);
	assert(gim_mig_queue_append(&queue, &request, 256) == -EINVAL);
	request.offset = queue.cursor;
	request.token++;
	assert(gim_mig_queue_append(&queue, &request, 256) == -EAGAIN);
}

static void bad_completions(void)
{
	struct gim_mig_lease_queue queue;
	struct gim_mig_shmem_span original = span_at(10, 0, 64), request;

	gim_mig_queue_init(&queue, GIM_MIG_MAX_LEASES, 0);
	assert(!gim_mig_queue_append(&queue, &original, 256));
	request = original;
	request.generation++;
	assert(gim_mig_queue_complete(&queue, &request) == -EINVAL);
	request = original;
	request.token++;
	assert(gim_mig_queue_complete(&queue, &request) == -EINVAL);
	request = original;
	request.offset++;
	assert(gim_mig_queue_complete(&queue, &request) == -EINVAL);
	request = original;
	request.length--;
	assert(gim_mig_queue_complete(&queue, &request) == -EINVAL);
	request = original;
	request.flags = GIM_MIG_SHMEM_SPAN_EOF;
	assert(gim_mig_queue_complete(&queue, &request) == -EINVAL);
	assert(queue.count == 1 && !gim_mig_queue_ready(&queue));
}

static void malformed_header_behind_hole(void)
{
	struct gim_mig_lease_queue queue;
	struct gim_mig_stream stream = { 0 };
	struct gim_mig_shmem_span first = span_at(1, 0, 8), second = span_at(2, 8, 8);
	struct gim_mig_lease *entry;
	unsigned char ring[64] = { 0 }; /* The frame length is deliberately invalid. */

	gim_mig_queue_init(&queue, 2, 0);
	assert(!gim_mig_queue_append(&queue, &first, sizeof(ring)));
	assert(!gim_mig_queue_append(&queue, &second, sizeof(ring)));
	assert(!gim_mig_queue_complete(&queue, &second));
	assert(!gim_mig_queue_ready(&queue) && !stream.bytes);
	assert(!gim_mig_queue_complete(&queue, &first));
	entry = gim_mig_queue_ready(&queue);
	assert(!gim_mig_stream_feed(&stream, ring + entry->span.offset,
		entry->span.length, 64, 1024, 64));
	gim_mig_queue_pop(&queue);
	entry = gim_mig_queue_ready(&queue);
	assert(gim_mig_stream_feed(&stream, ring + entry->span.offset,
		entry->span.length, 64, 1024, 64) == -EINVAL);
	assert(queue.count == 1); /* Error aborts the session instead of publishing a bad prefix. */
}

/* Independent absolute byte counters verify the modulo ring under arbitrary completion order. */
static void randomized_ring(bool target, unsigned int limit)
{
	enum { RING_SIZE = 512, GAP = 64, DATA_SIZE = 65536 };
	struct gim_mig_lease_queue queue;
	struct gim_mig_stream stream = { 0 };
	unsigned char data[DATA_SIZE], ring[RING_SIZE] = { 0 };
	size_t device = 0, acquired = 0, completed = 0, cursor = 0;
	size_t rounds = 0, n, available, reference;
	uint64_t token = 0;

	fill_frames(data, sizeof(data));
	gim_mig_queue_init(&queue, limit, 0);
	while (completed < sizeof(data) || (target && device < sizeof(data))) {
		assert(++rounds < DATA_SIZE * 100);
		if (target) {
			available = gim_mig_ring_readable(device & (RING_SIZE - 1), cursor, RING_SIZE);
			assert(available == completed - device);
			n = available & ~(GAP - 1);
			if (n) {
				n = GAP * (1 + random_u32() % (n / GAP));
				while (n--) {
					assert(ring[device & (RING_SIZE - 1)] == data[device]);
					device++;
				}
			}
			available = gim_mig_ring_writable(device & (RING_SIZE - 1), queue.cursor,
				RING_SIZE, GAP);
			reference = RING_SIZE - GAP - (acquired - device);
		} else {
			available = gim_mig_ring_writable(cursor, device & (RING_SIZE - 1), RING_SIZE, GAP);
			assert(available == RING_SIZE - GAP - (device - completed));
			n = available & ~(GAP - 1);
			if (n > sizeof(data) - device)
				n = sizeof(data) - device;
			while (n--) {
				ring[device & (RING_SIZE - 1)] = data[device];
				device++;
			}
			available = gim_mig_ring_readable(queue.cursor, device & (RING_SIZE - 1), RING_SIZE);
			reference = device - acquired;
		}
		assert(available == reference);
		if (queue.count < queue.limit && acquired < sizeof(data) && available) {
			struct gim_mig_shmem_span span;

			n = 1 + random_u32() % 97;
			if (n > available)
				n = available;
			if (n > RING_SIZE - queue.cursor)
				n = RING_SIZE - queue.cursor;
			if (n > sizeof(data) - acquired)
				n = sizeof(data) - acquired;
			span = span_at(++token, queue.cursor, n);
			if (target)
				memcpy(ring + span.offset, data + acquired, n);
			else
				assert(!memcmp(ring + span.offset, data + acquired, n));
			assert(!gim_mig_queue_append(&queue, &span, RING_SIZE));
			acquired += n;
		}
		if (queue.count && (random_u32() % 3 || queue.count == queue.limit || !available)) {
			unsigned int index = random_u32() % queue.count;
			struct gim_mig_lease *entry = &queue.entries[(queue.head + index) % queue.limit];

			if (!entry->done)
				assert(!gim_mig_queue_complete(&queue, &entry->span));
			completed += drain(&queue, &stream, ring, RING_SIZE, &cursor);
		}
		assert(queue.cursor == (acquired & (RING_SIZE - 1)));
		assert(stream.bytes == completed);
	}
	assert(!queue.count && acquired == sizeof(data));
	assert(gim_mig_stream_complete(&stream));
}

int main(void)
{
	unsigned int order[] = { 0, 1, 2, 3, 4 };
	unsigned int i;

	permutations(order, 0);
	saturation_and_cancel();
	bad_completions();
	malformed_header_behind_hole();
	for (i = 0; i < 40; i++) {
		randomized_ring(false, i & 1 ? 1 : GIM_MIG_MAX_LEASES);
		randomized_ring(true, i & 1 ? 1 : GIM_MIG_MAX_LEASES);
	}
	puts("PASS: 120 completion permutations and 80 source/target ring simulations");
	return 0;
}
