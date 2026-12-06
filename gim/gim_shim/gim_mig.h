/* Copyright Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef GIM_MIG_H
#define GIM_MIG_H

#if defined(SUPPORT_LIVE_MIGRATION)
#include <linux/vfio.h>
#include <linux/vfio_pci_core.h>
#include <linux/kref.h>
#include <linux/rwsem.h>

#include "gim_vfio_pci.h"
#include "gim_mig_buffer.h"
#include "gim_mig_transfer.h"
#include "gim_mig_queue.h"

struct gim_mig_device;

#define GIM_MIG_COPY_MASK_CTX \
		(0x1 << AMDGV_MIGRATION_CONTENT_CTX)
#define GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA \
		(0x1 << AMDGV_MIGRATION_CONTENT_VF_HW_STATIC_DATA)
#define GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA \
		(0x1 << AMDGV_MIGRATION_CONTENT_VF_HW_DYNAMIC_DATA)
#define GIM_MIG_COPY_MASK_VF_FB_DATA \
		(0x1 << AMDGV_MIGRATION_CONTENT_VF_FB_DATA)
#define GIM_MIG_COPY_MASK_VF_FB_BITMAP \
		(0x1 << AMDGV_MIGRATION_CONTENT_VF_FB_BITMAP)

enum gim_mig_thread_state {
	/* Thread is actively copying data*/
	GIM_MIG_THREAD_RUNNING = 0,
	/* Thread is paused, waiting for data to become available*/
	GIM_MIG_THREAD_PAUSED = 1,
	/* Thread encountered an error and is in abnormal state, migration should fail */
	GIM_MIG_THREAD_ABNORMAL = 2,
};

struct gim_mig_msg_section {
	uint64_t valid:1; // 1 if this section is valid
	/* the granularity of the bitmap,
	 * valid when section is bitmap
	 * The size of one bit represents is 2^granularity * 4KB
	 */
	uint64_t granularity:4;
	uint64_t length:59;//length of the data
	uint64_t offset;//offset in the package
};

struct gim_mig_msg_header {
	uint32_t version; // version of the data package
	uint64_t length;//size of the msg and dirty fb
	uint64_t seq;//sequence number of the data package
	struct gim_mig_msg_section sec[AMDGV_MIGRATION_CONTENT_MAX];//sections in the data package
	uint32_t checksum;//checksum of the data package
};

struct gim_mig_file {
	struct kref ref;
	struct gim_mig_vf_ctx *vf_ctx;
	struct gim_mig_buffer *buffer;
	struct gim_mig_buffer *msg_buffer;
	struct mutex producer_lock;
	wait_queue_head_t io_wq;
	struct gim_mig_stream stream;
	struct gim_mig_lease_queue leases;
	uint64_t generation, next_token;
	atomic64_t pending_bytes;
	unsigned int mode;
	int error;
	bool closing, save_final, producer_busy, shared_capable, buffer_exported, input_done;
	struct file *filp; // data_fd used by Qemu to read/write data
	struct mutex lock; // serialize payload operations, mode, stream accounting, and leases
	bool enabled;
	uint64_t seq; // current sequence number of the data package/msg
	bool is_target; // false: on source, true: on target
	uint64_t total_bytes_fd; // how many bytes need to be copied in one loop, fd level
	ssize_t left_bytes_fd; // how many bytes left to be copied to/from ringbuffer in one loop, fd level
	uint64_t copied_size_thread; // how many bytes have been copied to/from ringbuffer, thread level
	uint32_t next_copy_mask; // mask indicating which section to copy
	uint32_t copied_mask; // mask indicating which section has been copied
	void *shadow_bitmap; // shadow bitmap of the FB
	uint64_t shadow_fb_len; //length of the dirty FB in shadow_bitmap
	struct mutex shadow_lock; // protect the shadow bitmap and shadow_fb_len

	struct {
		char *va_ptr; // virtual address of the msg buffer
		uint32_t size; // size of the msg buffer
		void *bitmap; // pointer to the dirty page bitmap in msg.va_ptr
		uint64_t bit_pos; // the processed position in bitmap
		/* if the len of the incoming buffer does not aligned to page size of the bitmap,
		 * @off represents the copied position in one page
		 */
		uint32_t off;
		uint64_t msg_gpu_addr; // GPU address of the msg buffer
		struct oss_dma_mem_info *msg_handle; // handle to the msg buffer
	} msg; // buffer for ctrl, FW static/dynamic data, CTX, bitmap

	struct {
		size_t rptr, wptr; // read/write pointer of the ring buffer
		uint64_t buf_mask; // mask of the ring buffer
		struct task_struct *thread; // thread to copy data from VRAM to ring buffer, or vice versa
		/* signal to copy_thread
		 * to copy data into ring buffer on source,
		 * to copy data from ring buffer on destination.
		 */
		wait_queue_head_t copy_thread_wq;
		enum gim_mig_thread_state state; // state of the thread
		uint32_t size; // size of the ring buffer
		void *va_ptr; // virtual address of the ring buffer
		uint64_t gpu_addr; // GPU address of the ring buffer
		bool enabled;
		struct oss_dma_mem_info *buf; // handle to the ring buffer
	} ring; // buffer ring to copy data
};

struct gim_mig_vf_ctx {
	struct gim_mig_device *gdev;
	unsigned int mig_flags;
	enum vfio_device_mig_state curr_state; // current state of migration
	/* Serialize VF transitions and session attachment. The worker never takes this lock;
	 * producer_lock protects frame production and the copy mask shared with it.
	 */
	struct mutex mig_state_lock;
	struct gim_mig_file *migf; // current migration; remains attached while closing
	uint64_t fb_size;// FB size
	uint32_t fb_bitmap_bits; // number of bits for the VF FB
	uint32_t fb_bitmap_size; // size of the VF FB bitmap
	int vf_idx;
	struct amdgv_migration_ctx ctx;
	int vf_sched_state;
	bool inited;
	bool resetting;
	bool suspended;
	bool target_resume_pending;
};

struct gim_mig_device {
	struct kref ref;
	struct list_head node;
	struct pci_dev *pdev;
	struct rw_semaphore access;
	bool dead;
	struct gim_dev_data *pf_data;
	struct gim_mig_vf_ctx vf_ctx[AMDGV_MAX_VF_NUM];
	uint64_t fw_s_size;// size of fw static data
	uint64_t fw_d_size;// size of fw dynamic data
	uint32_t fb_page_size;// page size of the fb
};

#define GIM_MIG_RING_BUF_SIZE (0x1 << 25)
#define GIM_MIG_FB_PAGE_SIZE (gdev->fb_page_size)
#define GIM_MIG_BITMAP_OFFSET \
		(sizeof(struct gim_mig_msg_header) + \
		 sizeof(struct amdgv_migration_ctx) + \
		 gdev->fw_d_size + gdev->fw_s_size)

#define GIM_MIG_VF_FB_SIZE(vf_idx) (gdev->vf_ctx[vf_idx].fb_size)
#define GIM_MIG_VF_FB_BITMAP_BITS(vf_idx) \
		(GIM_MIG_VF_FB_SIZE(vf_idx) / GIM_MIG_FB_PAGE_SIZE)
#define GIM_MIG_VF_FB_BITMAP_SIZE(vf_idx) \
		(roundup(DIV_ROUND_UP(GIM_MIG_VF_FB_BITMAP_BITS(vf_idx), 8), PAGE_SIZE))
/* Align the size of msg buffer to simplify the calculation when put it into ring buffer */
#define  GIM_MIG_VF_MSG_BUF_SIZE(vf_idx) \
		roundup(GIM_MIG_BITMAP_OFFSET + GIM_MIG_VF_FB_BITMAP_SIZE(vf_idx), \
			GIM_MIG_FB_PAGE_SIZE)

int gim_mig_init(struct pci_dev *pdev);
void gim_mig_fini(struct pci_dev *pdev);
int gim_get_mig_info(struct device *dev, struct gim_mig_info *mig_info);
void gim_mig_revoke(struct device *dev);
void *gim_mig_reset_begin(struct device *dev, bool hot);
void gim_mig_reset_end(void *guard, bool success);
#endif
#endif
