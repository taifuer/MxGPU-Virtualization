/* SPDX-License-Identifier: MIT */
/* Production run arithmetic; bitmap discovery and synchronous DMA are modeled. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "gim_mig_transfer.h"

#define MAX_PAGES 129
#define MAX_PAGE_SIZE 64
#define MAX_BYTES (MAX_PAGES * MAX_PAGE_SIZE)
#define RING_SIZE 256

static uint32_t seed = 0x817ab523, random_state;
static unsigned int cases;
static size_t copies, verified_bytes, wraps;

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "seed=%#x case=%u line=%u: %s\n", \
			seed, cases, __LINE__, #condition); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static uint32_t random_u32(void)
{
	random_state ^= random_state << 13;
	random_state ^= random_state >> 17;
	random_state ^= random_state << 5;
	return random_state;
}

/* The oracle enumerates each original dirty byte, independently of run arithmetic. */
static size_t transfer(const bool *dirty, size_t pages, size_t page_size,
		size_t initial_offset, size_t max_window, size_t ring_pos, bool random_window)
{
	unsigned char source[MAX_BYTES], target[MAX_BYTES], expected[MAX_BYTES];
	unsigned char ring[RING_SIZE + 2];
	size_t positions[MAX_BYTES], reference_left[MAX_PAGES] = { 0 };
	bool remaining[MAX_PAGES];
	size_t first = 0, end, cursor, offset = initial_offset;
	size_t i, total = 0, sent = 0, count = 0, window, wanted;
	struct gim_mig_dirty_run run;

	cases++;
	CHECK(pages <= MAX_PAGES && page_size <= MAX_PAGE_SIZE);
	CHECK(initial_offset < page_size && max_window && ring_pos < RING_SIZE);
	memcpy(remaining, dirty, pages * sizeof(*dirty));
	memset(target, 0xcd, sizeof(target));
	memset(ring, 0xa7, sizeof(ring));
	while (first < pages && !dirty[first])
		first++;
	cursor = first;
	for (i = 0; i < pages * page_size; i++) {
		source[i] = (i * 37 + seed) ^ (i >> 8) ^ (i >> 16);
		if (dirty[i / page_size] && i >= first * page_size + initial_offset) {
			positions[total] = i;
			expected[total++] = source[i];
			reference_left[i / page_size]++;
		}
	}
	while (sent < total) {
		first = cursor;
		while (first < pages && !remaining[first])
			first++;
		CHECK(!offset || first == cursor);
		end = first;
		while (end < pages && remaining[end])
			end++;
		window = random_window ? 1 + random_u32() % max_window : max_window;
		if (window > RING_SIZE - ring_pos)
			window = RING_SIZE - ring_pos;
		CHECK(!gim_mig_dirty_run_plan(first, end, page_size, offset, window, &run));

		wanted = 1;
		while (wanted < window && sent + wanted < total &&
		       positions[sent + wanted] == positions[sent] + wanted)
			wanted++;
		CHECK(run.fb_offset == positions[sent] && run.length == wanted);
		CHECK(run.next_bit * page_size + run.next_offset == positions[sent] + wanted);

		/* Source: modeled GPU writes the ring, then transport consumes it. */
		memcpy(ring + 1 + ring_pos, source + run.fb_offset, run.length);
		CHECK(!memcmp(ring + 1 + ring_pos, expected + sent, run.length));
		/* Target: transport writes independently expected bytes before GPU reads. */
		memset(ring + 1 + ring_pos, 0x5a, run.length);
		memcpy(ring + 1 + ring_pos, expected + sent, run.length);
		memcpy(target + run.fb_offset, ring + 1 + ring_pos, run.length);
		CHECK(ring[0] == 0xa7 && ring[RING_SIZE + 1] == 0xa7);

		/* Model the production commit only after a successful synchronous copy. */
		for (i = first; i < run.next_bit; i++)
			remaining[i] = false;
		cursor = run.next_bit;
		offset = run.next_offset;
		for (i = sent; i < sent + run.length; i++)
			reference_left[positions[i] / page_size]--;
		for (i = 0; i < pages; i++)
			CHECK(remaining[i] == (reference_left[i] != 0));
		sent += run.length;
		ring_pos = (ring_pos + run.length) % RING_SIZE;
		wraps += ring_pos == 0;
		count++;
	}
	for (i = 0; i < pages * page_size; i++) {
		bool copied = dirty[i / page_size] && reference_left[i / page_size] == 0;
		/* Bytes preceding the initial partial-page cursor were never requested. */
		size_t start = total ? positions[0] : pages * page_size;

		CHECK(target[i] == (copied && i >= start ? source[i] : 0xcd));
	}
	CHECK(!total || !offset);
	copies += count;
	verified_bytes += sent;
	return count;
}

static void boundaries(void)
{
	bool dirty[MAX_PAGES] = { true, true, true, true };
	struct gim_mig_dirty_run run, before;
	static const struct {
		__u64 first, end;
		__u32 page, offset;
		size_t window;
	} invalid[] = {
		{ 0, 1, 0, 0, 1 }, { 0, 1, 3, 0, 1 },
		{ 0, 1, 8, 8, 1 }, { 0, 1, 8, 0, 0 },
		{ 1, 1, 8, 0, 1 }, { 2, 1, 8, 0, 1 },
		{ 0, ~(__u64)0, 2, 0, 1 },
	};
	size_t i;

	/* Exact-fill previously issued three pages and a separate final-page copy. */
	CHECK(transfer(dirty, 4, 64, 0, RING_SIZE, 0, false) == 1);
	/* The first page's offset must be subtracted before a clean-page boundary. */
	CHECK(transfer(dirty, 5, 64, 33, RING_SIZE, 0, false) == 1);
	dirty[2] = false;
	CHECK(transfer(dirty, 5, 64, 33, RING_SIZE, 0, false) == 2);
	transfer(dirty, 5, 64, 63, 1, RING_SIZE - 1, false);

	/* Exercise a native bitmap word boundary and a final partial word. */
	memset(dirty, 0, sizeof(dirty));
	dirty[63] = dirty[64] = dirty[65] = dirty[128] = true;
	transfer(dirty, MAX_PAGES, 64, 17, RING_SIZE, RING_SIZE - 1, false);

	CHECK(!gim_mig_dirty_run_plan(5, 8, 4096, 0, 3 * 4096, &run));
	CHECK(run.fb_offset == 5 * 4096 && run.length == 3 * 4096);
	CHECK(run.next_bit == 8 && !run.next_offset);
	for (i = 1 << 21; i <= 1 << 22; i <<= 1) {
		CHECK(!gim_mig_dirty_run_plan(1, 3, i, i - 1, 1, &run));
		CHECK(run.fb_offset == 2 * i - 1 && run.length == 1);
		CHECK(run.next_bit == 2 && !run.next_offset);
		CHECK(!gim_mig_dirty_run_plan(1, 3, i, i - 1, (size_t)-1, &run));
		CHECK(run.length == i + 1 && run.next_bit == 3 && !run.next_offset);
	}
	CHECK(!gim_mig_dirty_run_plan(0, ~(__u64)0, 1, 0, (size_t)-1, &run));
	CHECK(run.length == (size_t)-1 && run.next_bit == (size_t)-1);
	for (i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
		memset(&run, 0xa5, sizeof(run));
		before = run;
		CHECK(gim_mig_dirty_run_plan(invalid[i].first, invalid[i].end,
			invalid[i].page, invalid[i].offset, invalid[i].window, &run) == -EINVAL);
		CHECK(!memcmp(&run, &before, sizeof(run)));
	}
}

static void exhaustive(void)
{
	static const size_t windows[] = { 1, 7, 8, RING_SIZE };
	static const size_t starts[] = { 0, 1, RING_SIZE - 1 };
	bool dirty[6];
	size_t mask, offset, w, r, p;

	for (mask = 0; mask < 64; mask++) {
		for (p = 0; p < 6; p++)
			dirty[p] = (mask >> p) & 1;
		for (offset = 0; offset < (mask ? 8 : 1); offset++)
			for (w = 0; w < sizeof(windows) / sizeof(*windows); w++)
				for (r = 0; r < sizeof(starts) / sizeof(*starts); r++)
					transfer(dirty, 6, 8, offset, windows[w], starts[r], false);
	}
}

static void randomized(void)
{
	bool dirty[MAX_PAGES];
	size_t n, p, pages, page_size;

	for (n = 0; n < 10000; n++) {
		pages = 1 + random_u32() % MAX_PAGES;
		page_size = 1U << (random_u32() % 7);
		for (p = 0; p < pages; p++)
			dirty[p] = (random_u32() % 4) != 0;
		transfer(dirty, pages, page_size, random_u32() % page_size,
			1 + random_u32() % (2 * RING_SIZE), random_u32() % RING_SIZE, true);
	}
}

int main(void)
{
	const char *value = getenv("GIM_MIG_SIM_SEED");

	if (value) {
		char *end;
		unsigned long parsed;

		errno = 0;
		parsed = strtoul(value, &end, 0);
		CHECK(!errno && end != value && !*end && parsed && parsed <= UINT32_MAX);
		seed = parsed;
	}
	random_state = seed;
	boundaries();
	exhaustive();
	randomized();
	printf("PASS: dirty-run byte oracle seed=%#x cases=%u copies=%zu verified_bytes=%zu wraps=%zu\n",
		seed, cases, copies, verified_bytes, wraps);
	return 0;
}
