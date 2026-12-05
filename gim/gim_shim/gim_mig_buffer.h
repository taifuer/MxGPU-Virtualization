/* SPDX-License-Identifier: MIT */
#ifndef GIM_MIG_BUFFER_H
#define GIM_MIG_BUFFER_H

#include <linux/fs.h>
#include <linux/kref.h>

struct gim_mig_buffer {
	struct kref ref;
	void *addr;
	struct page **pages;
	size_t size;
	unsigned int nr_pages;
	bool writable;
};

struct gim_mig_buffer *gim_mig_buffer_alloc(size_t size, bool writable);
void gim_mig_buffer_put(struct gim_mig_buffer *buffer);
struct file *gim_mig_buffer_file(struct gim_mig_buffer *buffer);

#endif
