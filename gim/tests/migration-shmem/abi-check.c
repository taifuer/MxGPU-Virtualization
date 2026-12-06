/* SPDX-License-Identifier: MIT */
/* Compile-only x86 32/64-bit ABI checks; no 32-bit userspace linker is needed. */
#include <stddef.h>
#include "gim_mig_shmem.h"

#define SIZE_ASSERT(type, size) \
	_Static_assert(sizeof(struct type) == (size), #type " size")
#define OFFSET_ASSERT(type, field, offset) \
	_Static_assert(offsetof(struct type, field) == (offset), #type "." #field)
#define IOCTL_ASSERT(name, value) \
	_Static_assert((name) == (value), #name " encoding")

_Static_assert(sizeof(void *) * 8 == ABI_BITS, "target pointer width");
_Static_assert(sizeof(unsigned int) == 4, "constant-table element width");
SIZE_ASSERT(gim_mig_shmem_info, 48);
SIZE_ASSERT(gim_mig_shmem_buffer, 24);
SIZE_ASSERT(gim_mig_shmem_mode, 24);
SIZE_ASSERT(gim_mig_shmem_span, 40);
SIZE_ASSERT(gim_mig_shmem_multi_info, 24);

OFFSET_ASSERT(gim_mig_shmem_info, features, 16);
OFFSET_ASSERT(gim_mig_shmem_info, size, 24);
OFFSET_ASSERT(gim_mig_shmem_info, max_transfer, 32);
OFFSET_ASSERT(gim_mig_shmem_info, generation, 40);
OFFSET_ASSERT(gim_mig_shmem_buffer, generation, 8);
OFFSET_ASSERT(gim_mig_shmem_buffer, fd, 16);
OFFSET_ASSERT(gim_mig_shmem_mode, generation, 8);
OFFSET_ASSERT(gim_mig_shmem_mode, mode, 16);
OFFSET_ASSERT(gim_mig_shmem_span, generation, 8);
OFFSET_ASSERT(gim_mig_shmem_span, token, 16);
OFFSET_ASSERT(gim_mig_shmem_span, offset, 24);
OFFSET_ASSERT(gim_mig_shmem_span, length, 32);
OFFSET_ASSERT(gim_mig_shmem_multi_info, generation, 8);
OFFSET_ASSERT(gim_mig_shmem_multi_info, max_leases, 16);
OFFSET_ASSERT(gim_mig_shmem_multi_info, reserved, 20);

IOCTL_ASSERT(GIM_MIG_SHMEM_QUERY, 0xc030b700U);
IOCTL_ASSERT(GIM_MIG_SHMEM_GET_BUFFER, 0xc018b701U);
IOCTL_ASSERT(GIM_MIG_SHMEM_SET_MODE, 0x4018b702U);
IOCTL_ASSERT(GIM_MIG_SHMEM_PEEK, 0xc028b703U);
IOCTL_ASSERT(GIM_MIG_SHMEM_RELEASE, 0x4028b704U);
IOCTL_ASSERT(GIM_MIG_SHMEM_RESERVE, 0xc028b705U);
IOCTL_ASSERT(GIM_MIG_SHMEM_COMMIT, 0x4028b706U);
IOCTL_ASSERT(GIM_MIG_SHMEM_QUERY_MULTI, 0xc018b707U);

const unsigned int gim_mig_abi_values[] = {
	sizeof(struct gim_mig_shmem_info),
	sizeof(struct gim_mig_shmem_buffer),
	sizeof(struct gim_mig_shmem_mode),
	sizeof(struct gim_mig_shmem_span),
	sizeof(struct gim_mig_shmem_multi_info),
	GIM_MIG_SHMEM_QUERY,
	GIM_MIG_SHMEM_GET_BUFFER,
	GIM_MIG_SHMEM_SET_MODE,
	GIM_MIG_SHMEM_PEEK,
	GIM_MIG_SHMEM_RELEASE,
	GIM_MIG_SHMEM_RESERVE,
	GIM_MIG_SHMEM_COMMIT,
	GIM_MIG_SHMEM_QUERY_MULTI,
};
