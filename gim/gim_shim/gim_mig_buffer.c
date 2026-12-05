/* SPDX-License-Identifier: MIT */
#if defined(SUPPORT_LIVE_MIGRATION)
#include <linux/anon_inodes.h>
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/set_memory.h>

#include "gim_mig_buffer.h"

/* The buffer owns the pages; libgv only owns their DMA/GART registration. */
static void gim_mig_buffer_free_pages(struct gim_mig_buffer *buffer)
{
	unsigned int i;

	for (i = 0; i < buffer->nr_pages; i++)
		if (buffer->pages[i])
			__free_page(buffer->pages[i]);
	kvfree(buffer->pages);
	kfree(buffer);
}

static void gim_mig_buffer_destroy(struct kref *ref)
{
	struct gim_mig_buffer *buffer = container_of(ref, struct gim_mig_buffer, ref);

	vunmap(buffer->addr);
	/* Keep pages quarantined if their direct-map attributes cannot be restored. */
	if (WARN_ON_ONCE(set_pages_array_wb(buffer->pages, buffer->nr_pages)))
		return;
	gim_mig_buffer_free_pages(buffer);
}

void gim_mig_buffer_put(struct gim_mig_buffer *buffer)
{
	if (buffer)
		kref_put(&buffer->ref, gim_mig_buffer_destroy);
}

struct gim_mig_buffer *gim_mig_buffer_alloc(size_t size, bool writable)
{
	struct gim_mig_buffer *buffer;
	unsigned int i;
	int ret = -ENOMEM;

	if (!size || !PAGE_ALIGNED(size))
		return ERR_PTR(-EINVAL);
	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);
	buffer->size = size;
	buffer->nr_pages = size >> PAGE_SHIFT;
	buffer->writable = writable;
	kref_init(&buffer->ref);
	buffer->pages = kvcalloc(buffer->nr_pages, sizeof(*buffer->pages), GFP_KERNEL);
	if (!buffer->pages) {
		kfree(buffer);
		return ERR_PTR(-ENOMEM);
	}
	for (i = 0; i < buffer->nr_pages; i++) {
		buffer->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!buffer->pages[i])
			goto fail;
	}
	/* Change the direct-map aliases before creating a matching WC kernel VMA. */
	ret = set_pages_array_wc(buffer->pages, buffer->nr_pages);
	if (ret)
		goto restore;
	buffer->addr = vmap(buffer->pages, buffer->nr_pages, VM_MAP | VM_USERMAP,
			    pgprot_writecombine(PAGE_KERNEL));
	if (!buffer->addr) {
		ret = -ENOMEM;
		goto restore;
	}
	return buffer;
restore:
	if (WARN_ON_ONCE(set_pages_array_wb(buffer->pages, buffer->nr_pages)))
		return ERR_PTR(ret);
fail:
	gim_mig_buffer_free_pages(buffer);
	return ERR_PTR(ret);
}

static int gim_mig_buffer_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct gim_mig_buffer *buffer = file->private_data;

	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC) ||
	    vma->vm_pgoff || vma->vm_end - vma->vm_start != buffer->size)
		return -EINVAL;
	if (!buffer->writable && (vma->vm_flags & VM_WRITE))
		return -EACCES;
	vm_flags_clear(vma, VM_MAYEXEC | (buffer->writable ? 0 : VM_MAYWRITE));
	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND | VM_DONTCOPY);
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	/* The VMA's file reference keeps this buffer alive after fd close. */
	return remap_vmalloc_range(vma, buffer->addr, 0);
}

static int gim_mig_buffer_release(struct inode *inode, struct file *file)
{
	gim_mig_buffer_put(file->private_data);
	return 0;
}

static const struct file_operations gim_mig_buffer_fops = {
	.owner = THIS_MODULE,
	.mmap = gim_mig_buffer_mmap,
	.release = gim_mig_buffer_release,
};

struct file *gim_mig_buffer_file(struct gim_mig_buffer *buffer)
{
	struct file *file;

	kref_get(&buffer->ref);
	file = anon_inode_getfile("gim-migration-buffer", &gim_mig_buffer_fops,
				 buffer, buffer->writable ? O_RDWR : O_RDONLY);
	if (IS_ERR(file))
		gim_mig_buffer_put(buffer);
	return file;
}
#endif
