/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/vfio.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "gim_mig_shmem.h"

static void check(bool ok, const char *operation)
{
	if (!ok) {
		fprintf(stderr, "FAIL: %s: %s\n", operation, strerror(errno));
		exit(EXIT_FAILURE);
	}
}

static void expect_errno(int result, int expected, const char *operation)
{
	if (result != -1 || errno != expected) {
		fprintf(stderr, "FAIL: %s: result=%d errno=%d expected=%d\n",
			operation, result, errno, expected);
		exit(EXIT_FAILURE);
	}
}

static int state(int device, unsigned int next)
{
	struct {
		struct vfio_device_feature feature;
		struct vfio_device_feature_mig_state state;
	} request = {
		.feature = {
			.argsz = sizeof(request),
			.flags = VFIO_DEVICE_FEATURE_SET | VFIO_DEVICE_FEATURE_MIG_DEVICE_STATE,
		},
		.state = { .device_state = next, .data_fd = -1 },
	};

	check(ioctl(device, VFIO_DEVICE_FEATURE, &request) == 0, "set migration state");
	return request.state.data_fd;
}

static int open_device(const char *bdf, int *container, int *group)
{
	char path[256], link[256], *number;
	struct vfio_group_status status = { .argsz = sizeof(status) };
	ssize_t length;
	int device;

	check(strlen(bdf) < 32 && strspn(bdf, "0123456789abcdefABCDEF:.") == strlen(bdf), "PCI BDF");
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/iommu_group", bdf);
	length = readlink(path, link, sizeof(link) - 1);
	check(length > 0, "find IOMMU group");
	link[length] = 0;
	number = strrchr(link, '/');
	check(number != NULL, "parse IOMMU group");
	snprintf(path, sizeof(path), "/dev/vfio/%s", number + 1);
	*container = open("/dev/vfio/vfio", O_RDWR | O_CLOEXEC);
	check(*container >= 0, "open VFIO container");
	check(ioctl(*container, VFIO_GET_API_VERSION) == VFIO_API_VERSION, "VFIO API version");
	*group = open(path, O_RDWR | O_CLOEXEC);
	check(*group >= 0, "open VFIO group");
	check(ioctl(*group, VFIO_GROUP_GET_STATUS, &status) == 0 &&
	      (status.flags & VFIO_GROUP_FLAGS_VIABLE), "viable VFIO group");
	check(ioctl(*group, VFIO_GROUP_SET_CONTAINER, container) == 0, "set container");
	check(ioctl(*container, VFIO_SET_IOMMU, VFIO_TYPE1v2_IOMMU) == 0, "set IOMMU");
	device = ioctl(*group, VFIO_GROUP_GET_DEVICE_FD, bdf);
	check(device >= 0, "open AMD VFIO device");
	return device;
}

static void mapping_rejections(int buffer, size_t size, bool target)
{
	void *mapping;
	int prot = PROT_READ | (target ? PROT_WRITE : 0);

	mapping = mmap(NULL, size, prot, MAP_PRIVATE, buffer, 0);
	check(mapping == MAP_FAILED && errno == EINVAL, "reject private mapping");
	mapping = mmap(NULL, size / 2, prot, MAP_SHARED, buffer, 0);
	check(mapping == MAP_FAILED && errno == EINVAL, "reject short mapping");
	mapping = mmap(NULL, size, prot, MAP_SHARED, buffer, sysconf(_SC_PAGESIZE));
	check(mapping == MAP_FAILED && errno == EINVAL, "reject mapping offset");
	mapping = mmap(NULL, size, prot | PROT_EXEC, MAP_SHARED, buffer, 0);
	check(mapping == MAP_FAILED && errno == EINVAL, "reject executable mapping");
	if (!target) {
		mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, buffer, 0);
		check(mapping == MAP_FAILED && errno == EACCES, "reject writable source mapping");
	}
}

static void lease_rejections(int data, const struct gim_mig_shmem_span *lease, bool target)
{
	struct gim_mig_shmem_span span = *lease;
	unsigned long finish = target ? GIM_MIG_SHMEM_COMMIT : GIM_MIG_SHMEM_RELEASE;

	span.generation++;
	expect_errno(ioctl(data, finish, &span), ESTALE, "reject stale generation");
	span = *lease;
	span.token++;
	expect_errno(ioctl(data, finish, &span), EINVAL, "reject foreign token");
	span = *lease;
	span.length--;
	expect_errno(ioctl(data, finish, &span), EINVAL, "reject partial finish");
	span = *lease;
	span.offset++;
	expect_errno(ioctl(data, finish, &span), EINVAL, "reject shifted span");
}

static void target_transfer(int data, const struct gim_mig_shmem_info *info, unsigned char *mapping)
{
	struct gim_mig_shmem_span *fault, span = {
		.argsz = sizeof(span), .generation = info->generation, .length = 7,
	};
	struct gim_mig_shmem_span retry = span;
	struct pollfd pollfd = { .fd = data, .events = POLLOUT };
	size_t page = sysconf(_SC_PAGESIZE);

	check(poll(&pollfd, 1, 1000) == 1 && (pollfd.revents & POLLOUT), "target writable poll");
	/* copy_from_user succeeds but copy_to_user fails; no lease may be retained. */
	fault = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(fault != MAP_FAILED, "allocate ioctl fault page");
	*fault = span;
	check(mprotect(fault, page, PROT_READ) == 0, "protect ioctl result");
	expect_errno(ioctl(data, GIM_MIG_SHMEM_RESERVE, fault), EFAULT, "rollback failed lease result");
	check(munmap(fault, page) == 0, "unmap ioctl fault page");
	check(ioctl(data, GIM_MIG_SHMEM_RESERVE, &span) == 0, "reserve after copy fault");
	check(span.length == 7 && span.token && span.offset < info->size, "bounded target span");
	expect_errno(ioctl(data, GIM_MIG_SHMEM_RESERVE, &retry), EBUSY, "one outstanding lease");
	lease_rejections(data, &span, true);
	memset(mapping + span.offset, 0, span.length);
	/* An incomplete prefix is legal until end-of-stream; cancellation discards it. */
	check(ioctl(data, GIM_MIG_SHMEM_COMMIT, &span) == 0, "commit fragmented prefix");
	expect_errno(ioctl(data, GIM_MIG_SHMEM_COMMIT, &span), EINVAL, "reject duplicate commit");
}

static void source_transfer(int data, const struct gim_mig_shmem_info *info)
{
	struct gim_mig_shmem_span span = {
		.argsz = sizeof(span), .generation = info->generation, .length = info->max_transfer,
	};
	struct pollfd pollfd = { .fd = data, .events = POLLIN };
	int result;

	for (;;) {
		result = ioctl(data, GIM_MIG_SHMEM_PEEK, &span);
		if (!result)
			break;
		check(errno == EAGAIN, "source PEEK status");
		check(poll(&pollfd, 1, 10000) == 1 && (pollfd.revents & POLLIN), "source readable poll");
	}
	if (span.flags & GIM_MIG_SHMEM_SPAN_EOF) {
		check(!span.token && !span.offset && !span.length, "final EOF fields");
		return;
	}
	lease_rejections(data, &span, false);
	check(ioctl(data, GIM_MIG_SHMEM_RELEASE, &span) == 0, "release source span");
	expect_errno(ioctl(data, GIM_MIG_SHMEM_RELEASE, &span), EINVAL, "reject duplicate release");
}

static void multi_transfer(int data, const struct gim_mig_shmem_info *info,
		unsigned char *mapping, bool target, unsigned int limit)
{
	struct gim_mig_shmem_span *spans = calloc(limit, sizeof(*spans));
	struct gim_mig_shmem_span next = {
		.argsz = sizeof(next), .generation = info->generation, .length = 1,
	};
	struct pollfd pollfd = { .fd = data, .events = target ? POLLOUT : POLLIN };
	unsigned long acquire = target ? GIM_MIG_SHMEM_RESERVE : GIM_MIG_SHMEM_PEEK;
	unsigned long finish = target ? GIM_MIG_SHMEM_COMMIT : GIM_MIG_SHMEM_RELEASE;
	unsigned int i;
	__u64 length = info->size;

	check(spans != NULL, "allocate lease descriptions");
	for (i = 0; i < limit; i++) {
		spans[i] = next;
		while (ioctl(data, acquire, &spans[i])) {
			check(errno == EAGAIN, "multi acquire status");
			check(poll(&pollfd, 1, 10000) == 1 && (pollfd.revents & pollfd.events),
				"multi acquire readiness");
		}
		if (spans[i].flags & GIM_MIG_SHMEM_SPAN_EOF) {
			check(!target && !i && !spans[i].token && !spans[i].offset && !spans[i].length,
				"EOF excludes outstanding leases");
			free(spans);
			return;
		}
		check(spans[i].length == 1 && spans[i].token && spans[i].offset == i,
			"ordered multi allocation");
	}
	if (target) {
		/* A valid length prefix, smaller than a GPU page: cancel before import. */
		memset(mapping, 0, limit);
		memcpy(mapping + 8, &length, sizeof(length));
	}
	for (i = limit - 1; i > 0; i--) {
		check(ioctl(data, finish, &spans[i]) == 0, "out-of-order completion");
		expect_errno(ioctl(data, finish, &spans[i]), EINVAL, "reject pinned duplicate completion");
	}
	expect_errno(ioctl(data, acquire, &next), EAGAIN, "completed suffix retains queue capacity");
	check(poll(&pollfd, 1, 0) == 0, "head hole suppresses readiness");
	check(ioctl(data, finish, &spans[0]) == 0, "complete and publish contiguous prefix");
	expect_errno(ioctl(data, finish, &spans[0]), EINVAL, "reject retired duplicate completion");
	while (ioctl(data, acquire, &next)) {
		check(errno == EAGAIN, "acquire after prefix retirement");
		check(poll(&pollfd, 1, 10000) == 1 && (pollfd.revents & pollfd.events),
			"capacity returns after prefix retirement");
	}
	check(next.token && next.length == 1 && next.offset == limit, "next stream span");
	/* Leave the last lease outstanding for the caller's close/reset cancellation test. */
	free(spans);
}

int main(int argc, char **argv)
{
	int container = -1, group = -1, device, iteration, count = 3;
	bool target, reset = false, multi_mode = false;
	uint64_t previous_generation = 0;
	unsigned char *previous = NULL;
	size_t previous_size = 0;

	if (argc < 3 || argc > 6 || (strcmp(argv[2], "source") && strcmp(argv[2], "target"))) {
		fprintf(stderr, "Usage: %s PCI-BDF source|target [iterations] [multi] [reset]\n", argv[0]);
		return EXIT_FAILURE;
	}
	target = !strcmp(argv[2], "target");
	if (argc > 3)
		count = atoi(argv[3]);
	check(count > 0 && count <= 10000, "iteration count");
	for (iteration = 4; iteration < argc; iteration++) {
		if (!strcmp(argv[iteration], "reset"))
			reset = true;
		else if (!strcmp(argv[iteration], "multi"))
			multi_mode = true;
		else
			check(false, "unknown test option");
	}
	device = open_device(argv[1], &container, &group);
	for (iteration = 0; iteration < count; iteration++) {
		struct gim_mig_shmem_info info = { .argsz = sizeof(info) };
		struct gim_mig_shmem_multi_info multi = { .argsz = sizeof(multi) };
		struct gim_mig_shmem_buffer buffer = { .argsz = sizeof(buffer), .fd = -1 };
		struct gim_mig_shmem_mode mode = {
			.argsz = sizeof(mode), .mode = multi_mode ?
				GIM_MIG_SHMEM_MODE_SHARED_MULTI : GIM_MIG_SHMEM_MODE_SHARED,
		};
		unsigned char *mapping, byte = 0;
		int data;

		state(device, VFIO_DEVICE_STATE_RUNNING);
		state(device, VFIO_DEVICE_STATE_STOP);
		data = state(device, target ? VFIO_DEVICE_STATE_RESUMING : VFIO_DEVICE_STATE_STOP_COPY);
		check(data >= 0, "migration data fd");
		check(ioctl(data, GIM_MIG_SHMEM_QUERY, &info) == 0, "query shared ABI");
		check(info.version == GIM_MIG_SHMEM_VERSION && info.signature == GIM_MIG_SHMEM_SIGNATURE &&
		      info.flags == (target ? GIM_MIG_SHMEM_TARGET : GIM_MIG_SHMEM_SOURCE), "ABI identity");
		if (!(info.features & GIM_MIG_SHMEM_CAP_SHARED)) {
			puts("SKIP: this DMA mapping requires explicit cache/bounce synchronization");
			close(data);
			close(device);
			close(group);
			close(container);
			return 77;
		}
		check(info.generation && info.generation != previous_generation, "fresh session generation");
		if (multi_mode) {
			check(info.features & GIM_MIG_SHMEM_CAP_MULTI, "multi capability");
			multi.generation = info.generation;
			check(ioctl(data, GIM_MIG_SHMEM_QUERY_MULTI, &multi) == 0, "query multi limits");
			check(multi.argsz == sizeof(multi) && !multi.flags && !multi.reserved &&
			      multi.generation == info.generation && multi.max_leases >= 16 &&
			      multi.max_leases < (unsigned int)sysconf(_SC_PAGESIZE), "multi limits");
		}
		mode.generation = buffer.generation = info.generation;
		expect_errno(ioctl(data, GIM_MIG_SHMEM_SET_MODE, &mode), EOPNOTSUPP, "export before mode switch");
		check(ioctl(data, GIM_MIG_SHMEM_GET_BUFFER, &buffer) == 0, "get buffer fd");
		mapping_rejections(buffer.fd, info.size, target);
		mapping = mmap(NULL, info.size, PROT_READ | (target ? PROT_WRITE : 0), MAP_SHARED, buffer.fd, 0);
		check(mapping != MAP_FAILED, "map migration pages");
		check(close(buffer.fd) == 0, "VMA owns closed buffer fd");
		if (!target)
			expect_errno(mprotect(mapping, info.size, PROT_READ | PROT_WRITE), EACCES, "deny later source write access");
		if (previous) {
			if (target) {
				previous[0] = 0x5a;
				check(mapping[0] == 0, "old VMA does not alias a new session");
			}
			check(munmap(previous, previous_size) == 0, "release old VMA");
		}
		check(ioctl(data, GIM_MIG_SHMEM_SET_MODE, &mode) == 0, "enable shared mode");
		mode.mode = GIM_MIG_SHMEM_MODE_STREAM;
		expect_errno(ioctl(data, GIM_MIG_SHMEM_SET_MODE, &mode), EBUSY, "shared mode is irreversible");
		if (target) {
			expect_errno(write(data, &byte, 1), EBUSY, "reject legacy write after shared mode");
			if (!multi_mode)
				target_transfer(data, &info, mapping);
		} else {
			expect_errno(read(data, &byte, 1), EBUSY, "reject legacy read after shared mode");
			if (!multi_mode)
				source_transfer(data, &info);
		}
		if (multi_mode)
			multi_transfer(data, &info, mapping, target, multi.max_leases);
		if (reset) {
			struct pollfd pollfd = { .fd = data, .events = POLLIN | POLLOUT };

			check(ioctl(device, VFIO_DEVICE_RESET) == 0, "reset VF with exported mapping");
			info.argsz = sizeof(info);
			info.flags = 0;
			expect_errno(ioctl(data, GIM_MIG_SHMEM_QUERY, &info), ENODEV, "revoke old data fd");
			check(poll(&pollfd, 1, 1000) == 1 && (pollfd.revents & POLLERR), "poll revoked data fd");
		}
		check(close(data) == 0, "cancel migration session");
		byte = *(volatile unsigned char *)mapping;
		(void)byte;
		previous = mapping;
		previous_size = info.size;
		previous_generation = info.generation;
	}
	check(munmap(previous, previous_size) == 0, "release final VMA");
	close(device);
	close(group);
	close(container);
	printf("PASS: %d %s %s ABI lifecycle iterations%s\n", count, target ? "target" : "source",
	       multi_mode ? "multi" : "single", reset ? " with VF reset" : "");
	return 0;
}
