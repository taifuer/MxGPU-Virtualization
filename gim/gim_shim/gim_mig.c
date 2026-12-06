/* Copyright Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#if defined(SUPPORT_LIVE_MIGRATION)
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/file.h>
#include <linux/anon_inodes.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/poll.h>
#include <linux/fdtable.h>
#include <linux/sizes.h>
#include "gim.h"
#include "gim_iova_sys_mem.h"
#include "gim_vfio_pci.h"
#include "gim_debug.h"

extern struct gim_error_ring_buffer *gim_error_rb;

#define MIG_VERSION (1)

#define GIM_MIG_VF_MIGRATION_INVALID (-EINVAL)
#define GIM_MIG_VF_MIGRATION_PROCESSED (1)
#define GIM_MIG_VF_MIGRATION_SKIPPED (0)
#define GIM_MIG_VF_MIGRATION_FAILED (-EFAULT)

static DEFINE_MUTEX(gim_mig_devices_lock);
static LIST_HEAD(gim_mig_devices);
static bool gim_mig_hot_reset;
static atomic64_t gim_mig_generation = ATOMIC64_INIT(0);

static void gim_mig_device_destroy(struct kref *ref)
{
	struct gim_mig_device *gdev = container_of(ref, struct gim_mig_device, ref);
	int i;

	for (i = 0; i < AMDGV_MAX_VF_NUM; i++)
		mutex_destroy(&gdev->vf_ctx[i].mig_state_lock);
	pci_dev_put(gdev->pdev);
	kfree(gdev);
}

static void gim_mig_device_put(struct gim_mig_device *gdev)
{
	kref_put(&gdev->ref, gim_mig_device_destroy);
}

/* Return a context with a device reference and the hardware read gate held. */
static struct gim_mig_vf_ctx *gim_mig_context_get(struct device *dev)
{
	struct pci_dev *pf = pci_physfn(to_pci_dev(dev));
	struct gim_mig_device *gdev, *found = NULL;
	int index;

	mutex_lock(&gim_mig_devices_lock);
	list_for_each_entry(gdev, &gim_mig_devices, node) {
		if (gdev->pdev == pf && !READ_ONCE(gdev->dead)) {
			kref_get(&gdev->ref);
			found = gdev;
			break;
		}
	}
	mutex_unlock(&gim_mig_devices_lock);
	if (!found)
		return NULL;
	gdev = found;
	down_read(&gdev->access);
	if (READ_ONCE(gdev->dead))
		goto fail;
	index = gim_get_vf_idx(to_pci_dev(dev), gdev->pf_data);
	if (index < 0 || index >= AMDGV_MAX_VF_NUM)
		goto fail;
	return &gdev->vf_ctx[index];
fail:
	up_read(&gdev->access);
	gim_mig_device_put(gdev);
	return NULL;
}

static void gim_mig_context_put(struct gim_mig_vf_ctx *vf_ctx)
{
	up_read(&vf_ctx->gdev->access);
	gim_mig_device_put(vf_ctx->gdev);
}

static void gim_mig_session_destroy(struct kref *ref)
{
	struct gim_mig_file *migf = container_of(ref, struct gim_mig_file, ref);

	WARN_ON(migf->ring.thread || migf->ring.buf || migf->buffer || migf->msg_buffer);
	mutex_destroy(&migf->lock);
	mutex_destroy(&migf->producer_lock);
	mutex_destroy(&migf->shadow_lock);
	gim_mig_device_put(migf->vf_ctx->gdev);
	kfree(migf);
}

static void gim_mig_session_put(struct gim_mig_file *migf)
{
	kref_put(&migf->ref, gim_mig_session_destroy);
}

static void gim_mig_fail(struct gim_mig_file *migf, int error)
{
	cmpxchg(&migf->error, 0, error);
	WRITE_ONCE(migf->ring.state, GIM_MIG_THREAD_ABNORMAL);
	wake_up_all(&migf->io_wq);
	wake_up_all(&migf->ring.copy_thread_wq);
}

#define is_ring_empty(migf) ((READ_ONCE(migf->ring.rptr) & migf->ring.buf_mask) == \
				(READ_ONCE(migf->ring.wptr) & migf->ring.buf_mask))

#define gim_mig_get_fb_dirty_size(bitmap, total_bits, page_size) \
	(((uint64_t)page_size) * bitmap_weight((unsigned long *)(bitmap), (total_bits)))

static void gim_mig_do_finish_copy(struct gim_mig_vf_ctx *vf_ctx);


static int gim_mig_query_dirtybit_data(struct gim_mig_device *gdev,
					    int vf_idx,
					    uint64_t offset, uint64_t size,
					    void *bitmap_addr, uint64_t bitmap_size, bool dbit_preserve)
{
	struct amdgv_query_dirty_bit_data bm_info = { 0 };

	bm_info.query_fb_offset = offset;
	bm_info.query_size = size;
	bm_info.dbit_plane_data_buffer = bitmap_addr;
	bm_info.dbit_plane_data_size = bitmap_size;
	bm_info.dbit_preserve = dbit_preserve;// clear the Dbit
	bm_info.idx_vf = vf_idx;
	/* Always set to true, due to multiple times are called to predict the dirty FB size */
	bm_info.buffer_accumulate = true;

	if (amdgv_query_dirtybit_data(gdev->pf_data->adev, &bm_info))
		return -EFAULT;

	return 0;
}

static int gim_mig_update_shadow_dirtybit(struct gim_mig_file *migf, uint64_t *shadow_dirty_fb_len)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	int ret = 0;

	mutex_lock(&migf->shadow_lock);
	ret = gim_mig_query_dirtybit_data(gdev, vf_ctx->vf_idx,
					0, vf_ctx->fb_size,
					migf->shadow_bitmap,
					vf_ctx->fb_bitmap_size, false);
	if (!ret) {
		migf->shadow_fb_len = gim_mig_get_fb_dirty_size(migf->shadow_bitmap,
					vf_ctx->fb_bitmap_bits, GIM_MIG_FB_PAGE_SIZE);
		*shadow_dirty_fb_len = migf->shadow_fb_len;
	}

	mutex_unlock(&migf->shadow_lock);
	return ret;
}

static uint64_t gim_mig_get_dirtybit_from_shadow(struct gim_mig_file *migf)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	uint64_t dirty_fb_len = 0;

	mutex_lock(&migf->shadow_lock);
	memcpy(migf->msg.bitmap, migf->shadow_bitmap, GIM_MIG_VF_FB_BITMAP_SIZE(vf_ctx->vf_idx));
	dirty_fb_len  = migf->shadow_fb_len;
	memset(migf->shadow_bitmap, 0, GIM_MIG_VF_FB_BITMAP_SIZE(vf_ctx->vf_idx));
	migf->shadow_fb_len = 0;
	mutex_unlock(&migf->shadow_lock);

	return dirty_fb_len;
}

static uint32_t gim_mig_msg_checksum(struct gim_mig_msg_header *hdr)
{
	uint32_t checksum = 0;
	uint32_t cs_off = offsetof(struct gim_mig_msg_header, checksum);
	uint32_t *p = (uint32_t *)hdr;
	int i;

	for (i = 0; i < (sizeof(struct gim_mig_msg_header) / sizeof(uint32_t)); i++) {
		if (i == (cs_off / sizeof(uint32_t)))
			continue;
		checksum += p[i];
	}

	return checksum;
}

static bool gim_mig_msg_check(struct gim_mig_file *migf)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	struct gim_mig_msg_header *hdr = (void *)migf->msg.va_ptr;
	uint64_t sizes[AMDGV_MIGRATION_CONTENT_MAX] = {
		sizeof(struct amdgv_migration_ctx), gdev->fw_s_size, gdev->fw_d_size,
		0, vf_ctx->fb_bitmap_size,
	};
	uint64_t offsets[AMDGV_MIGRATION_CONTENT_MAX];
	uint64_t dirty;
	int i;

	if (hdr->version != MIG_VERSION || hdr->seq != migf->seq ||
	    hdr->checksum != gim_mig_msg_checksum(hdr))
		return false;
	offsets[0] = sizeof(*hdr);
	offsets[1] = offsets[0] + sizes[0];
	offsets[2] = offsets[1] + sizes[1];
	offsets[3] = 0;
	offsets[4] = GIM_MIG_BITMAP_OFFSET;
	/* MIG_VERSION=1 has fixed manifest sections; validate the entire snapshot first. */
	for (i = 0; i < AMDGV_MIGRATION_CONTENT_MAX; i++) {
		struct gim_mig_msg_section *sec = &hdr->sec[i];

		if (sec->valid && (i == AMDGV_MIGRATION_CONTENT_VF_FB_DATA ||
		    sec->offset != offsets[i] || sec->length != sizes[i]))
			return false;
	}
	dirty = gim_mig_get_fb_dirty_size(migf->msg.va_ptr + GIM_MIG_BITMAP_OFFSET,
			vf_ctx->fb_bitmap_bits, GIM_MIG_FB_PAGE_SIZE);
	if (!hdr->sec[AMDGV_MIGRATION_CONTENT_VF_FB_BITMAP].valid && dirty)
		return false;
	return hdr->length == migf->msg.size + dirty;
}

static bool gim_mig_ctx_check(struct gim_mig_vf_ctx *vf_ctx, struct amdgv_migration_ctx *ctx)
{
	bool ret = true;

	if (!amdgv_compare_mig_ctx(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx, ctx)) {
		gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
		ret = false;
	}

	return ret;
}

static int gim_mig_vf_data_import(struct gim_mig_file *migf)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	struct gim_mig_msg_header *hdr = (struct gim_mig_msg_header *)migf->msg.va_ptr;
	struct gim_mig_msg_section *sec;
	uint64_t offset, length;

	if (!gim_mig_msg_check(migf)) {
		gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
		return -EINVAL;
	}

	sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_CTX];
	if (sec->valid) {
		if (migf->copied_mask & GIM_MIG_COPY_MASK_CTX) {
			gim_warn("Duplicated content context in migration message.\n");
			gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
			return -EINVAL;
		}
		offset = sec->offset;
		length = sec->length;
		if (offset > migf->msg.size ||
		    length > migf->msg.size - offset)
			return -EINVAL;

		if (!gim_mig_ctx_check(vf_ctx, (struct amdgv_migration_ctx *)((void *)hdr + offset)))
			return -EINVAL;
		if (amdgv_migration_import(gdev->pf_data->adev, vf_ctx->vf_idx, (void *)hdr + offset,
				       length, AMDGV_MIGRATION_IMPORT_PHASE1_PREPARE))
			return -EFAULT;

		migf->copied_mask |= GIM_MIG_COPY_MASK_CTX;
	}
	sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_VF_HW_STATIC_DATA];
	if (sec->valid) {
		if (migf->copied_mask & GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA) {
			gim_warn("Duplicated VF HW static data in migration message.\n");
			gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
			return -EINVAL;
		}
		offset = sec->offset;
		length = sec->length;
		if (offset > migf->msg.size ||
		    length > migf->msg.size - offset)
			return -EINVAL;

		if (amdgv_migration_import_ex(gdev->pf_data->adev, vf_ctx->vf_idx, (void *)hdr + offset,
				       migf->msg.msg_gpu_addr + offset, length,
				       AMDGV_MIGRATION_IMPORT_PHASE2_STATIC_DATA))
			return -EFAULT;

		migf->copied_mask |= GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA;
	}
	sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_VF_HW_DYNAMIC_DATA];
	if (sec->valid) {
		if (migf->copied_mask & GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA) {
			gim_warn("Duplicated VF HW dynamic data in migration message.\n");
			gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
			return -EINVAL;
		}
		offset = sec->offset;
		length = sec->length;
		if (offset > migf->msg.size ||
		    length > migf->msg.size - offset)
			return -EINVAL;

		if (amdgv_migration_import_ex(gdev->pf_data->adev, vf_ctx->vf_idx, (void *)hdr + offset,
				       migf->msg.msg_gpu_addr + offset, length,
				       AMDGV_MIGRATION_IMPORT_PHASE3_DYNAMIC_DATA))
			return -EFAULT;

		migf->copied_mask |= GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA;
	}
	sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_VF_FB_BITMAP];
	if (sec->valid) {
		offset = sec->offset;
		length = sec->length;
		if (offset > migf->msg.size ||
		    length > migf->msg.size - offset)
			return -EINVAL;

		if (GIM_MIG_FB_PAGE_SIZE != ((1 << sec->granularity) << PAGE_SHIFT)) {
			gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
			return -EINVAL;
		}
		migf->msg.bitmap = ((void *)hdr) + offset;
	}

	migf->seq++;
	return 0;
}

static int gim_mig_vf_data_export(struct gim_mig_file *migf)
{
	uint32_t offset = 0;
	struct gim_mig_msg_section *sec;
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	struct gim_mig_msg_header *hdr = (struct gim_mig_msg_header *)migf->msg.va_ptr;

	if (hdr == NULL)
		return -ENOMEM;

	if (migf->next_copy_mask == 0)
		return 0;

	offset = sizeof(struct gim_mig_msg_header);
	if (migf->next_copy_mask & GIM_MIG_COPY_MASK_CTX) {
		sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_CTX];
		sec->length = sizeof(struct amdgv_migration_ctx);
		sec->offset = offset;

		if (amdgv_get_migration_ctx(gdev->pf_data->adev, vf_ctx->vf_idx,
					(struct amdgv_migration_ctx *)(((void *)hdr) + sec->offset)))
			return -EINVAL;

		sec->valid = 1;
		migf->copied_mask |= GIM_MIG_COPY_MASK_CTX;
		migf->next_copy_mask &= ~GIM_MIG_COPY_MASK_CTX;
	}

	offset += sizeof(struct amdgv_migration_ctx);
	if (migf->next_copy_mask & GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA) {
		sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_VF_HW_STATIC_DATA];
		sec->length = gdev->fw_s_size;
		sec->offset = offset;

		if (amdgv_migration_export_ex(gdev->pf_data->adev, vf_ctx->vf_idx, ((void *)hdr) + sec->offset,
				       migf->msg.msg_gpu_addr + sec->offset,
				       AMDGV_MIGRATION_EXPORT_PHASE1_STATIC_DATA))
			return -EFAULT;

		sec->valid = 1;
		migf->copied_mask |= GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA;
		migf->next_copy_mask &= ~GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA;
	}

	offset += gdev->fw_s_size;
	/* Qemu read the data without querying the size in STOP_COPY */
	if (migf->next_copy_mask & GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA) {
		sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_VF_HW_DYNAMIC_DATA];
		sec->length = gdev->fw_d_size;
		sec->offset = offset;

		if (amdgv_migration_export_ex(gdev->pf_data->adev, vf_ctx->vf_idx, ((void *)hdr) + sec->offset,
				migf->msg.msg_gpu_addr + sec->offset,
				AMDGV_MIGRATION_EXPORT_PHASE2_DYNAMIC_DATA))
			return -EFAULT;

		sec->valid = 1;
		migf->copied_mask |= GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA;
		migf->next_copy_mask &= ~GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA;
	}

	offset += gdev->fw_d_size;
	if (migf->next_copy_mask & GIM_MIG_COPY_MASK_VF_FB_BITMAP) {
		hdr->length += gim_mig_get_dirtybit_from_shadow(migf);

		sec = &hdr->sec[AMDGV_MIGRATION_CONTENT_VF_FB_BITMAP];
		sec->length = GIM_MIG_VF_FB_BITMAP_SIZE(vf_ctx->vf_idx);
		/* the position of bitmap is fixed at the end of msg_buf */
		sec->offset = GIM_MIG_BITMAP_OFFSET;
		sec->granularity = ilog2(GIM_MIG_FB_PAGE_SIZE >> PAGE_SHIFT);

		sec->valid = 1;
		offset = sec->offset + sec->length;
		migf->copied_mask |= GIM_MIG_COPY_MASK_VF_FB_BITMAP;
		migf->next_copy_mask &= ~GIM_MIG_COPY_MASK_VF_FB_BITMAP;
	}


	hdr->seq = migf->seq++;
	hdr->version = MIG_VERSION;
	hdr->length += migf->msg.size;
	hdr->checksum = gim_mig_msg_checksum(hdr);
	atomic64_add(hdr->length, &migf->pending_bytes);

	return 0;
}

static int __gim_mig_validate_vf_sched_state(enum amdgv_sched_state current_state,
					 enum amdgv_sched_state new_state)
{
	/*
	 * if the vf is in ACTIVE or SUSPEND state or ACTIVE -> SUSPEND, migrate the vf.
	 * if the vf is in AVAIL or UNAVAL state, finish migration and skip VF data transfer.
	 * if the vf is in FULLACCESS state or state is changed unexpectedly, fail the migration.
	 */
	switch (current_state) {
	case AMDGV_SCHED_ACTIVE:
		if (new_state == AMDGV_SCHED_SUSPEND ||
			new_state == AMDGV_SCHED_ACTIVE)
			return GIM_MIG_VF_MIGRATION_PROCESSED;
		else
			return GIM_MIG_VF_MIGRATION_FAILED;
		break;
	case AMDGV_SCHED_SUSPEND:
		if (new_state == AMDGV_SCHED_SUSPEND)
			return GIM_MIG_VF_MIGRATION_PROCESSED;
		else
			return GIM_MIG_VF_MIGRATION_FAILED;
		break;
	case AMDGV_SCHED_AVAIL:
		if (new_state == AMDGV_SCHED_AVAIL)
			return GIM_MIG_VF_MIGRATION_SKIPPED;
		else
			return GIM_MIG_VF_MIGRATION_FAILED;
		break;
	case AMDGV_SCHED_UNAVAL:
		if (new_state == AMDGV_SCHED_UNAVAL)
			return GIM_MIG_VF_MIGRATION_SKIPPED;
		else
			return GIM_MIG_VF_MIGRATION_FAILED;
		break;
	default:
		return GIM_MIG_VF_MIGRATION_FAILED;
		break;
	}
}

/*
 * Validate the VF schedule state for migration.
 *
 * Return values:
 *  GIM_MIG_VF_MIGRATION_PROCESSED (value: 1): migrate the vf
 *  GIM_MIG_VF_MIGRATION_SKIPPED (value: 0): finish migration and skip VF data transfer.
 *  negetive (-EFAULT/-ENOMEM): abort migration
 *
 * Allowed state transitions during migration:
 *  - ACTIVE  -> ACTIVE/SUSPEND
 *  - SUSPEND -> SUSPEND
 *  - AVAIL   -> AVAIL   (skip)
 *  - UNAVAL  -> UNAVAL  (skip)
 */
static int gim_mig_validate_vf_sched_state(struct gim_mig_vf_ctx *vf_ctx)
{
	union amdgv_vf_info *info;
	amdgv_dev_t adev = vf_ctx->gdev->pf_data->adev;
	int validate_result = 0;
	int ret = 0;
	info = (union amdgv_vf_info *)gim_kzalloc(sizeof(union amdgv_vf_info), GFP_KERNEL);
	if (info == NULL) {
		ret = -ENOMEM;
		goto err_exit;
	}

	if (amdgv_get_vf_info(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
			      AMDGV_GET_VF_SCHED_STATE, info)) {
		ret = -EFAULT;
		gim_kfree(info);
		goto err_exit;
	}

	if (vf_ctx->vf_sched_state == GIM_MIG_VF_MIGRATION_INVALID)
		vf_ctx->vf_sched_state = info->sched.state;

	validate_result = __gim_mig_validate_vf_sched_state(
		(enum amdgv_sched_state)vf_ctx->vf_sched_state, info->sched.state);
	vf_ctx->vf_sched_state = info->sched.state;

	gim_kfree(info);

	switch (validate_result) {
	case GIM_MIG_VF_MIGRATION_FAILED:
		ret = GIM_MIG_VF_MIGRATION_FAILED;
		goto err_exit;
	case GIM_MIG_VF_MIGRATION_SKIPPED:
		return 0;
	case GIM_MIG_VF_MIGRATION_PROCESSED:
		return 1;
	default:
		ret = -EFAULT;
		goto err_exit;
	}

err_exit:
	gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
	amdgv_migration_set_abort(adev, vf_ctx->vf_idx);
	return ret;
}

static int gim_mig_update_msg_copy_info(struct gim_mig_file *migf,
			uint64_t *initial_bytes, uint64_t *dirty_bytes,
			bool is_dyna, bool is_copy)
{
	int ret;
	uint64_t shadow_dirty_fb_len = 0;
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	amdgv_dev_t adev = vf_ctx->gdev->pf_data->adev;

	ret = gim_mig_validate_vf_sched_state(vf_ctx);
	if (ret <= 0)
		return ret;

	if (!migf->enabled) {
		gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
		amdgv_migration_set_abort(adev, vf_ctx->vf_idx);
		return -ENODEV;
	}

	if (!(migf->copied_mask & GIM_MIG_COPY_MASK_CTX))
		migf->next_copy_mask |= GIM_MIG_COPY_MASK_CTX;

	if (!(migf->copied_mask & GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA))
		migf->next_copy_mask |= GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA;

	if (is_dyna && !(migf->copied_mask & GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA))
		migf->next_copy_mask |= GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA;

	if (gim_mig_update_shadow_dirtybit(migf, &shadow_dirty_fb_len)) {
		gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_DATA_COPY_FAIL, 0);
		migf->next_copy_mask = 0;
		amdgv_migration_set_abort(adev, vf_ctx->vf_idx);
		return -EFAULT;
	}

	if (shadow_dirty_fb_len > 0)
		migf->next_copy_mask |= GIM_MIG_COPY_MASK_VF_FB_BITMAP;


	if (initial_bytes && migf->next_copy_mask != 0)
		*initial_bytes = migf->msg.size;

	if (dirty_bytes && shadow_dirty_fb_len > 0)
		*dirty_bytes = shadow_dirty_fb_len;

	return 0;
}

static uint64_t gim_mig_get_remaining_bytes(struct gim_mig_file *migf,
		uint64_t *initial_bytes, uint64_t *dirty_bytes)
{
	uint64_t pending = atomic64_read(&migf->pending_bytes);

	*initial_bytes = min_t(uint64_t, pending, migf->msg.size);
	*dirty_bytes = pending - *initial_bytes;
	return pending;
}

static int gim_mig_io_lock(struct gim_mig_file *migf)
{
	struct gim_mig_device *gdev = migf->vf_ctx->gdev;
	int ret = 0;

	down_read(&gdev->access);
	mutex_lock(&migf->lock);
	if (READ_ONCE(gdev->dead) || migf->closing || !migf->enabled)
		ret = -ENODEV;
	else if (READ_ONCE(migf->error))
		ret = READ_ONCE(migf->error);
	else if (migf->input_done)
		ret = -EBUSY;
	if (ret) {
		mutex_unlock(&migf->lock);
		up_read(&gdev->access);
	}
	return ret;
}

static void gim_mig_io_unlock(struct gim_mig_file *migf)
{
	mutex_unlock(&migf->lock);
	up_read(&migf->vf_ctx->gdev->access);
}

static size_t gim_mig_available(struct gim_mig_file *migf, size_t *offset)
{
	size_t read = smp_load_acquire(&migf->ring.rptr);
	size_t write = smp_load_acquire(&migf->ring.wptr);
	bool shared = READ_ONCE(migf->mode) != GIM_MIG_SHMEM_MODE_STREAM;
	size_t n;

	if (shared && READ_ONCE(migf->leases.count) == READ_ONCE(migf->leases.limit))
		return 0;
	if (migf->is_target) {
		*offset = shared ? READ_ONCE(migf->leases.cursor) : write;
		n = gim_mig_ring_writable(read, *offset, migf->ring.size,
					  migf->vf_ctx->gdev->fb_page_size);
	} else {
		*offset = shared ? READ_ONCE(migf->leases.cursor) : read;
		n = gim_mig_ring_readable(*offset, write, migf->ring.size);
	}
	return min(n, migf->ring.size - *offset);
}

/* 0 = final EOF, ENOMSG = temporary pre-copy exhaustion. */
static int gim_mig_empty_status(struct gim_mig_file *migf)
{
	int ret;

	if (migf->is_target || migf->leases.count)
		return -EAGAIN;
	/* Mask consumption and pending-byte publication form one producer transaction. */
	if (!mutex_trylock(&migf->producer_lock))
		return -EAGAIN;
	if (migf->producer_busy || migf->next_copy_mask ||
	    atomic64_read(&migf->pending_bytes) || !is_ring_empty(migf)) {
		WRITE_ONCE(migf->ring.state, GIM_MIG_THREAD_RUNNING);
		wake_up_all(&migf->ring.copy_thread_wq);
		ret = -EAGAIN;
	} else {
		ret = READ_ONCE(migf->save_final) ? 0 : -ENOMSG;
	}
	mutex_unlock(&migf->producer_lock);
	return ret;
}

static bool gim_mig_io_ready(struct gim_mig_file *migf)
{
	size_t offset;

	if (READ_ONCE(migf->closing) || READ_ONCE(migf->error) ||
	    READ_ONCE(migf->vf_ctx->gdev->dead))
		return true;
	if (gim_mig_available(migf, &offset))
		return true;
	return !migf->is_target && !READ_ONCE(migf->leases.count) &&
		!READ_ONCE(migf->producer_busy) &&
		!READ_ONCE(migf->next_copy_mask) && !atomic64_read(&migf->pending_bytes);
}

static int gim_mig_account(struct gim_mig_file *migf, size_t offset, size_t len)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	size_t cursor = migf->is_target ? READ_ONCE(migf->ring.wptr) :
		READ_ONCE(migf->ring.rptr);
	int ret;

	BUILD_BUG_ON(offsetof(struct gim_mig_msg_header, length) != 8);
	if (WARN_ON_ONCE(offset != cursor || offset >= migf->ring.size ||
			 len > migf->ring.size - offset)) {
		gim_mig_fail(migf, -EIO);
		return -EIO;
	}
	ret = gim_mig_stream_feed(&migf->stream, migf->ring.va_ptr + offset, len,
				 migf->msg.size, migf->msg.size + vf_ctx->fb_size,
				 vf_ctx->gdev->fb_page_size);
	if (ret) {
		gim_mig_fail(migf, ret);
		return ret;
	}
	migf->total_bytes_fd = migf->stream.frame_total;
	migf->left_bytes_fd = migf->stream.frame_remaining;
	if (migf->is_target) {
		/* Drain WC CPU stores before the GPU observes the published span. */
		wmb();
		smp_store_release(&migf->ring.wptr, (offset + len) & migf->ring.buf_mask);
	} else {
		atomic64_sub(len, &migf->pending_bytes);
		smp_store_release(&migf->ring.rptr, (offset + len) & migf->ring.buf_mask);
	}
	wake_up_all(&migf->ring.copy_thread_wq);
	wake_up_all(&migf->io_wq);
	return 0;
}

static int gim_mig_complete_lease(struct gim_mig_file *migf,
		const struct gim_mig_shmem_span *span)
{
	struct gim_mig_lease *entry;
	int ret;

	/* Every committing channel drains its own WC writes, even behind a hole. */
	if (migf->is_target)
		wmb();
	ret = gim_mig_queue_complete(&migf->leases, span);
	if (ret)
		return ret;
	while ((entry = gim_mig_queue_ready(&migf->leases))) {
		ret = gim_mig_account(migf, entry->span.offset, entry->span.length);
		if (ret)
			return ret;
		gim_mig_queue_pop(&migf->leases);
	}
	/* Queue capacity and final EOF can change after the last account wakeup. */
	wake_up_all(&migf->io_wq);
	return 0;
}

static ssize_t gim_mig_stream_io(struct file *filp, char __user *buf,
				 size_t len, loff_t *pos)
{
	struct gim_mig_file *migf = filp->private_data;
	size_t offset, n;
	int ret;
	long waited;

	if (pos)
		return -ESPIPE;
	if (!len)
		return 0;
	for (;;) {
		ret = gim_mig_io_lock(migf);
		if (ret)
			return ret;
		if (migf->mode != GIM_MIG_SHMEM_MODE_STREAM) {
			ret = -EBUSY;
			goto unlock;
		}
		n = min(len, gim_mig_available(migf, &offset));
		if (n) {
			if (migf->is_target)
				ret = copy_from_user(migf->ring.va_ptr + offset, buf, n) ? -EFAULT : 0;
			else {
				dma_rmb();
				ret = copy_to_user(buf, migf->ring.va_ptr + offset, n) ? -EFAULT : 0;
			}
			if (!ret)
				ret = gim_mig_account(migf, offset, n);
			if (!ret) {
				filp->f_pos = gim_mig_stream_complete(&migf->stream) ? 0 :
					migf->stream.frame_total - migf->stream.frame_remaining;
				ret = n;
			}
			goto unlock;
		}
		ret = gim_mig_empty_status(migf);
		gim_mig_io_unlock(migf);
		if (ret != -EAGAIN || (filp->f_flags & O_NONBLOCK))
			return ret;
		waited = wait_event_interruptible_timeout(migf->io_wq,
				gim_mig_io_ready(migf), msecs_to_jiffies(10000));
		if (waited < 0)
			return waited;
		if (!waited)
			return -ETIMEDOUT;
	}
unlock:
	gim_mig_io_unlock(migf);
	return ret;
}

static ssize_t gim_migf_save_read(struct file *filp, char __user *buf,
				 size_t len, loff_t *pos)
{
	return gim_mig_stream_io(filp, buf, len, pos);
}

static ssize_t gim_migf_resume_write(struct file *filp, const char __user *buf,
				    size_t len, loff_t *pos)
{
	return gim_mig_stream_io(filp, (char __user *)buf, len, pos);
}

static long gim_mig_precopy_ioctl(struct gim_mig_file *migf, unsigned long arg)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	struct vfio_precopy_info info;
	uint64_t initial = 0, dirty = 0;
	int ret = -EINVAL;

	if (migf->is_target)
		return -EINVAL;
	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return -EFAULT;
	if (info.argsz != sizeof(info) || info.flags)
		return -EINVAL;
	down_read(&gdev->access);
	mutex_lock(&vf_ctx->mig_state_lock);
	if (READ_ONCE(gdev->dead) || vf_ctx->migf != migf || migf->closing) {
		ret = -ENODEV;
		goto out;
	}
	if (READ_ONCE(migf->error)) {
		ret = READ_ONCE(migf->error);
		goto out;
	}
	if (vf_ctx->curr_state != VFIO_DEVICE_STATE_PRE_COPY &&
	    vf_ctx->curr_state != VFIO_DEVICE_STATE_PRE_COPY_P2P)
		goto out;
	mutex_lock(&migf->producer_lock);
	gim_mig_get_remaining_bytes(migf, &info.initial_bytes, &info.dirty_bytes);
	ret = gim_mig_update_msg_copy_info(migf, &initial, &dirty, false, false);
	info.initial_bytes += initial;
	info.dirty_bytes += dirty;
	if (!ret && migf->next_copy_mask) {
		WRITE_ONCE(migf->ring.state, GIM_MIG_THREAD_RUNNING);
		wake_up_all(&migf->ring.copy_thread_wq);
	}
	mutex_unlock(&migf->producer_lock);
	if (ret)
		gim_mig_fail(migf, ret);
out:
	mutex_unlock(&vf_ctx->mig_state_lock);
	up_read(&gdev->access);
	if (!ret && copy_to_user((void __user *)arg, &info, sizeof(info)))
		ret = -EFAULT;
	return ret;
}

static int gim_mig_copy_arg(void *dst, unsigned long arg, size_t size)
{
	const __u32 *header = dst;

	if (copy_from_user(dst, (void __user *)arg, size))
		return -EFAULT;
	return header[0] == size && !header[1] ? 0 : -EINVAL;
}

static long gim_mig_shared_ioctl(struct gim_mig_file *migf, unsigned int cmd,
				 unsigned long arg)
{
	struct gim_mig_shmem_info info;
	struct gim_mig_shmem_multi_info multi;
	struct gim_mig_shmem_buffer buffer;
	struct gim_mig_shmem_mode mode;
	struct gim_mig_shmem_span span;
	struct file *file;
	size_t offset, n;
	int ret, fd;

	switch (cmd) {
	case GIM_MIG_SHMEM_QUERY:
		ret = gim_mig_copy_arg(&info, arg, sizeof(info));
		if (ret)
			return ret;
		memset(&info, 0, sizeof(info));
		info.argsz = sizeof(info);
		info.version = GIM_MIG_SHMEM_VERSION;
		info.signature = GIM_MIG_SHMEM_SIGNATURE;
		info.flags = migf->is_target ? GIM_MIG_SHMEM_TARGET : GIM_MIG_SHMEM_SOURCE;
		info.features = migf->shared_capable ?
			GIM_MIG_SHMEM_CAP_SHARED | GIM_MIG_SHMEM_CAP_MULTI : 0;
		info.size = migf->ring.size;
		info.max_transfer = min_t(size_t, SZ_1M,
			migf->ring.size - migf->vf_ctx->gdev->fb_page_size);
		info.generation = migf->generation;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	case GIM_MIG_SHMEM_QUERY_MULTI:
		ret = gim_mig_copy_arg(&multi, arg, sizeof(multi));
		if (ret)
			return ret;
		if (multi.generation != migf->generation || multi.reserved)
			return -EINVAL;
		if (!migf->shared_capable)
			return -EOPNOTSUPP;
		multi.max_leases = GIM_MIG_MAX_LEASES;
		return copy_to_user((void __user *)arg, &multi, sizeof(multi)) ? -EFAULT : 0;
	case GIM_MIG_SHMEM_GET_BUFFER:
		ret = gim_mig_copy_arg(&buffer, arg, sizeof(buffer));
		if (ret)
			return ret;
		if (buffer.generation != migf->generation || buffer.reserved)
			return -EINVAL;
		if (!migf->shared_capable)
			return -EOPNOTSUPP;
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0)
			return fd;
		file = gim_mig_buffer_file(migf->buffer);
		if (IS_ERR(file)) {
			put_unused_fd(fd);
			return PTR_ERR(file);
		}
		buffer.fd = fd;
		if (copy_to_user((void __user *)arg, &buffer, sizeof(buffer))) {
			fput(file);
			put_unused_fd(fd);
			return -EFAULT;
		}
		fd_install(fd, file);
		migf->buffer_exported = true;
		return 0;
	case GIM_MIG_SHMEM_SET_MODE:
		ret = gim_mig_copy_arg(&mode, arg, sizeof(mode));
		if (ret)
			return ret;
		if (mode.generation != migf->generation || mode.reserved ||
		    mode.mode > GIM_MIG_SHMEM_MODE_SHARED_MULTI)
			return -EINVAL;
		if (mode.mode == migf->mode)
			return 0;
		if (migf->stream.bytes || migf->leases.count ||
		    migf->mode != GIM_MIG_SHMEM_MODE_STREAM)
			return -EBUSY;
		if (!migf->shared_capable || !migf->buffer_exported)
			return -EOPNOTSUPP;
		gim_mig_queue_init(&migf->leases,
			mode.mode == GIM_MIG_SHMEM_MODE_SHARED_MULTI ? GIM_MIG_MAX_LEASES : 1,
			migf->is_target ? migf->ring.wptr : migf->ring.rptr);
		migf->mode = mode.mode;
		return 0;
	case GIM_MIG_SHMEM_PEEK:
	case GIM_MIG_SHMEM_RESERVE:
	case GIM_MIG_SHMEM_RELEASE:
	case GIM_MIG_SHMEM_COMMIT:
		ret = gim_mig_copy_arg(&span, arg, sizeof(span));
		if (ret)
			return ret;
		if (migf->mode != GIM_MIG_SHMEM_MODE_SHARED &&
		    migf->mode != GIM_MIG_SHMEM_MODE_SHARED_MULTI)
			return -EINVAL;
		if (span.generation != migf->generation)
			return -ESTALE;
		if ((cmd == GIM_MIG_SHMEM_PEEK || cmd == GIM_MIG_SHMEM_RELEASE) ==
		    migf->is_target)
			return -EINVAL;
		if (cmd == GIM_MIG_SHMEM_RELEASE || cmd == GIM_MIG_SHMEM_COMMIT) {
			return gim_mig_complete_lease(migf, &span);
		}
		if (!span.length || span.token || span.offset)
			return -EINVAL;
		if (migf->leases.count == migf->leases.limit)
			return migf->mode == GIM_MIG_SHMEM_MODE_SHARED ? -EBUSY : -EAGAIN;
		n = min_t(uint64_t, span.length, SZ_1M);
		n = min(n, gim_mig_available(migf, &offset));
		if (!n) {
			ret = gim_mig_empty_status(migf);
			if (ret)
				return ret;
			span.flags = GIM_MIG_SHMEM_SPAN_EOF;
			span.token = span.offset = span.length = 0;
			return copy_to_user((void __user *)arg, &span, sizeof(span)) ? -EFAULT : 0;
		}
		if (migf->next_token == U64_MAX)
			return -EOVERFLOW;
		span.token = ++migf->next_token;
		span.offset = offset;
		span.length = n;
		if (!migf->is_target)
			dma_rmb();
		if (copy_to_user((void __user *)arg, &span, sizeof(span)))
			return -EFAULT;
		ret = gim_mig_queue_append(&migf->leases, &span, migf->ring.size);
		if (WARN_ON_ONCE(ret)) {
			gim_mig_fail(migf, -EIO);
			return -EIO;
		}
		return 0;
	default:
		return -ENOTTY;
	}
}

static long gim_migf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gim_mig_file *migf = filp->private_data;
	long ret;

	if (cmd == VFIO_MIG_GET_PRECOPY_INFO)
		return gim_mig_precopy_ioctl(migf, arg);
	ret = gim_mig_io_lock(migf);
	if (ret)
		return ret;
	ret = gim_mig_shared_ioctl(migf, cmd, arg);
	gim_mig_io_unlock(migf);
	return ret;
}

static __poll_t gim_migf_poll(struct file *file, poll_table *wait)
{
	struct gim_mig_file *migf = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &migf->io_wq, wait);
	mutex_lock(&migf->lock);
	if (migf->closing || READ_ONCE(migf->vf_ctx->gdev->dead))
		mask = EPOLLERR | EPOLLHUP;
	else if (READ_ONCE(migf->error))
		mask = EPOLLERR;
	else if (gim_mig_io_ready(migf))
		mask = migf->is_target ? EPOLLOUT | EPOLLWRNORM : EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&migf->lock);
	return mask;
}

static int gim_migf_release_file(struct inode *inode, struct file *filp)
{
	struct gim_mig_file *migf = filp->private_data;
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	enum vfio_device_mig_state state;

	down_read(&gdev->access);
	mutex_lock(&vf_ctx->mig_state_lock);
	if (!READ_ONCE(gdev->dead) && vf_ctx->migf == migf) {
		state = vf_ctx->curr_state;
		gim_mig_do_finish_copy(vf_ctx);
		amdgv_set_vf_migration_state(gdev->pf_data->adev, vf_ctx->vf_idx,
					     AMDGV_MIGRATION_VF_STATE_DEFAULT);
		vf_ctx->vf_sched_state = GIM_MIG_VF_MIGRATION_INVALID;
		if (migf->is_target) {
			if (state != VFIO_DEVICE_STATE_RUNNING) {
				amdgv_stop_vf(gdev->pf_data->adev, vf_ctx->vf_idx);
				vf_ctx->curr_state = VFIO_DEVICE_STATE_DEFAULT_GIM;
			}
		} else if (state == VFIO_DEVICE_STATE_STOP) {
			amdgv_stop_vf(gdev->pf_data->adev, vf_ctx->vf_idx);
		} else {
			if (amdgv_resume_vf(gdev->pf_data->adev, vf_ctx->vf_idx)) {
				vf_ctx->curr_state = VFIO_DEVICE_STATE_ERROR;
			} else {
				vf_ctx->suspended = false;
				vf_ctx->curr_state = VFIO_DEVICE_STATE_RUNNING;
			}
		}
	}
	mutex_unlock(&vf_ctx->mig_state_lock);
	up_read(&gdev->access);
	gim_mig_session_put(migf);
	return 0;
}

static const struct file_operations gim_mig_save_fops = {
	.owner = THIS_MODULE,
	.read = gim_migf_save_read,
	.unlocked_ioctl = gim_migf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.poll = gim_migf_poll,
	.release = gim_migf_release_file,
};

static const struct file_operations gim_mig_resume_fops = {
	.owner = THIS_MODULE,
	.write = gim_migf_resume_write,
	.unlocked_ioctl = gim_migf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.poll = gim_migf_poll,
	.release = gim_migf_release_file,
};

static int gim_mig_get_file(struct gim_mig_file *migf)
{
	kref_get(&migf->ref);
	migf->filp = anon_inode_getfile("gim-migration-data",
			migf->is_target ? &gim_mig_resume_fops : &gim_mig_save_fops,
			migf, migf->is_target ? O_WRONLY : O_RDONLY);
	if (IS_ERR(migf->filp)) {
		int ret = PTR_ERR(migf->filp);

		migf->filp = NULL;
		gim_mig_session_put(migf);
		return ret;
	}
	stream_open(migf->filp->f_inode, migf->filp);
	return 0;
}

static void gim_mig_unregister_buffer(struct gim_mig_device *gdev,
		struct oss_dma_mem_info *handle, struct gim_mig_buffer *buffer)
{
	/* Failure may precede DMA/GART removal. Keep our page reference permanently. */
	if (handle && WARN_ONCE(amdgv_unmap_sysmem(gdev->pf_data->adev, handle),
			       "gim migration: DMA unmap failed; quarantining buffer pages\n"))
		return;
	gim_mig_buffer_put(buffer);
}

static void gim_mig_buffer_fini(struct gim_mig_file *migf)
{
	struct gim_mig_device *gdev = migf->vf_ctx->gdev;

	gim_mig_unregister_buffer(gdev, migf->ring.buf, migf->buffer);
	gim_mig_unregister_buffer(gdev, migf->msg.msg_handle, migf->msg_buffer);
	gim_vfree(migf->shadow_bitmap);
	migf->shadow_bitmap = NULL;
	migf->ring.buf = NULL;
	migf->ring.va_ptr = NULL;
	migf->msg.msg_handle = NULL;
	migf->msg.va_ptr = NULL;
	/* Exported files/VMAs keep the pages; a failed unmap keeps a quarantine reference. */
	migf->buffer = NULL;
	migf->msg_buffer = NULL;
}

static int gim_mig_buffer_init(struct gim_mig_vf_ctx *vf_ctx)
{
	struct gim_mig_file *migf = vf_ctx->migf;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	void *msg_va;
	int ret = -ENOMEM;

	migf->msg.size = GIM_MIG_VF_MSG_BUF_SIZE(vf_ctx->vf_idx);
	if (migf->msg.size > GIM_MIG_RING_BUF_SIZE - GIM_MIG_FB_PAGE_SIZE)
		return -E2BIG;
	migf->msg_buffer = gim_mig_buffer_alloc(migf->msg.size, true);
	if (IS_ERR(migf->msg_buffer)) {
		ret = PTR_ERR(migf->msg_buffer);
		migf->msg_buffer = NULL;
		return ret;
	}
	msg_va = migf->msg_buffer->addr;
	migf->msg.msg_handle = amdgv_map_sysmem(gdev->pf_data->adev,
			migf->msg.size, &msg_va, &migf->msg.msg_gpu_addr);
	if (!migf->msg.msg_handle)
		goto fail;
	migf->msg.va_ptr = msg_va;
	memset(migf->msg.va_ptr, 0, migf->msg.size);
	migf->msg.bitmap = migf->msg.va_ptr + GIM_MIG_BITMAP_OFFSET;
	migf->shadow_bitmap = gim_vzalloc(vf_ctx->fb_bitmap_size);
	if (!migf->shadow_bitmap)
		goto fail;
	migf->buffer = gim_mig_buffer_alloc(GIM_MIG_RING_BUF_SIZE, migf->is_target);
	if (IS_ERR(migf->buffer)) {
		ret = PTR_ERR(migf->buffer);
		migf->buffer = NULL;
		goto fail;
	}
	migf->ring.size = migf->buffer->size;
	migf->ring.buf_mask = migf->ring.size - 1;
	/* Non-NULL VA makes libgv map these pages without taking ownership. */
	migf->ring.va_ptr = migf->buffer->addr;
	migf->ring.buf = amdgv_map_sysmem(gdev->pf_data->adev, migf->ring.size,
			&migf->ring.va_ptr, &migf->ring.gpu_addr);
	if (!migf->ring.buf)
		goto fail;
	migf->shared_capable = gim_iova_mem_cpu_coherent(migf->ring.buf->handle) &&
		gim_iova_mem_cpu_coherent(migf->msg.msg_handle->handle);
	return 0;
fail:
	gim_mig_buffer_fini(migf);
	return ret;
}

static inline void gim_mig_clear_thread_copy_info(struct gim_mig_file *migf)
{
	migf->msg.bit_pos = 0;
	migf->msg.off = 0;
	memset(migf->msg.va_ptr, 0, migf->msg.size);
}

/* copy the data from VF FB to ring buffer on source, or vice versa */
static ssize_t gim_mig_vf_dirty_fb_copy(struct gim_mig_file *migf, uint64_t gpu_addr, size_t len, bool *is_done)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	uint64_t bit_next, bit_cur;
	uint32_t bit_cnt = 0;
	ssize_t copied_size = 0, left_size = len, sz = 0;
	unsigned pg_shift = __ffs(GIM_MIG_FB_PAGE_SIZE);
	uint32_t bits_cnt = left_size >> pg_shift;

	while (left_size > 0) {
		bool abort = false;

		if (kthread_should_stop() || READ_ONCE(migf->closing) || READ_ONCE(gdev->dead))
			return -ECANCELED;
		if (amdgv_migration_query_abort(gdev->pf_data->adev, vf_ctx->vf_idx, &abort) || abort)
			return -EIO;
		bit_cnt = 0;
		bit_cur = find_next_bit((unsigned long *)migf->msg.bitmap, vf_ctx->fb_bitmap_bits, migf->msg.bit_pos);
		if (bit_cur >= vf_ctx->fb_bitmap_bits) {
			*is_done = true;
			return copied_size;
		}

		bit_cnt++;
		bits_cnt--;
		bit_next = bit_cur + 1;
		while (bits_cnt > 0) {
			bit_next = find_next_bit((unsigned long *)migf->msg.bitmap, vf_ctx->fb_bitmap_bits, bit_next);
			if (bit_next >= vf_ctx->fb_bitmap_bits)
				break;

			if (bit_next == (bit_cur + bit_cnt) &&
			    ((bit_cnt + 1) << pg_shift) < left_size) {
				bit_cnt++;
				bit_next++;
				bits_cnt--;
				continue;
			}
			break;
		}

		sz = bit_cnt << pg_shift;
		sz = min_t(ssize_t, left_size, sz);

		if (amdgv_vf_fb_copy(gdev->pf_data->adev, vf_ctx->vf_idx,
				     (bit_cur << pg_shift) + migf->msg.off,
				     sz, gpu_addr + copied_size, migf->is_target, NULL)) {
			gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_IMPORT_FAIL, 0);
			amdgv_migration_set_abort(gdev->pf_data->adev, vf_ctx->vf_idx);
			return -EFAULT;
		}

		bit_cnt = (migf->msg.off + sz) >> pg_shift;
		migf->msg.off = (migf->msg.off + sz) & ((1 << pg_shift) - 1);
		bitmap_clear((unsigned long *)migf->msg.bitmap, bit_cur, bit_cnt);
		migf->msg.bit_pos = bit_cur + bit_cnt;

		left_size -= sz;
		copied_size += sz;

		bit_cur = find_next_bit((unsigned long *)migf->msg.bitmap, vf_ctx->fb_bitmap_bits, migf->msg.bit_pos);
		if (bit_cur >= vf_ctx->fb_bitmap_bits) {
			*is_done = true;
			return copied_size;
		}
	}

	return copied_size;
}

/*copy the data from migf->msg to ring buffer on source, or vice versa*/
static ssize_t gim_mig_msg_copy(struct gim_mig_file *migf, void *ring_vaddr, size_t len)
{
	ssize_t size = min_t(ssize_t, len, migf->msg.size - migf->copied_size_thread);
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;

	if (!migf->is_target && migf->copied_size_thread == 0) {
		if (gim_mig_vf_data_export(migf)) {
			amdgv_migration_set_abort(gdev->pf_data->adev, vf_ctx->vf_idx);
			return -EFAULT;
		}
	}

	if (migf->is_target) {
		memcpy(migf->msg.va_ptr + migf->copied_size_thread, ring_vaddr, size);
	} else {
		dma_rmb();
		memcpy(ring_vaddr, migf->msg.va_ptr + migf->copied_size_thread, size);
	}

	if (migf->is_target && (migf->copied_size_thread + size == migf->msg.size)) {
		/* Manifest imports may read these WC pages through SDMA. */
		wmb();
		if (gim_mig_vf_data_import(migf)) {
			amdgv_migration_set_abort(gdev->pf_data->adev, vf_ctx->vf_idx);
			return -EBUSY;
		}
	}

	return size;
}
/* copy the data from internal to ring buffer on source, or vice versa */
static ssize_t gim_mig_ringbuffer_data_copy(struct gim_mig_file *migf,
			uint32_t ring_offset, size_t len)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_msg_header *hdr = (void *)migf->msg.va_ptr;
	ssize_t copied = 0, n;
	bool done = false;

	if (migf->copied_size_thread < migf->msg.size) {
		n = gim_mig_msg_copy(migf, migf->ring.va_ptr + ring_offset, len);
		if (n < 0)
			return n;
		copied = n;
	}
	if (migf->copied_size_thread + copied >= migf->msg.size) {
		if (copied < len) {
			n = gim_mig_vf_dirty_fb_copy(migf,
				migf->ring.gpu_addr + ring_offset + copied, len - copied, &done);
			if (n < 0)
				return n;
			copied += n;
		} else {
			done = find_next_bit((unsigned long *)migf->msg.bitmap,
				vf_ctx->fb_bitmap_bits, migf->msg.bit_pos) >= vf_ctx->fb_bitmap_bits;
		}
	}
	migf->copied_size_thread += copied;
	if (done) {
		if (migf->copied_size_thread != hdr->length)
			return -EINVAL;
		migf->copied_size_thread = 0;
		gim_mig_clear_thread_copy_info(migf);
		if (!migf->is_target && !migf->next_copy_mask)
			WRITE_ONCE(migf->ring.state, GIM_MIG_THREAD_PAUSED);
	}
	return copied;
}

static bool gim_mig_thread_check_ringbuffer_space(struct gim_mig_file *migf,
					size_t *available_space, size_t *wptr)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	size_t _rptr, _wptr;

	if (migf->is_target) {
		_wptr = smp_load_acquire(&migf->ring.rptr);
		_rptr = smp_load_acquire(&migf->ring.wptr);
		*available_space = (_rptr + migf->ring.size - _wptr) & migf->ring.buf_mask;
	} else {
		_rptr = smp_load_acquire(&migf->ring.rptr);
		_wptr = smp_load_acquire(&migf->ring.wptr);
		*available_space = (migf->ring.size + _rptr - _wptr
				- GIM_MIG_FB_PAGE_SIZE) & migf->ring.buf_mask;
	}

	*wptr = _wptr;

	return *available_space >= GIM_MIG_FB_PAGE_SIZE;
}

static ssize_t gim_mig_thread_ringbuffer_data_copy(struct gim_mig_file *migf,
					size_t available_space, size_t wptr)
{
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	size_t wrapped_space = 0;

	wrapped_space = available_space + wptr > migf->ring.size ?
				available_space + wptr - migf->ring.size : 0;
	available_space = available_space - wrapped_space;

	/* Only process the available_space, because the copied_size(returned by
	 * gim_mig_ringbuffer_data_copy) may be less than available_space, the data
	 * at available_space - copied_size will be missed if we process the wrapped
	 * space directly.
	 *
	 * The wrapped space will be processed in next call.
	 */
	if (available_space > 0)
		return gim_mig_ringbuffer_data_copy(migf, wptr, rounddown(available_space, GIM_MIG_FB_PAGE_SIZE));

	return 0;
}

/* A periodic abort check also catches a reset while the ring is idle. */
static int gim_mig_data_copy_thread(void *context)
{
	struct gim_mig_file *migf = context;
	struct gim_mig_vf_ctx *vf_ctx = migf->vf_ctx;
	struct gim_mig_device *gdev = vf_ctx->gdev;
	size_t offset = 0, available = 0;
	size_t *cursor = migf->is_target ? &migf->ring.rptr : &migf->ring.wptr;
	ssize_t copied;
	bool abort;

	sched_set_fifo_low(current);
	while (!kthread_should_stop()) {
		wait_event_interruptible_timeout(migf->ring.copy_thread_wq,
			kthread_should_stop() || READ_ONCE(migf->closing) ||
			READ_ONCE(gdev->dead) ||
			(!READ_ONCE(migf->error) &&
			 READ_ONCE(migf->ring.state) == GIM_MIG_THREAD_RUNNING &&
			 gim_mig_thread_check_ringbuffer_space(migf, &available, &offset)),
			msecs_to_jiffies(100));
		if (kthread_should_stop() || READ_ONCE(migf->closing) || READ_ONCE(gdev->dead))
			break;
		down_read(&gdev->access);
		if (READ_ONCE(gdev->dead) || READ_ONCE(migf->closing)) {
			up_read(&gdev->access);
			break;
		}
		abort = false;
		if (amdgv_migration_query_abort(gdev->pf_data->adev, vf_ctx->vf_idx, &abort) || abort)
			gim_mig_fail(migf, -EIO);
		if (READ_ONCE(migf->error))
			goto unlock_device;
		mutex_lock(&migf->producer_lock);
		if (READ_ONCE(migf->closing) || READ_ONCE(migf->error) ||
		    READ_ONCE(migf->ring.state) != GIM_MIG_THREAD_RUNNING ||
		    !gim_mig_thread_check_ringbuffer_space(migf, &available, &offset))
			goto unlock_producer;
		if (!migf->is_target && !migf->next_copy_mask && !migf->copied_size_thread) {
			WRITE_ONCE(migf->ring.state, GIM_MIG_THREAD_PAUSED);
			goto unlock_producer;
		}
		WRITE_ONCE(migf->producer_busy, true);
		copied = gim_mig_thread_ringbuffer_data_copy(migf, available, offset);
		if (copied < 0) {
			gim_mig_fail(migf, copied);
			amdgv_migration_set_abort(gdev->pf_data->adev, vf_ctx->vf_idx);
		} else if (copied) {
			/* Source includes SDMA completion; destination includes the final GPU read. */
			if (migf->is_target)
				dma_mb();
			else {
				dma_rmb();
				wmb();
			}
			smp_store_release(cursor, (offset + copied) & migf->ring.buf_mask);
		}
		WRITE_ONCE(migf->producer_busy, false);
		wake_up_all(&migf->io_wq);
unlock_producer:
		mutex_unlock(&migf->producer_lock);
unlock_device:
		up_read(&gdev->access);
	}
	wake_up_all(&migf->io_wq);
	return 0;
}

static int gim_mig_setup_copy(struct gim_mig_vf_ctx *vf_ctx, bool is_target, bool final)
{
	struct gim_mig_file *migf;
	int ret;

	if (vf_ctx->migf)
		return -EBUSY;
	migf = kzalloc(sizeof(*migf), GFP_KERNEL);
	if (!migf)
		return -ENOMEM;
	kref_init(&migf->ref); /* Active VF owner; the data file adds a separate reference. */
	kref_get(&vf_ctx->gdev->ref);
	migf->vf_ctx = vf_ctx;
	mutex_init(&migf->lock);
	mutex_init(&migf->producer_lock);
	mutex_init(&migf->shadow_lock);
	init_waitqueue_head(&migf->io_wq);
	init_waitqueue_head(&migf->ring.copy_thread_wq);
	atomic64_set(&migf->pending_bytes, 0);
	gim_mig_queue_init(&migf->leases, 1, 0);
	migf->generation = atomic64_inc_return(&gim_mig_generation);
	migf->is_target = is_target;
	migf->save_final = final;
	vf_ctx->migf = migf;
	ret = gim_mig_buffer_init(vf_ctx);
	if (ret)
		goto fail;
	migf->enabled = true;
	if (!is_target) {
		ret = gim_mig_update_msg_copy_info(migf, NULL, NULL, final, true);
		if (ret)
			goto fail;
	}
	migf->ring.state = is_target || migf->next_copy_mask ?
		GIM_MIG_THREAD_RUNNING : GIM_MIG_THREAD_PAUSED;
	migf->ring.thread = kthread_run(gim_mig_data_copy_thread, migf, "gim-mig-%d", vf_ctx->vf_idx);
	if (IS_ERR(migf->ring.thread)) {
		ret = PTR_ERR(migf->ring.thread);
		migf->ring.thread = NULL;
		goto fail;
	}
	ret = gim_mig_get_file(migf);
	if (ret)
		goto fail;
	return 0;
fail:
	gim_mig_do_finish_copy(vf_ctx);
	return ret;
}

/* Caller holds the VF state lock and a hardware read gate. Never join under a session lock. */
static void gim_mig_do_finish_copy(struct gim_mig_vf_ctx *vf_ctx)
{
	struct gim_mig_file *migf = vf_ctx->migf;

	if (!migf)
		return;
	mutex_lock(&migf->lock);
	WRITE_ONCE(migf->closing, true);
	WRITE_ONCE(migf->enabled, false);
	gim_mig_queue_init(&migf->leases, 1, 0);
	mutex_unlock(&migf->lock);
	wake_up_all(&migf->io_wq);
	wake_up_all(&migf->ring.copy_thread_wq);
	if (migf->ring.thread) {
		kthread_stop(migf->ring.thread);
		migf->ring.thread = NULL;
	}
	/* The worker has completed every GPU access before the GART/DMA mappings disappear. */
	gim_mig_buffer_fini(migf);
	vf_ctx->migf = NULL;
	gim_mig_session_put(migf);
}

static void gim_mig_finish_copy(struct gim_mig_vf_ctx *vf_ctx)
{
	gim_mig_do_finish_copy(vf_ctx);
	amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
				     AMDGV_MIGRATION_VF_STATE_DEFAULT);
	vf_ctx->vf_sched_state = GIM_MIG_VF_MIGRATION_INVALID;
	vf_ctx->target_resume_pending = false;
}

static int gim_mig_stop_copy_device(struct gim_mig_vf_ctx *vf_ctx, enum vfio_device_mig_state state)
{
	struct gim_mig_file *migf = vf_ctx->migf;
	int ret;

	if (!migf || migf->is_target || READ_ONCE(migf->error))
		return -EINVAL;
	mutex_lock(&migf->producer_lock);
	ret = gim_mig_update_msg_copy_info(migf, NULL, NULL, true, true);
	if (!ret) {
		WRITE_ONCE(migf->save_final, true);
		WRITE_ONCE(migf->ring.state, GIM_MIG_THREAD_RUNNING);
	} else {
		gim_mig_fail(migf, ret);
	}
	mutex_unlock(&migf->producer_lock);
	wake_up_all(&migf->ring.copy_thread_wq);
	wake_up_all(&migf->io_wq);
	return ret;
}

static int gim_mig_load_state(struct gim_mig_vf_ctx *vf_ctx)
{
	struct gim_mig_file *migf = vf_ctx->migf;
	long waited;
	int ret = 0;

	if (!migf || !migf->is_target)
		return -EINVAL;
	mutex_lock(&migf->lock);
	if (migf->leases.count || !gim_mig_stream_complete(&migf->stream))
		ret = -EINVAL;
	else
		migf->input_done = true;
	mutex_unlock(&migf->lock);
	if (ret)
		return ret;
	waited = wait_event_interruptible_timeout(migf->io_wq,
		READ_ONCE(migf->error) || READ_ONCE(vf_ctx->gdev->dead) ||
		(is_ring_empty(migf) && !READ_ONCE(migf->producer_busy)), msecs_to_jiffies(10000));
	if (waited < 0)
		return waited;
	if (!waited)
		return -ETIMEDOUT;
	if (READ_ONCE(vf_ctx->gdev->dead))
		return -ENODEV;
	if (READ_ONCE(migf->error))
		return READ_ONCE(migf->error);
	mutex_lock(&migf->producer_lock);
	if (migf->copied_size_thread ||
	    (migf->stream.bytes &&
	     (migf->copied_mask & (GIM_MIG_COPY_MASK_CTX |
		GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA | GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA)) !=
	     (GIM_MIG_COPY_MASK_CTX | GIM_MIG_COPY_MASK_VF_HW_STATIC_DATA |
		GIM_MIG_COPY_MASK_VF_HW_DYNAMIC_DATA)))
		ret = -EINVAL;
	mutex_unlock(&migf->producer_lock);
	return ret;
}

static int gim_mig_stop_device(struct gim_mig_vf_ctx *vf_ctx)
{
	int ret = amdgv_suspend_vf(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx);

	if (!ret)
		vf_ctx->suspended = true;
	return ret;
}

static int gim_mig_run_device(struct gim_mig_vf_ctx *vf_ctx)
{
	int ret = amdgv_resume_vf(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx);

	if (ret)
		return ret;
	vf_ctx->suspended = false;
	/* libgv finalizes target import (rb_decouple and END_INIT) during RESUME_VF. */
	if (vf_ctx->target_resume_pending) {
		amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
					     AMDGV_MIGRATION_VF_STATE_DEFAULT);
		vf_ctx->target_resume_pending = false;
		vf_ctx->vf_sched_state = GIM_MIG_VF_MIGRATION_INVALID;
	}
	return 0;
}

/* RUNNING --> STOP/PRE_COPY/RUNNING_P2P */
static struct file *gim_mig_handle_state_running(struct gim_mig_vf_ctx *vf_ctx,
						enum vfio_device_mig_state new_state)
{
	int ret;

	if (new_state == VFIO_DEVICE_STATE_STOP) {
		ret = gim_mig_stop_device(vf_ctx);
		if (ret)
			return ERR_PTR(ret);
		return 0;
	} else if (new_state == VFIO_DEVICE_STATE_PRE_COPY) {
		ret = amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
						   AMDGV_MIGRATION_VF_STATE_PRE_COPY);
		if (ret < 0)
			return ERR_PTR(ret);

		ret = gim_mig_setup_copy(vf_ctx, false, false);
		if (ret)
			return ERR_PTR(ret);

		return vf_ctx->migf->filp;
	} else if (new_state == VFIO_DEVICE_STATE_RUNNING_P2P) {
		return 0;
	}
	return ERR_PTR(-EINVAL);
}

/* PRE_COPY --> RUNNING/STOP_COPY/PRE_COPY_P2P */
static struct file *gim_mig_handle_state_pre_copy(struct gim_mig_vf_ctx *vf_ctx,
						 enum vfio_device_mig_state new_state)
{
	int ret;

	if (new_state == VFIO_DEVICE_STATE_RUNNING) {
		gim_mig_finish_copy(vf_ctx);
		if (vf_ctx->suspended) {
			ret = gim_mig_run_device(vf_ctx);
			if (ret)
				return ERR_PTR(ret);
		}
		return 0;
	} else if (new_state == VFIO_DEVICE_STATE_STOP_COPY) {
		ret = amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
						   AMDGV_MIGRATION_VF_STATE_STOP_COPY);
		if (ret < 0)
			return ERR_PTR(ret);

		ret = gim_mig_stop_device(vf_ctx);
		if (ret)
			return ERR_PTR(-EBUSY);
		ret = gim_mig_stop_copy_device(vf_ctx, new_state);
		if (ret)
			return ERR_PTR(-EBUSY);
		return 0;
	} else if (new_state == VFIO_DEVICE_STATE_PRE_COPY_P2P) {
		return 0;
	}
	return ERR_PTR(-EINVAL);
}

/* STOP_COPY --> STOP */
static struct file *gim_mig_handle_state_stop_copy(struct gim_mig_vf_ctx *vf_ctx,
						  enum vfio_device_mig_state new_state)
{
	if (new_state == VFIO_DEVICE_STATE_STOP) {
		gim_mig_finish_copy(vf_ctx);
		return 0;
	} else
		return ERR_PTR(-EINVAL);
}

/* STOP --> RESUMING/STOP_COPY/RUNNING/RUNNING_P2P */
static struct file *gim_mig_handle_state_stop(struct gim_mig_vf_ctx *vf_ctx,
					     enum vfio_device_mig_state new_state)
{
	int ret;
	if (new_state == VFIO_DEVICE_STATE_RESUMING) {
		if (vf_ctx->target_resume_pending)
			gim_mig_finish_copy(vf_ctx);
		ret = gim_mig_setup_copy(vf_ctx, true, false);
		if (ret)
			return ERR_PTR(ret);

		return vf_ctx->migf->filp;
	} else if (new_state == VFIO_DEVICE_STATE_STOP_COPY) {
		if (vf_ctx->target_resume_pending)
			return ERR_PTR(-EBUSY);
		ret = amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
						   AMDGV_MIGRATION_VF_STATE_STOP_COPY);
		if (ret < 0)
			return ERR_PTR(ret);

		ret = gim_mig_setup_copy(vf_ctx, false, true);
		if (ret)
			return ERR_PTR(ret);
		return vf_ctx->migf->filp;
	} else if (new_state == VFIO_DEVICE_STATE_RUNNING ||
		   new_state == VFIO_DEVICE_STATE_RUNNING_P2P) {
		ret = gim_mig_run_device(vf_ctx);
		if (ret)
			return ERR_PTR(-EBUSY);
		return 0;
	}
	return ERR_PTR(-EINVAL);
}

/* RESUMING --> STOP */
static struct file *gim_mig_handle_state_resuming(struct gim_mig_vf_ctx *vf_ctx,
						 enum vfio_device_mig_state new_state)
{
	int ret;

	if (new_state == VFIO_DEVICE_STATE_STOP) {
		ret = gim_mig_load_state(vf_ctx);
		if (ret)
			return ERR_PTR(-EINVAL);

		gim_mig_do_finish_copy(vf_ctx);
		vf_ctx->target_resume_pending = true;
		return 0;
	} else
		return ERR_PTR(-EINVAL);
}

/* PRE_COPY_P2P --> STOP_COPY/PRE_COPY */
static struct file *gim_mig_handle_state_pre_copy_p2p(struct gim_mig_vf_ctx *vf_ctx,
						     enum vfio_device_mig_state new_state)
{
	int ret;
	if (new_state == VFIO_DEVICE_STATE_STOP_COPY) {
		ret = amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
						   AMDGV_MIGRATION_VF_STATE_STOP_COPY);
		if (ret < 0)
			return ERR_PTR(ret);

		ret = gim_mig_stop_device(vf_ctx);
		if (ret)
			return ERR_PTR(-EBUSY);
		ret = gim_mig_stop_copy_device(vf_ctx, new_state);
		if (ret)
			return ERR_PTR(-EBUSY);
		return 0;
	} else if (new_state == VFIO_DEVICE_STATE_PRE_COPY) {
		return 0;
	} else if (new_state == VFIO_DEVICE_STATE_RUNNING_P2P) {
		gim_mig_finish_copy(vf_ctx);
		if (vf_ctx->suspended) {
			ret = gim_mig_run_device(vf_ctx);
			if (ret)
				return ERR_PTR(ret);
		}
		return 0;
	}

	return ERR_PTR(-EINVAL);
}

/* RUNNING_P2P --> STOP/RUNNING */
static struct file *gim_mig_handle_state_running_p2p(struct gim_mig_vf_ctx *vf_ctx,
						    enum vfio_device_mig_state new_state)
{
	int ret;
	if (new_state == VFIO_DEVICE_STATE_STOP) {
		ret = gim_mig_stop_device(vf_ctx);
		if (ret)
			return ERR_PTR(ret);
		return 0;
	} else if (new_state == VFIO_DEVICE_STATE_RUNNING) {
		return 0;
	}

	return ERR_PTR(-EINVAL);
}

static struct file *gim_mig_set_device_state(struct gim_mig_vf_ctx *vf_ctx,
					 enum vfio_device_mig_state new_state)
{
	/* This FSM supports PRE_COPY, not support P2P */
	switch (vf_ctx->curr_state) {
	case VFIO_DEVICE_STATE_RUNNING:
		return gim_mig_handle_state_running(vf_ctx, new_state);
	case VFIO_DEVICE_STATE_PRE_COPY:
		return gim_mig_handle_state_pre_copy(vf_ctx, new_state);
	case VFIO_DEVICE_STATE_STOP_COPY:
		return gim_mig_handle_state_stop_copy(vf_ctx, new_state);
	case VFIO_DEVICE_STATE_STOP:
		return gim_mig_handle_state_stop(vf_ctx, new_state);
	case VFIO_DEVICE_STATE_RESUMING:
		return gim_mig_handle_state_resuming(vf_ctx, new_state);
	case VFIO_DEVICE_STATE_PRE_COPY_P2P:
		return gim_mig_handle_state_pre_copy_p2p(vf_ctx, new_state);
	case VFIO_DEVICE_STATE_RUNNING_P2P:
		return gim_mig_handle_state_running_p2p(vf_ctx, new_state);
	default:
		return ERR_PTR(-EINVAL);
	}
	return NULL;
}

static const char *vfio_mig_state_name(enum vfio_device_mig_state state)
{
	switch (state) {
	case VFIO_DEVICE_STATE_ERROR:
		return "ERROR";
	case VFIO_DEVICE_STATE_STOP:
		return "STOP";
	case VFIO_DEVICE_STATE_RUNNING:
		return "RUNNING";
	case VFIO_DEVICE_STATE_STOP_COPY:
		return "STOP_COPY";
	case VFIO_DEVICE_STATE_RESUMING:
		return "RESUMING";
	case VFIO_DEVICE_STATE_RUNNING_P2P:
		return "RUNNING_P2P";
	case VFIO_DEVICE_STATE_PRE_COPY:
		return "PRE_COPY";
	case VFIO_DEVICE_STATE_PRE_COPY_P2P:
		return "PRE_COPY_P2P";
	case VFIO_DEVICE_STATE_DEFAULT_GIM:
		return "GIM_DEFAULT";
	default:
		return "UNKNOWN";
	}
}

static struct file *gim_mig_set_state(struct vfio_device *vdev,
				   enum vfio_device_mig_state new_state)
{
	struct gim_mig_vf_ctx *vf_ctx = gim_mig_context_get(vdev->dev);
	enum vfio_device_mig_state next_state;
	struct file *file = NULL;
	int ret;

	if (!vf_ctx)
		return ERR_PTR(-ENODEV);
	mutex_lock(&vf_ctx->mig_state_lock);
	if (READ_ONCE(vf_ctx->gdev->dead)) {
		file = ERR_PTR(-ENODEV);
		goto out;
	}
	if (vf_ctx->resetting || READ_ONCE(gim_mig_hot_reset)) {
		file = ERR_PTR(-EBUSY);
		goto out;
	}
	if (vf_ctx->curr_state == VFIO_DEVICE_STATE_DEFAULT_GIM &&
	    new_state == VFIO_DEVICE_STATE_RUNNING) {
		vf_ctx->curr_state = VFIO_DEVICE_STATE_RUNNING;
		goto out;
	}
	while (vf_ctx->curr_state != new_state) {
		ret = vfio_mig_get_next_state(vdev, vf_ctx->curr_state, new_state, &next_state);
		if (ret) {
			file = ERR_PTR(ret);
			break;
		}
		gim_info("migration state %s -> %s\n",
			 vfio_mig_state_name(vf_ctx->curr_state), vfio_mig_state_name(next_state));
		file = gim_mig_set_device_state(vf_ctx, next_state);
		if (IS_ERR(file))
			break;
		vf_ctx->curr_state = next_state;
		if (file)
			break; /* VFIO returns a data file only at the requested data state. */
	}
	if (IS_ERR(file)) {
		if (vf_ctx->migf) {
			gim_mig_fail(vf_ctx->migf, PTR_ERR(file));
			amdgv_migration_set_abort(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx);
		} else if (!vf_ctx->target_resume_pending) {
			/* Allocation/setup failures have no exported session; restore retryable libgv state. */
			amdgv_set_vf_migration_state(vf_ctx->gdev->pf_data->adev, vf_ctx->vf_idx,
						     AMDGV_MIGRATION_VF_STATE_DEFAULT);
			vf_ctx->vf_sched_state = GIM_MIG_VF_MIGRATION_INVALID;
		}
	}
out:
	mutex_unlock(&vf_ctx->mig_state_lock);
	gim_mig_context_put(vf_ctx);
	return file;
}

static int gim_mig_get_state(struct vfio_device *vdev, enum vfio_device_mig_state *state)
{
	struct gim_mig_vf_ctx *vf_ctx = gim_mig_context_get(vdev->dev);
	int ret = 0;

	if (!vf_ctx)
		return -ENODEV;
	mutex_lock(&vf_ctx->mig_state_lock);
	if (READ_ONCE(vf_ctx->gdev->dead))
		ret = -ENODEV;
	else
		*state = vf_ctx->curr_state;
	mutex_unlock(&vf_ctx->mig_state_lock);
	gim_mig_context_put(vf_ctx);
	return ret;
}

static int gim_mig_get_state_size(struct vfio_device *vdev, unsigned long *stop_copy_length)
{
	struct gim_mig_vf_ctx *vf_ctx = gim_mig_context_get(vdev->dev);
	struct gim_mig_file *migf;
	uint64_t dirty = 0;
	int ret = 0;

	if (!vf_ctx)
		return -ENODEV;
	mutex_lock(&vf_ctx->mig_state_lock);
	if (READ_ONCE(vf_ctx->gdev->dead)) {
		ret = -ENODEV;
		goto out;
	}
	if (vf_ctx->resetting || READ_ONCE(gim_mig_hot_reset)) {
		ret = -EBUSY;
		goto out;
	}
	migf = vf_ctx->migf;
	if (!migf) {
		*stop_copy_length = vf_ctx->fb_size;
		goto out;
	}
	if (READ_ONCE(migf->error)) {
		ret = READ_ONCE(migf->error);
		goto out;
	}
	mutex_lock(&migf->producer_lock);
	ret = gim_mig_validate_vf_sched_state(vf_ctx);
	if (ret > 0)
		ret = gim_mig_update_shadow_dirtybit(migf, &dirty);
	*stop_copy_length = atomic64_read(&migf->pending_bytes) + dirty + migf->msg.size;
	mutex_unlock(&migf->producer_lock);
	if (ret < 0)
		gim_mig_fail(migf, ret);
out:
	mutex_unlock(&vf_ctx->mig_state_lock);
	gim_mig_context_put(vf_ctx);
	return ret;
}

static const struct vfio_migration_ops gim_mig_ops = {
	.migration_get_state = gim_mig_get_state,
	.migration_set_state = gim_mig_set_state,
	.migration_get_data_size = gim_mig_get_state_size,
};

static int gim_mig_get_vf_info(struct gim_mig_device *gdev, int vf_idx)
{
	struct gim_mig_vf_ctx *vf_ctx = &gdev->vf_ctx[vf_idx];

	if (amdgv_get_migration_data_size(gdev->pf_data->adev, vf_idx, &vf_ctx->fb_size,
		AMDGV_MIGRATION_CONTENT_VF_FB_DATA)) {
		gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_GET_MIG_INFO_FAIL, 0);
		return -EINVAL;
	}

	vf_ctx->fb_bitmap_bits = GIM_MIG_VF_FB_BITMAP_BITS(vf_idx);
	vf_ctx->fb_bitmap_size = GIM_MIG_VF_FB_BITMAP_SIZE(vf_idx);
	vf_ctx->vf_idx = vf_idx;
	vf_ctx->gdev = gdev;
	vf_ctx->inited = true;

	return 0;
}

static int gim_mig_update_mig_ctx(struct gim_mig_device *gdev, int vf_idx)
{
	struct amdgv_migration_ctx *ctx = &gdev->vf_ctx[vf_idx].ctx;

	if (amdgv_get_migration_ctx(gdev->pf_data->adev, vf_idx, ctx)) {
		gim_put_error(AMDGV_LOG_DRIVER_MIGRATION_GET_MIG_INFO_FAIL, 0);
		return -EINVAL;
	}

	/* Currently, for xgmi_state
	 * true: XGMI sharing is enabled, indicating that multiple GPUs are assigned to a
	 * single VM, and these GPUs support XGMI sharing. P2P flag is needed by QEMU.
	 *
	 * false: XGMI sharing is disabled, indicating that VM is assigned either a single
	 * GPU or single VF without XGMI sharing enabled. P2P flag is not needed.
	 */
	if (ctx->gpu.xgmi_state)
		gdev->vf_ctx[vf_idx].mig_flags = VFIO_MIGRATION_STOP_COPY | VFIO_MIGRATION_PRE_COPY |
				  VFIO_MIGRATION_P2P;
	else
		gdev->vf_ctx[vf_idx].mig_flags = VFIO_MIGRATION_STOP_COPY | VFIO_MIGRATION_PRE_COPY;

	return 0;
}

int gim_mig_init(struct pci_dev *pdev)
{
	struct gim_dev_data *pf_data = pci_get_drvdata(pdev);
	struct gim_mig_device *gdev;
	int i, ret = -EINVAL;

	if (IS_ERR_OR_NULL(pf_data))
		return -ENODEV;
	gdev = kzalloc(sizeof(*gdev), GFP_KERNEL);
	if (!gdev)
		return -ENOMEM;
	kref_init(&gdev->ref);
	init_rwsem(&gdev->access);
	INIT_LIST_HEAD(&gdev->node);
	gdev->pdev = pci_dev_get(pdev);
	gdev->pf_data = pf_data;
	for (i = 0; i < AMDGV_MAX_VF_NUM; i++) {
		struct gim_mig_vf_ctx *vf_ctx = &gdev->vf_ctx[i];

		mutex_init(&vf_ctx->mig_state_lock);
		vf_ctx->curr_state = VFIO_DEVICE_STATE_DEFAULT_GIM;
		vf_ctx->vf_sched_state = GIM_MIG_VF_MIGRATION_INVALID;
		vf_ctx->gdev = gdev;
		vf_ctx->vf_idx = i;
	}
	if (amdgv_migration_get_dirty_page_size(pf_data->adev, &gdev->fb_page_size) ||
	    !is_power_of_2(gdev->fb_page_size) || gdev->fb_page_size < PAGE_SIZE ||
	    gdev->fb_page_size > GIM_MIG_RING_BUF_SIZE / 2)
		goto fail;
	if (amdgv_get_migration_data_size(pf_data->adev, 0,
			&gdev->fw_s_size, AMDGV_MIGRATION_CONTENT_VF_HW_STATIC_DATA) ||
	    amdgv_get_migration_data_size(pf_data->adev, 0,
			&gdev->fw_d_size, AMDGV_MIGRATION_CONTENT_VF_HW_DYNAMIC_DATA))
		goto fail;
	mutex_lock(&gim_mig_devices_lock);
	pf_data->pf_mig_dev = gdev;
	list_add_tail(&gdev->node, &gim_mig_devices);
	mutex_unlock(&gim_mig_devices_lock);
	return 0;
fail:
	gim_mig_device_put(gdev);
	return ret;
}

void gim_mig_fini(struct pci_dev *pdev)
{
	struct gim_dev_data *pf_data = pci_get_drvdata(pdev);
	struct gim_mig_device *gdev;
	int i;

	if (!pf_data)
		return;
	mutex_lock(&gim_mig_devices_lock);
	gdev = pf_data->pf_mig_dev;
	if (!gdev) {
		mutex_unlock(&gim_mig_devices_lock);
		return;
	}
	WRITE_ONCE(gdev->dead, true);
	list_del_init(&gdev->node);
	pf_data->pf_mig_dev = NULL;
	mutex_unlock(&gim_mig_devices_lock);
	/* Stop workers before taking the write gate: they may be waiting for a read gate. */
	down_read(&gdev->access);
	for (i = 0; i < AMDGV_MAX_VF_NUM; i++) {
		struct gim_mig_vf_ctx *vf_ctx = &gdev->vf_ctx[i];

		mutex_lock(&vf_ctx->mig_state_lock);
		gim_mig_do_finish_copy(vf_ctx);
		mutex_unlock(&vf_ctx->mig_state_lock);
	}
	up_read(&gdev->access);
	down_write(&gdev->access);
	gdev->pf_data = NULL;
	up_write(&gdev->access);
	gim_mig_device_put(gdev);
}

/* Explicit VF reset/close revokes control and waits for in-flight device accesses. */
void gim_mig_revoke(struct device *dev)
{
	struct gim_mig_vf_ctx *vf_ctx = gim_mig_context_get(dev);

	if (!vf_ctx)
		return;
	mutex_lock(&vf_ctx->mig_state_lock);
	if (!READ_ONCE(vf_ctx->gdev->dead)) {
		gim_mig_finish_copy(vf_ctx);
		vf_ctx->curr_state = VFIO_DEVICE_STATE_RUNNING;
		vf_ctx->suspended = false;
	}
	mutex_unlock(&vf_ctx->mig_state_lock);
	gim_mig_context_put(vf_ctx);
}
EXPORT_SYMBOL_GPL(gim_mig_revoke);

struct gim_mig_reset_guard {
	struct gim_mig_vf_ctx *vf_ctx;
	bool hot;
};

/* HOT_RESET can cross PF boundaries. Refuse it while any GIM migration is active. */
void *gim_mig_reset_begin(struct device *dev, bool hot)
{
	struct gim_mig_reset_guard *guard;
	struct gim_mig_vf_ctx *vf_ctx;
	struct gim_mig_device *gdev;
	int i, ret = 0;

	guard = kzalloc(sizeof(*guard), GFP_KERNEL);
	if (!guard)
		return ERR_PTR(-ENOMEM);
	guard->hot = hot;
	if (hot) {
		mutex_lock(&gim_mig_devices_lock);
		if (gim_mig_hot_reset) {
			ret = -EBUSY;
			goto unlock_registry;
		}
		WRITE_ONCE(gim_mig_hot_reset, true);
		list_for_each_entry(gdev, &gim_mig_devices, node) {
			for (i = 0; i < AMDGV_MAX_VF_NUM; i++) {
				vf_ctx = &gdev->vf_ctx[i];
				mutex_lock(&vf_ctx->mig_state_lock);
				if (vf_ctx->migf || vf_ctx->resetting ||
				    (vf_ctx->curr_state != VFIO_DEVICE_STATE_RUNNING &&
				     vf_ctx->curr_state != VFIO_DEVICE_STATE_DEFAULT_GIM))
					ret = -EBUSY;
				mutex_unlock(&vf_ctx->mig_state_lock);
				if (ret)
					goto undo_hot;
			}
		}
		goto unlock_registry;
undo_hot:
		WRITE_ONCE(gim_mig_hot_reset, false);
unlock_registry:
		mutex_unlock(&gim_mig_devices_lock);
		if (ret) {
			kfree(guard);
			return ERR_PTR(ret);
		}
		return guard;
	}
	vf_ctx = gim_mig_context_get(dev);
	if (!vf_ctx) {
		kfree(guard);
		return NULL;
	}
	mutex_lock(&vf_ctx->mig_state_lock);
	if (READ_ONCE(vf_ctx->gdev->dead))
		ret = -ENODEV;
	else if (vf_ctx->resetting || READ_ONCE(gim_mig_hot_reset))
		ret = -EBUSY;
	else {
		vf_ctx->resetting = true;
		gim_mig_finish_copy(vf_ctx);
		guard->vf_ctx = vf_ctx;
	}
	mutex_unlock(&vf_ctx->mig_state_lock);
	/* Retain the gdev reference until reset_end, but do not hold its read gate across core. */
	up_read(&vf_ctx->gdev->access);
	if (ret) {
		gim_mig_device_put(vf_ctx->gdev);
		kfree(guard);
		return ERR_PTR(ret);
	}
	return guard;
}
EXPORT_SYMBOL_GPL(gim_mig_reset_begin);

void gim_mig_reset_end(void *data, bool success)
{
	struct gim_mig_reset_guard *guard = data;
	struct gim_mig_vf_ctx *vf_ctx;

	if (!guard)
		return;
	if (guard->hot) {
		mutex_lock(&gim_mig_devices_lock);
		WRITE_ONCE(gim_mig_hot_reset, false);
		mutex_unlock(&gim_mig_devices_lock);
	} else {
		vf_ctx = guard->vf_ctx;
		mutex_lock(&vf_ctx->mig_state_lock);
		vf_ctx->curr_state = success ? VFIO_DEVICE_STATE_RUNNING : VFIO_DEVICE_STATE_ERROR;
		if (success)
			vf_ctx->suspended = false;
		vf_ctx->resetting = false;
		mutex_unlock(&vf_ctx->mig_state_lock);
		gim_mig_device_put(vf_ctx->gdev);
	}
	kfree(guard);
}
EXPORT_SYMBOL_GPL(gim_mig_reset_end);

int gim_get_mig_info(struct device *dev, struct gim_mig_info *mig_info)
{
	struct gim_mig_vf_ctx *vf_ctx;
	struct gim_mig_device *gdev;
	int ret = -ENODEV;

	if (!mig_info)
		return -EINVAL;
	vf_ctx = gim_mig_context_get(dev);
	if (!vf_ctx)
		return -ENODEV;
	gdev = vf_ctx->gdev;
	mutex_lock(&vf_ctx->mig_state_lock);
	if (READ_ONCE(gdev->dead))
		goto out;
	if (vf_ctx->resetting || READ_ONCE(gim_mig_hot_reset)) {
		ret = -EBUSY;
		goto out;
	}
	if (!vf_ctx->inited) {
		ret = gim_mig_get_vf_info(gdev, vf_ctx->vf_idx);
		if (ret)
			goto out;
	}
	ret = gim_mig_update_mig_ctx(gdev, vf_ctx->vf_idx);
	if (ret)
		goto out;
	mig_info->flags = vf_ctx->mig_flags;
	mig_info->mig_ops = &gim_mig_ops;
out:
	mutex_unlock(&vf_ctx->mig_state_lock);
	gim_mig_context_put(vf_ctx);
	return ret;
}

EXPORT_SYMBOL_GPL(gim_get_mig_info);
#endif
