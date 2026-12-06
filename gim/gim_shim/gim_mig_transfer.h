/* SPDX-License-Identifier: MIT */
#ifndef GIM_MIG_TRANSFER_H
#define GIM_MIG_TRANSFER_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#endif
#include "gim_mig_shmem.h"

/* MIG_VERSION=1 has its native-endian u64 length at byte offset eight. */
#define GIM_MIG_STREAM_PREFIX 16

struct gim_mig_stream {
	unsigned char prefix[GIM_MIG_STREAM_PREFIX];
	size_t prefix_used;
	__u64 frame_total;
	__u64 frame_remaining;
	__u64 bytes;
};

static inline bool gim_mig_stream_complete(const struct gim_mig_stream *stream)
{
	return !stream->prefix_used && !stream->frame_remaining;
}

/* Account arbitrary fragments, including a length field split across a wrap. */
static inline int gim_mig_stream_feed(struct gim_mig_stream *stream,
		const void *data, size_t len, __u64 minimum, __u64 maximum, __u64 align)
{
	const unsigned char *p = data;
	size_t n;

	if (!align || minimum < GIM_MIG_STREAM_PREFIX || maximum < minimum ||
	    (__u64)len > ~(__u64)0 - stream->bytes)
		return -EINVAL;
	while (len) {
		if (!stream->frame_remaining) {
			n = GIM_MIG_STREAM_PREFIX - stream->prefix_used;
			if (n > len)
				n = len;
			memcpy(stream->prefix + stream->prefix_used, p, n);
			stream->prefix_used += n;
			stream->bytes += n;
			p += n;
			len -= n;
			if (stream->prefix_used < GIM_MIG_STREAM_PREFIX)
				continue;
			memcpy(&stream->frame_total, stream->prefix + 8, sizeof(__u64));
			if (stream->frame_total < minimum || stream->frame_total > maximum ||
			    stream->frame_total % align)
				return -EINVAL;
			stream->frame_remaining = stream->frame_total - GIM_MIG_STREAM_PREFIX;
			if (!stream->frame_remaining)
				stream->prefix_used = 0;
		}
		n = len;
		if ((__u64)n > stream->frame_remaining)
			n = stream->frame_remaining;
		stream->frame_remaining -= n;
		stream->bytes += n;
		p += n;
		len -= n;
		if (!stream->frame_remaining)
			stream->prefix_used = 0;
	}
	return 0;
}

static inline bool gim_mig_span_matches(const struct gim_mig_shmem_span *lease,
		const struct gim_mig_shmem_span *span)
{
	return lease->token && !span->flags &&
		lease->generation == span->generation && lease->token == span->token &&
		lease->offset == span->offset && lease->length == span->length;
}

static inline size_t gim_mig_ring_readable(size_t read, size_t write, size_t size)
{
	return (write - read) & (size - 1);
}

static inline size_t gim_mig_ring_writable(size_t read, size_t write,
		size_t size, size_t gap)
{
	return (size + read - write - gap) & (size - 1);
}

struct gim_mig_dirty_run {
	__u64 fb_offset;
	__u64 next_bit;
	size_t length;
	__u32 next_offset;
};

/* [first, end) contains only dirty pages. Commit the cursor after DMA succeeds. */
static inline int gim_mig_dirty_run_plan(__u64 first, __u64 end,
		__u32 page_size, __u32 offset, size_t window, struct gim_mig_dirty_run *run)
{
	__u64 bytes, advance;

	if (!page_size || (page_size & (page_size - 1)) || offset >= page_size ||
	    !window || first >= end || end > ~(__u64)0 / page_size)
		return -EINVAL;
	bytes = (end - first) * page_size - offset;
	run->fb_offset = first * page_size + offset;
	run->length = bytes < window ? bytes : window;
	advance = offset + (__u64)run->length;
	run->next_bit = first + advance / page_size;
	run->next_offset = advance & (page_size - 1);
	return 0;
}
#endif
