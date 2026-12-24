// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (C) 2026 Intel Corporation
 * Author Hector Blanco Alcaine <hector.blanco.alcaine@intel.com>
 */

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <asm-generic/hugetlb_encode.h>
#include <sys/mman.h>
#include <sys/types.h>

#include "mem.h"
#include "page_size_wrap.h"

long __real_sysconf(int name);
long __wrap_sysconf(int name);
void *__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);
void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *addr, size_t len);
int __wrap_munmap(void *addr, size_t len);
int __real_madvise(void *addr, size_t len, int advice);
int __wrap_madvise(void *addr, size_t len, int advice);
int __real_access(const char *path, int mode);
int __wrap_access(const char *path, int mode);
DIR *__real_opendir(const char *name);
DIR *__wrap_opendir(const char *name);
struct dirent *__real_readdir(DIR *dir);
struct dirent *__wrap_readdir(DIR *dir);
int __real_closedir(DIR *dir);
int __wrap_closedir(DIR *dir);

#define HUGEPAGES_PREFIX MEM_HUGEPAGES_SYSFS "/hugepages-"
#define MAX_HUGE_PAGE_SIZES 8

static size_t huge_page_sizes[MAX_HUGE_PAGE_SIZES];
static size_t num_huge_page_sizes;
static bool simulate_huge_page_sizes;
static bool huge_page_dir_missing;
/* The simulated listing of MEM_HUGEPAGES_SYSFS: the entries returned, and the next one. */
static char fake_dir;
static struct dirent fake_entry;
static size_t fake_next;
static long simulated_page_size;
static int mmap_errno = -1;
static int madvise_errno = -1;
static bool simulate_hugetlb;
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

void test_set_simulate_hugetlb(bool simulate)
{
	simulate_hugetlb = simulate;
}

void test_set_huge_page_sizes(const size_t *sizes, size_t num_sizes)
{
	simulate_huge_page_sizes = sizes != NULL;
	num_huge_page_sizes = 0;
	for (size_t i = 0; sizes && i < num_sizes && i < MAX_HUGE_PAGE_SIZES; i++)
		huge_page_sizes[num_huge_page_sizes++] = sizes[i];
}

void test_set_huge_page_dir_missing(bool missing)
{
	huge_page_dir_missing = missing;
}

int __wrap_access(const char *path, int mode)
{
	unsigned long long kb;
	char unit[4];

	if (!simulate_huge_page_sizes || strncmp(path, HUGEPAGES_PREFIX, strlen(HUGEPAGES_PREFIX)))
		return __real_access(path, mode);

	if (sscanf(path + strlen(HUGEPAGES_PREFIX), "%llu%3s", &kb, unit) == 2 &&
	    !strcmp(unit, "kB")) {
		for (size_t i = 0; i < num_huge_page_sizes; i++) {
			if (huge_page_sizes[i] == kb * 1024)
				return 0;
		}
	}

	errno = ENOENT;
	return -1;
}

/*
 * The listing of MEM_HUGEPAGES_SYSFS is "." and ".." and an entry that is not a page size, then
 * hugepages-<size>kB for every simulated size, in the order they were given.
 */
DIR *__wrap_opendir(const char *name)
{
	if (huge_page_dir_missing && !strcmp(name, MEM_HUGEPAGES_SYSFS)) {
		errno = ENOENT;
		return NULL;
	}

	if (!simulate_huge_page_sizes || strcmp(name, MEM_HUGEPAGES_SYSFS))
		return __real_opendir(name);

	fake_next = 0;
	return (DIR *)&fake_dir;
}

struct dirent *__wrap_readdir(DIR *dir)
{
	static const char *const others[] = {".", "..", "nr_hugepages_junk", "hugepages-xkB",
					     "hugepages-4096MB"};
	const size_t num_others = sizeof(others) / sizeof(others[0]);

	if (dir != (DIR *)&fake_dir)
		return __real_readdir(dir);

	memset(&fake_entry, 0, sizeof(fake_entry));
	if (fake_next < num_others) {
		snprintf(fake_entry.d_name, sizeof(fake_entry.d_name), "%s", others[fake_next++]);
	} else if (fake_next - num_others < num_huge_page_sizes) {
		snprintf(fake_entry.d_name, sizeof(fake_entry.d_name), "hugepages-%zukB",
			 huge_page_sizes[fake_next++ - num_others] / 1024);
	} else {
		return NULL;
	}

	return &fake_entry;
}

int __wrap_closedir(DIR *dir)
{
	if (dir != (DIR *)&fake_dir)
		return __real_closedir(dir);

	return 0;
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

	if ((flags & MAP_HUGETLB) && simulate_hugetlb) {
		int shift = (flags >> HUGETLB_FLAG_ENCODE_SHIFT) & HUGETLB_FLAG_ENCODE_MASK;

		/* Without a size, the default huge page size is used. */
		align = (size_t)1 << (shift ? shift : 21);
		flags &= ~(MAP_HUGETLB | (HUGETLB_FLAG_ENCODE_MASK << HUGETLB_FLAG_ENCODE_SHIFT));
	}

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
