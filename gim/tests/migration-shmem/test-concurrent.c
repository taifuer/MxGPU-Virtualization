/* SPDX-License-Identifier: MIT */
/*
 * Concurrent transport simulation using the production queue/parser helpers.
 * pthreads model a device worker, an ordered acquirer, and network completions.
 * The session/closing scaffold is a test model, not the kernel lifetime code;
 * DMA, WC ordering, VFIO fops, krefs and reset/remove hooks are not executed.
 */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "gim_mig_queue.h"

enum { RING_SIZE = 1024, GAP = 64, DATA_SIZE = 65536, CHANNELS = 4 };

struct session {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	struct gim_mig_lease_queue queue;
	struct gim_mig_stream stream;
	unsigned char ring[RING_SIZE], input[DATA_SIZE], output[DATA_SIZE];
	size_t absolute[GIM_MIG_MAX_LEASES];
	bool busy[GIM_MIG_MAX_LEASES];
	uint64_t generation, token, fault_token;
	uint32_t seed;
	unsigned int limit;
	bool target, force_full, hold_head, head_waiting;
	bool closing, acquire_done;
	size_t device, acquired, published, cancelled_at;
	unsigned int completions, late, invalid, full_waits, out_of_order;
};

struct thread_arg {
	struct session *session;
	uint32_t random;
};

struct totals {
	unsigned int sessions, cancelled, completions, late, invalid, full_waits, out_of_order;
	size_t verified, wraps;
};

/* Immutable case identifiers remain available if any worker fails. */
static const struct session *active;

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "FAIL seed=0x%08x generation=%llu direction=%s limit=%u " \
			"line=%d: %s\n", active ? active->seed : 0, \
			(unsigned long long)(active ? active->generation : 0), \
			active && active->target ? "target" : "source", \
			active ? active->limit : 0, __LINE__, #expr); \
		abort(); \
	} \
} while (0)

static uint32_t random_u32(uint32_t *state)
{
	*state ^= *state << 13;
	*state ^= *state >> 17;
	*state ^= *state << 5;
	return *state;
}

static void wait_changed(struct session *s)
{
	struct timespec deadline;

	CHECK(!clock_gettime(CLOCK_MONOTONIC, &deadline));
	deadline.tv_sec += 10;
	CHECK(!pthread_cond_timedwait(&s->changed, &s->lock, &deadline));
}

static void wake_changed(struct session *s)
{
	CHECK(!pthread_cond_broadcast(&s->changed));
}

/* Independent absolute positions check the helpers' modulo arithmetic. */
static void invariant(struct session *s)
{
	size_t bytes = 0;
	unsigned int i;

	if (s->closing) {
		CHECK(!s->queue.count && s->published == s->cancelled_at);
		return;
	}
	CHECK(s->queue.count <= s->limit);
	CHECK(s->queue.cursor == s->acquired % RING_SIZE);
	CHECK(s->stream.bytes == s->published);
	if (s->target) {
		CHECK(s->device <= s->published && s->published <= s->acquired);
		CHECK(s->acquired - s->device <= RING_SIZE - GAP);
	} else {
		CHECK(s->published <= s->acquired && s->acquired <= s->device);
		CHECK(s->device - s->published <= RING_SIZE - GAP);
	}
	for (i = 0; i < s->queue.count; i++) {
		unsigned int slot = (s->queue.head + i) % s->limit;
		const struct gim_mig_shmem_span *span = &s->queue.entries[slot].span;

		CHECK(span->generation == s->generation);
		CHECK(s->absolute[slot] == s->published + bytes);
		CHECK(span->offset == s->absolute[slot] % RING_SIZE);
		bytes += span->length;
	}
	CHECK(bytes == s->acquired - s->published);
}

static void cancel_locked(struct session *s)
{
	if (!s->closing) {
		s->closing = true;
		s->cancelled_at = s->published;
		/* Same production helper used to invalidate the entire lease queue. */
		gim_mig_queue_init(&s->queue, s->limit, 0);
		wake_changed(s);
	}
}

static void publish_locked(struct session *s)
{
	struct gim_mig_lease *entry;

	while ((entry = gim_mig_queue_ready(&s->queue))) {
		CHECK(entry->span.offset == s->published % RING_SIZE);
		CHECK(!memcmp(s->ring + entry->span.offset,
			s->input + s->published, entry->span.length));
		CHECK(!gim_mig_stream_feed(&s->stream, s->ring + entry->span.offset,
			entry->span.length, 64, 512, 64));
		s->published += entry->span.length;
		gim_mig_queue_pop(&s->queue);
	}
}

static void *device_worker(void *opaque)
{
	struct thread_arg *arg = opaque;
	struct session *s = arg->session;

	CHECK(!pthread_mutex_lock(&s->lock));
	while (!s->closing && s->device < DATA_SIZE) {
		size_t available, reference, offset = s->device % RING_SIZE, n;

		invariant(s);
		if (s->target) {
			available = gim_mig_ring_readable(offset, s->published % RING_SIZE, RING_SIZE);
			reference = s->published - s->device;
		} else {
			available = gim_mig_ring_writable(s->published % RING_SIZE,
				offset, RING_SIZE, GAP);
			reference = RING_SIZE - GAP - (s->device - s->published);
		}
		CHECK(available == reference);
		n = available & ~(GAP - 1);
		if (!n) {
			wait_changed(s);
			continue;
		}
		n = GAP * (1 + random_u32(&arg->random) % (n / GAP));
		if (n > RING_SIZE - offset)
			n = RING_SIZE - offset;
		if (n > DATA_SIZE - s->device)
			n = DATA_SIZE - s->device;
		CHECK(!pthread_mutex_unlock(&s->lock));
		/* The cursor is published only after the simulated transfer completes. */
		if (s->target)
			memcpy(s->output + s->device, s->ring + offset, n);
		else
			memcpy(s->ring + offset, s->input + s->device, n);
		sched_yield();
		CHECK(!pthread_mutex_lock(&s->lock));
		s->device += n;
		wake_changed(s);
	}
	CHECK(!pthread_mutex_unlock(&s->lock));
	return NULL;
}

static void *acquire_worker(void *opaque)
{
	struct thread_arg *arg = opaque;
	struct session *s = arg->session;

	CHECK(!pthread_mutex_lock(&s->lock));
	while (!s->closing && s->acquired < DATA_SIZE) {
		struct gim_mig_shmem_span span = {
			.argsz = sizeof(span), .generation = s->generation,
			.token = s->token + 1, .offset = s->queue.cursor, .length = 1,
		};
		size_t available, reference, n;
		unsigned int slot;

		invariant(s);
		if (s->target) {
			available = gim_mig_ring_writable(s->device % RING_SIZE,
				s->queue.cursor, RING_SIZE, GAP);
			reference = RING_SIZE - GAP - (s->acquired - s->device);
		} else {
			available = gim_mig_ring_readable(s->queue.cursor,
				s->device % RING_SIZE, RING_SIZE);
			reference = s->device - s->acquired;
		}
		CHECK(available == reference);
		if (s->queue.count == s->limit) {
			CHECK(gim_mig_queue_append(&s->queue, &span, RING_SIZE) == -EAGAIN);
			s->full_waits++;
			wait_changed(s);
			continue;
		}
		if (!available) {
			wait_changed(s);
			continue;
		}
		n = s->force_full && s->token < GIM_MIG_MAX_LEASES ? 1 :
			1 + random_u32(&arg->random) % 97;
		if (n > available)
			n = available;
		if (n > RING_SIZE - s->queue.cursor)
			n = RING_SIZE - s->queue.cursor;
		if (n > DATA_SIZE - s->acquired)
			n = DATA_SIZE - s->acquired;
		span.length = n;
		slot = (s->queue.head + s->queue.count) % s->limit;
		CHECK(!gim_mig_queue_append(&s->queue, &span, RING_SIZE));
		s->absolute[slot] = s->acquired;
		s->busy[slot] = false;
		s->token++;
		s->acquired += n;
		wake_changed(s);
	}
	s->acquire_done = true;
	wake_changed(s);
	CHECK(!pthread_mutex_unlock(&s->lock));
	return NULL;
}

static int pick_locked(struct session *s, uint32_t *random)
{
	unsigned int i, start;

	if (!s->queue.count)
		return -1;
	start = random_u32(random) % s->queue.count;
	for (i = 0; i < s->queue.count; i++) {
		unsigned int slot = (s->queue.head + (start + i) % s->queue.count) % s->limit;

		if (!s->busy[slot] && !s->queue.entries[slot].done)
			return slot;
	}
	return -1;
}

static void *network_worker(void *opaque)
{
	struct thread_arg *arg = opaque;
	struct session *s = arg->session;

	CHECK(!pthread_mutex_lock(&s->lock));
	for (;;) {
		struct gim_mig_shmem_span span, invalid;
		size_t absolute, n;
		int slot;
		bool failure;

		if (s->closing || (s->acquire_done && !s->queue.count))
			break;
		slot = pick_locked(s, &arg->random);
		if (slot < 0) {
			wait_changed(s);
			continue;
		}
		s->busy[slot] = true;
		span = s->queue.entries[slot].span;
		absolute = s->absolute[slot];
		if (span.token == 1 && s->hold_head) {
			s->head_waiting = true;
			wake_changed(s);
			while (s->hold_head && !s->closing)
				wait_changed(s);
		}
		failure = span.token == s->fault_token;
		n = failure ? span.length / 2 : span.length;
		CHECK(!pthread_mutex_unlock(&s->lock));
		/* Payload access deliberately overlaps the other network/device threads. */
		if (s->target) {
			memcpy(s->ring + span.offset, s->input + absolute, n);
		} else {
			CHECK(!memcmp(s->ring + span.offset, s->input + absolute, n));
			memcpy(s->output + absolute, s->ring + span.offset, n);
		}
		if (random_u32(&arg->random) & 1)
			sched_yield();
		CHECK(!pthread_mutex_lock(&s->lock));
		if (failure) {
			CHECK(s->published <= absolute);
			cancel_locked(s);
		}
		if (s->closing) {
			CHECK(gim_mig_queue_complete(&s->queue, &span) == -EINVAL);
			s->late++;
			invariant(s);
			continue;
		}
		invalid = span;
		invalid.generation ^= 1ULL << 63;
		CHECK(gim_mig_queue_complete(&s->queue, &invalid) == -EINVAL);
		s->invalid++;
		if ((unsigned int)slot != s->queue.head)
			s->out_of_order++;
		CHECK(!gim_mig_queue_complete(&s->queue, &span));
		CHECK(gim_mig_queue_complete(&s->queue, &span) == -EINVAL);
		s->completions++;
		s->busy[slot] = false;
		publish_locked(s);
		invariant(s);
		wake_changed(s);
	}
	CHECK(!pthread_mutex_unlock(&s->lock));
	return NULL;
}

static void fill_frames(struct session *s)
{
	uint32_t random = s->seed;
	size_t offset, i;

	for (offset = 0; offset < DATA_SIZE;) {
		__u64 length = GAP * (1 + random_u32(&random) % 8);

		if (length > DATA_SIZE - offset)
			length = DATA_SIZE - offset;
		for (i = 0; i < length; i++) {
			size_t position = offset + i;

			/* High position bits distinguish stale data at the same ring offset. */
			s->input[position] = (position * 37 + s->seed) ^
				(position >> 8) ^ (position >> 16);
		}
		memcpy(s->input + offset + 8, &length, sizeof(length));
		offset += length;
	}
}

/* force_full tests a completed 63-entry suffix pinned behind the oldest lease. */
static void run_session(struct totals *totals, uint32_t seed, uint64_t generation,
		bool target, unsigned int limit, bool fail, bool force_full)
{
	struct session *s = calloc(1, sizeof(*s));
	struct thread_arg args[CHANNELS + 2];
	pthread_t threads[CHANNELS + 2];
	pthread_condattr_t attr;
	unsigned int i;

	CHECK(s);
	s->seed = seed;
	s->generation = generation;
	s->target = target;
	s->limit = limit;
	s->force_full = s->hold_head = force_full;
	s->fault_token = fail && !force_full ? 2 + seed % 31 : 0;
	active = s;
	/* Bound a mutex/join deadlock without limiting an explicitly longer run. */
	alarm(30);
	CHECK(!pthread_mutex_init(&s->lock, NULL));
	CHECK(!pthread_condattr_init(&attr));
	CHECK(!pthread_condattr_setclock(&attr, CLOCK_MONOTONIC));
	CHECK(!pthread_cond_init(&s->changed, &attr));
	CHECK(!pthread_condattr_destroy(&attr));
	gim_mig_queue_init(&s->queue, limit, 0);
	fill_frames(s);
	for (i = 0; i < CHANNELS + 2; i++) {
		args[i].session = s;
		args[i].random = seed ^ (0x9e3779b9U * (i + 1));
		if (!args[i].random)
			args[i].random = 1;
		CHECK(!pthread_create(&threads[i], NULL,
			i == 0 ? device_worker : i == 1 ? acquire_worker : network_worker, &args[i]));
	}
	if (force_full) {
		CHECK(!pthread_mutex_lock(&s->lock));
		while (!s->head_waiting || s->queue.count != GIM_MIG_MAX_LEASES ||
		       s->completions != GIM_MIG_MAX_LEASES - 1)
			wait_changed(s);
		CHECK(!s->published && !gim_mig_queue_ready(&s->queue));
		CHECK(s->queue.cursor == GIM_MIG_MAX_LEASES);
		if (fail)
			cancel_locked(s);
		else {
			s->hold_head = false;
			wake_changed(s);
		}
		CHECK(!pthread_mutex_unlock(&s->lock));
	}
	for (i = 0; i < CHANNELS + 2; i++)
		CHECK(!pthread_join(threads[i], NULL));
	invariant(s);
	CHECK(s->closing == fail);
	CHECK(!s->queue.count);
	if (fail) {
		CHECK(s->late);
		CHECK(!memcmp(s->input, s->output, target ? s->device : s->published));
		totals->cancelled++;
	} else {
		CHECK(s->acquired == DATA_SIZE && s->device == DATA_SIZE && s->published == DATA_SIZE);
		CHECK(gim_mig_stream_complete(&s->stream));
		CHECK(!memcmp(s->input, s->output, DATA_SIZE));
		totals->verified += DATA_SIZE;
		totals->wraps += DATA_SIZE / RING_SIZE;
	}
	totals->sessions++;
	totals->completions += s->completions;
	totals->late += s->late;
	totals->invalid += s->invalid;
	totals->full_waits += s->full_waits;
	totals->out_of_order += s->out_of_order;
	CHECK(!pthread_cond_destroy(&s->changed));
	CHECK(!pthread_mutex_destroy(&s->lock));
	alarm(0);
	active = NULL;
	free(s);
}

static void generation_collision(void)
{
	struct gim_mig_lease_queue queue;
	struct gim_mig_shmem_span old[GIM_MIG_MAX_LEASES], current;
	unsigned int i;

	gim_mig_queue_init(&queue, GIM_MIG_MAX_LEASES, 0);
	for (i = 0; i < GIM_MIG_MAX_LEASES; i++) {
		old[i] = (struct gim_mig_shmem_span) {
			.argsz = sizeof(old[i]), .generation = 19, .token = i + 1,
			.offset = i, .length = 1,
		};
		CHECK(!gim_mig_queue_append(&queue, &old[i], RING_SIZE));
	}
	/* A new session may reuse every token/offset/length, but never generation. */
	gim_mig_queue_init(&queue, GIM_MIG_MAX_LEASES, 0);
	for (i = 0; i < GIM_MIG_MAX_LEASES; i++) {
		current = old[i];
		current.generation++;
		CHECK(!gim_mig_queue_append(&queue, &current, RING_SIZE));
	}
	for (i = GIM_MIG_MAX_LEASES; i--;) {
		CHECK(gim_mig_queue_complete(&queue, &old[i]) == -EINVAL);
		current = old[i];
		current.generation++;
		CHECK(!gim_mig_queue_complete(&queue, &current));
		if (i)
			CHECK(!gim_mig_queue_ready(&queue));
	}
	while (gim_mig_queue_ready(&queue))
		gim_mig_queue_pop(&queue);
	CHECK(!queue.count);
}

static unsigned long option(const char *name, unsigned long fallback, unsigned long maximum)
{
	const char *text = getenv(name);
	char *end;
	unsigned long value;

	if (!text)
		return fallback;
	errno = 0;
	value = strtoul(text, &end, 0);
	CHECK(!errno && *text && !*end && value && value <= maximum);
	return value;
}

int main(void)
{
	const unsigned int limits[] = { 1, 4, GIM_MIG_MAX_LEASES };
	struct totals totals = { 0 };
	uint32_t seed = option("GIM_MIG_SIM_SEED", 0x817ab523U, UINT32_MAX), random = seed;
	unsigned int rounds = option("GIM_MIG_SIM_ROUNDS", 8, 1000), i, direction, mode;
	uint64_t generation = 1;

	generation_collision();
	for (i = 0; i < rounds; i++) {
		for (direction = 0; direction < 2; direction++) {
			for (mode = 0; mode < sizeof(limits) / sizeof(limits[0]); mode++) {
				uint32_t case_seed = random_u32(&random);

				run_session(&totals, case_seed, generation++, direction, limits[mode], false, false);
				run_session(&totals, case_seed, generation++, direction, limits[mode], true, false);
				/* A complete new generation immediately follows every injected failure. */
				run_session(&totals, case_seed, generation++, direction, limits[mode], false, false);
			}
		}
	}
	for (direction = 0; direction < 2; direction++) {
		run_session(&totals, seed, generation++, direction, GIM_MIG_MAX_LEASES, false, true);
		run_session(&totals, seed, generation++, direction, GIM_MIG_MAX_LEASES, true, true);
	}
	CHECK(totals.late && totals.full_waits && totals.out_of_order && totals.wraps);
	printf("PASS: threaded queue/parser seed=0x%08x rounds=%u sessions=%u cancellations=%u "
		"verified_bytes=%zu wraps=%zu completions=%u late_rejected=%u "
		"wrong_generation_rejected=%u full_waits=%u out_of_order=%u\n",
		seed, rounds, totals.sessions, totals.cancelled, totals.verified, totals.wraps,
		totals.completions, totals.late, totals.invalid, totals.full_waits, totals.out_of_order);
	return 0;
}
