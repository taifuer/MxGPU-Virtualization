/* SPDX-License-Identifier: MIT */
#ifndef GIM_MIG_QUEUE_H
#define GIM_MIG_QUEUE_H

#include "gim_mig_transfer.h"

#define GIM_MIG_MAX_LEASES 64

struct gim_mig_lease {
	struct gim_mig_shmem_span span;
	bool done;
};

/* Acquires append in stream order; completions may mark any outstanding entry. */
struct gim_mig_lease_queue {
	struct gim_mig_lease entries[GIM_MIG_MAX_LEASES];
	unsigned int head, count, limit;
	size_t cursor;
};

static inline void gim_mig_queue_init(struct gim_mig_lease_queue *queue,
		unsigned int limit, size_t cursor)
{
	memset(queue, 0, sizeof(*queue));
	queue->limit = limit;
	queue->cursor = cursor;
}

/* Append only after the acquire result has been copied to userspace. */
static inline int gim_mig_queue_append(struct gim_mig_lease_queue *queue,
		const struct gim_mig_shmem_span *span, size_t size)
{
	struct gim_mig_lease *entry;
	unsigned int tail;

	if (!size || (size & (size - 1)) ||
	    !queue->limit || queue->limit > GIM_MIG_MAX_LEASES ||
	    queue->cursor >= size || span->offset != queue->cursor ||
	    span->flags || !span->token || !span->length ||
	    span->length > size - queue->cursor)
		return -EINVAL;
	if (queue->count == queue->limit)
		return -EAGAIN;
	tail = (queue->head + queue->count) % queue->limit;
	entry = &queue->entries[tail];
	entry->span = *span;
	entry->done = false;
	queue->count++;
	queue->cursor = (queue->cursor + span->length) & (size - 1);
	return 0;
}

/* Destination callers drain their WC stores before marking a COMMIT done. */
static inline int gim_mig_queue_complete(struct gim_mig_lease_queue *queue,
		const struct gim_mig_shmem_span *span)
{
	unsigned int i;

	for (i = 0; i < queue->count; i++) {
		struct gim_mig_lease *entry = &queue->entries[(queue->head + i) % queue->limit];

		if (gim_mig_span_matches(&entry->span, span)) {
			if (entry->done)
				return -EINVAL;
			entry->done = true;
			return 0;
		}
	}
	return -EINVAL;
}

/* Only the completed prefix can enter the parser or advance hardware cursors. */
static inline struct gim_mig_lease *gim_mig_queue_ready(struct gim_mig_lease_queue *queue)
{
	if (!queue->count || !queue->entries[queue->head].done)
		return NULL;
	return &queue->entries[queue->head];
}

static inline void gim_mig_queue_pop(struct gim_mig_lease_queue *queue)
{
	memset(&queue->entries[queue->head], 0, sizeof(queue->entries[queue->head]));
	queue->head = (queue->head + 1) % queue->limit;
	queue->count--;
}

#endif
