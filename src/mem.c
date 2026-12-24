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
#include <linux/bpf.h>
#include <sys/mman.h>

#include "mem.h"

/* Each binary prefix of a size (K, M, G) is 2^10 times the previous one: 1 KiB = 1 << 10. */
#define MEM_SIZE_PREFIX_SHIFT 10

bool mem_is_power_of_two(size_t val)
{
	return val > 0 && (val & (val - 1)) == 0;
}

size_t mem_get_base_page_size(void)
{
	/*
	 * No fallback: sysconf(_SC_PAGE_SIZE) can neither fail nor return 0 on Linux. POSIX
	 * requires the variable and glibc returns the page size that the kernel passes at exec
	 * (AT_PAGESZ).
	 */
	return (size_t)sysconf(_SC_PAGE_SIZE);
}

bool mem_page_size_is_huge(size_t page_size)
{
	return page_size > mem_get_base_page_size();
}

bool mem_page_size_is_supported(size_t page_size)
{
	char path[sizeof(MEM_HUGEPAGES_SYSFS) + 32];
	const size_t base = mem_get_base_page_size();

	/* A page size is a power of 2, not below the base page size. */
	if (!mem_is_power_of_two(page_size) || page_size < base)
		return false;

	/*
	 * The base page size is always supported. For a huge page size the kernel creates
	 * MEM_HUGEPAGES_SYSFS/hugepages-<size>kB, whether huge pages of that size are reserved or
	 * not.
	 */
	if (mem_page_size_is_huge(page_size)) {
		snprintf(path, sizeof(path), MEM_HUGEPAGES_SYSFS "/hugepages-%zukB",
			 page_size / 1024);
		if (access(path, F_OK))
			return false;
	}

	return true;
}

/*
 * The log2 of a page size, which is a power of 2: the position of its only bit, e.g. 12 for 4096.
 * __builtin_ctzll() is the compiler built-in "count trailing zeros" of an unsigned long long, the
 * number of zero bits below the lowest bit set (undefined for 0, but a page size is never 0).
 */
static unsigned int mem_page_shift(size_t page_size)
{
	return __builtin_ctzll(page_size);
}

size_t mem_get_supported_page_sizes(size_t *page_sizes, size_t max)
{
	const size_t base = mem_get_base_page_size();
	const unsigned int base_shift = mem_page_shift(base);
	unsigned long long kb;
	struct dirent *entry;
	uint64_t sizes;
	size_t n = 0;
	char unit[4];
	DIR *dir;

	/*
	 * The supported page sizes are kept in a bitvector (sizes), not in an array: bit 0, the
	 * least significant one, stands for the base page size, and every next bit for the next
	 * power of 2, that is bit i stands for (base page size << i). A bit is set if that page
	 * size is supported. This makes it easy to hand the sizes over sorted, whatever order the
	 * kernel lists them in: reading the bits from the least significant one up gives them in
	 * ascending order, which is convenient to present them.
	 */

	/* The base page size is always supported: bit 0. */
	sizes = 1;

	/*
	 * The huge page sizes: the kernel lists a hugepages-<size>kB directory for each of them. It
	 * has none without huge page support, only the base page size is supported then.
	 */
	dir = opendir(MEM_HUGEPAGES_SYSFS);
	if (dir) {
		while ((entry = readdir(dir))) {
			if (sscanf(entry->d_name, "hugepages-%llu%3s", &kb, unit) != 2 ||
			    strcmp(unit, "kB"))
				continue;

			/* The kernel lists powers of 2 above the base page size, in kB. */
			sizes |= (uint64_t)1 << (mem_page_shift(kb * 1024) - base_shift);
		}

		closedir(dir);
	}

	/*
	 * From the lowest bit up, so the sizes come out ascending, and a full array has the
	 * smallest.
	 */
	for (unsigned int bit = 0; sizes && n < max; bit++, sizes >>= 1) {
		if (sizes & 1)
			page_sizes[n++] = base << bit;
	}

	return n;
}

int mem_format_size(size_t size, char *buf, size_t len)
{
	/*
	 * The units of a size in the configuration, of 1 << (10 * (index + 1)) bytes: KiB, MiB and
	 * GiB. The result can be used as the value of an option that takes a size.
	 */
	static const char *const units[] = {"KiB", "MiB", "GiB"};

	for (size_t i = sizeof(units) / sizeof(units[0]); i > 0; i--) {
		const unsigned int shift = i * MEM_SIZE_PREFIX_SHIFT;
		const size_t unit = (size_t)1 << shift;

		/*
		 * Use this unit if the size is at least one unit (this rules out 0, which is "0",
		 * not "0GiB") and an exact multiple of it: no remainder, no rounding.
		 */
		if (size >= unit && !(size & (unit - 1)))
			return snprintf(buf, len, "%zu%s", size >> shift, units[i - 1]);
	}

	return snprintf(buf, len, "%zu", size);
}

static int mem_errno(void)
{
	return errno ? -errno : -ENOMEM;
}

int mem_region_alloc(struct mem_region *region, size_t size, size_t page_size)
{
	/*
	 * MAP_ANONYMOUS: memory that no file backs, zero-filled by the kernel. MAP_PRIVATE: the
	 * mapping is not shared with other processes, nor with a child after fork().
	 */
	int flags = MAP_PRIVATE | MAP_ANONYMOUS;
	size_t alloc_size;
	unsigned char *ptr;
	bool huge;
	int ret;

	/* Reject a missing output region or an empty request: nothing to allocate. */
	if (!region || !size)
		return -EINVAL;

	/* The page size is the base page size or a huge page size of the system. */
	if (!mem_page_size_is_supported(page_size))
		return -EINVAL;

	/* Check that rounding size up to the page size cannot wrap around size_t. */
	if (size > SIZE_MAX - (page_size - 1))
		return -EOVERFLOW;

	/* The region covers whole pages: they are what is pre-faulted below. */
	alloc_size = MEM_ALIGN_UP(size, page_size);

	huge = mem_page_size_is_huge(page_size);
	/* The huge page size is encoded as log2 in the flags (like MAP_HUGE_2MB, MAP_HUGE_1GB). */
	if (huge)
		flags |= MAP_HUGETLB | (int)((unsigned int)mem_page_shift(page_size)
					     << HUGETLB_FLAG_ENCODE_SHIFT);

	/*
	 * No MAP_NORESERVE: the huge pages are reserved by mmap(), so a pool which is too small
	 * fails here with ENOMEM instead of a SIGBUS when the pages are touched. The mapping is
	 * aligned to its page size.
	 */
	errno = 0;
	ptr = mmap(NULL, alloc_size, PROT_READ | PROT_WRITE, flags, -1, 0);
	/* Report why the allocation failed (errno if set), so the caller can print it. */
	if (ptr == MAP_FAILED)
		return mem_errno();

	/*
	 * Base pages must stay base pages, whatever the THP policy of the system is. A kernel
	 * without THP support returns EINVAL: there are only base pages then.
	 */
	if (!huge && madvise(ptr, alloc_size, MADV_NOHUGEPAGE) && errno != EINVAL) {
		ret = mem_errno();
		munmap(ptr, alloc_size);
		return ret;
	}

	/* Pre-fault every page before RT execution / mlockall(). */
	memset(ptr, 0, alloc_size);

	memset(region, 0, sizeof(*region));
	region->addr = ptr;
	region->size = alloc_size;

	return 0;
}

void mem_region_free(struct mem_region *region)
{
	if (!region || !region->addr)
		return;

	munmap(region->addr, region->size);
	memset(region, 0, sizeof(*region));
}

int mem_pool_create(struct mem_pool *pool, const struct mem_pool_config *cfg)
{
	size_t base_page_size, total_chunks, chunk_stride;
	size_t data_offset;
	struct mem_region region;
	int ret;

	/* Reject missing arguments or no chunks at all: nothing to create. */
	if (!pool || !cfg || (!cfg->num_rx_chunks && !cfg->num_tx_chunks))
		return -EINVAL;

	/* The backing page size is always given: the base page size or a huge page size. */
	if (!mem_page_size_is_supported(cfg->page_size))
		return -EINVAL;

	/*
	 * Chunk size: power of 2 up to a base page, so chunks never cross a base page boundary.
	 * The kernel limits AF_XDP chunks to the base page size, also with huge pages.
	 */
	base_page_size = mem_get_base_page_size();
	if (!mem_is_power_of_two(cfg->chunk_size) || cfg->chunk_size > base_page_size)
		return -EINVAL;

	/*
	 * The alignment is required (0 is rejected) and must be a power of 2 not below the chunk
	 * size: chunks must not overlap. The region is aligned to its page size only, so the
	 * alignment is not above that.
	 */
	if (!mem_is_power_of_two(cfg->chunk_alignment) || cfg->chunk_alignment < cfg->chunk_size ||
	    cfg->chunk_alignment > cfg->page_size)
		return -EINVAL;

	/* Check that the total number of chunks cannot overflow size_t. */
	if (cfg->num_rx_chunks > SIZE_MAX - cfg->num_tx_chunks)
		return -EOVERFLOW;
	total_chunks = cfg->num_rx_chunks + cfg->num_tx_chunks;

	/* The chunks are chunk_alignment bytes apart: it is not below chunk_size, see above. */
	chunk_stride = cfg->chunk_alignment;

	/*
	 * Every buffer has the layout the kernel gives to Rx buffers, Tx buffers too: the buffer
	 * headroom, then XDP_PACKET_HEADROOM, whose last bytes hold the metadata, then the data.
	 * The data has to start inside the chunk, and the Tx metadata has to fit in front of it,
	 * where the Rx metadata is.
	 */
	if (cfg->chunk_size <= XDP_PACKET_HEADROOM ||
	    cfg->buffer_headroom >= cfg->chunk_size - XDP_PACKET_HEADROOM ||
	    cfg->tx_metadata_len > XDP_PACKET_HEADROOM)
		return -EINVAL;
	data_offset = cfg->buffer_headroom + XDP_PACKET_HEADROOM;

	/* Check that total_chunks * chunk_stride cannot overflow size_t. */
	if (total_chunks > SIZE_MAX / chunk_stride)
		return -EOVERFLOW;

	/* The region size is rounded up to whole pages, an overflow of that is reported too. */
	ret = mem_region_alloc(&region, total_chunks * chunk_stride, cfg->page_size);
	/* Propagate the allocation failure and leave the pool untouched. */
	if (ret)
		return ret;

	memset(pool, 0, sizeof(*pool));
	pool->region = region;
	pool->cfg = *cfg;
	pool->total_chunks = total_chunks;
	pool->chunk_stride = chunk_stride;
	pool->data_offset = data_offset;

	return 0;
}

void mem_pool_destroy(struct mem_pool *pool)
{
	if (!pool)
		return;

	mem_region_free(&pool->region);
	memset(pool, 0, sizeof(*pool));
}
