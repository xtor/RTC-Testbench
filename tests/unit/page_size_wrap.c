// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (C) 2026 Intel Corporation
 * Author Hector Blanco Alcaine <hector.blanco.alcaine@intel.com>
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>
#include <sys/types.h>

#include "page_size_wrap.h"

long __real_sysconf(int name);
long __wrap_sysconf(int name);
void *__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);
void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *addr, size_t len);
int __wrap_munmap(void *addr, size_t len);
int __real_madvise(void *addr, size_t len, int advice);
int __wrap_madvise(void *addr, size_t len, int advice);

static long simulated_page_size;
static int mmap_errno = -1;
static int madvise_errno = -1;
static struct test_mmap_stats stats;

void test_set_page_size(long page_size)
{
	simulated_page_size = page_size;
}

long __wrap_sysconf(int name)
{
	if (name == _SC_PAGE_SIZE && simulated_page_size)
		return simulated_page_size;

	return __real_sysconf(name);
}

void test_set_mmap_failure(int err)
{
	mmap_errno = err;
}

void test_set_madvise_failure(int err)
{
	madvise_errno = err;
}

const struct test_mmap_stats *test_mmap_stats(void)
{
	return &stats;
}

void test_reset_mmap_stats(void)
{
	memset(&stats, 0, sizeof(stats));
}

/* Map len bytes aligned to align (a power of 2 >= the real page size): map more, trim the rest. */
static void *map_aligned(size_t len, size_t align, int prot, int flags)
{
	const size_t real_page = (size_t)__real_sysconf(_SC_PAGE_SIZE);
	size_t extra = align > real_page ? align - real_page : 0;
	unsigned char *map, *ptr;
	size_t head, tail;

	map = __real_mmap(NULL, len + extra, prot, flags, -1, 0);
	if (map == MAP_FAILED)
		return MAP_FAILED;

	ptr = (unsigned char *)(((uintptr_t)map + align - 1) & ~((uintptr_t)align - 1));
	head = ptr - map;
	tail = extra - head;
	if (head)
		__real_munmap(map, head);
	if (tail)
		__real_munmap(ptr + len, tail);

	return ptr;
}

void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset)
{
	const size_t real_page = (size_t)__real_sysconf(_SC_PAGE_SIZE);
	size_t align = real_page;
	void *ptr;

	stats.mmap_calls++;
	stats.last_mmap_flags = flags;
	stats.last_mmap_len = len;

	if (mmap_errno >= 0) {
		errno = mmap_errno;
		return MAP_FAILED;
	}

	if (simulated_page_size > 0 && (size_t)simulated_page_size > align)
		align = simulated_page_size;

	if (addr || fd != -1 || offset || align == real_page)
		ptr = __real_mmap(addr, len, prot, flags, fd, offset);
	else
		ptr = map_aligned(len, align, prot, flags);

	if (ptr != MAP_FAILED)
		stats.mapped_bytes += len;

	return ptr;
}

int __wrap_munmap(void *addr, size_t len)
{
	int ret;

	ret = __real_munmap(addr, len);
	if (!ret)
		stats.mapped_bytes -= len;

	return ret;
}

int __wrap_madvise(void *addr, size_t len, int advice)
{
	stats.madvise_calls++;
	stats.last_madvise_advice = advice;
	stats.last_madvise_addr = addr;
	stats.last_madvise_len = len;

	if (madvise_errno >= 0) {
		errno = madvise_errno;
		return -1;
	}

	return __real_madvise(addr, len, advice);
}
