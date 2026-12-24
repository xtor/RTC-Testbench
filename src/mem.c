// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (C) 2026 Intel Corporation
 * Author Hector Blanco Alcaine <hector.blanco.alcaine@intel.com>
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <linux/bpf.h>
#include <sys/mman.h>

#include "mem.h"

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

static int mem_errno(void)
{
	return errno ? -errno : -ENOMEM;
}

int mem_region_alloc(struct mem_region *region, size_t size)
{
	const size_t page_size = mem_get_base_page_size();
	size_t alloc_size;
	unsigned char *ptr;
	int ret;

	/* Reject a missing output region or an empty request: nothing to allocate. */
	if (!region || !size)
		return -EINVAL;

	/* Check that rounding size up to the page size cannot wrap around size_t. */
	if (size > SIZE_MAX - (page_size - 1))
		return -EOVERFLOW;

	/* The region covers whole pages: they are what is pre-faulted below. */
	alloc_size = MEM_ALIGN_UP(size, page_size);

	/*
	 * MAP_ANONYMOUS: memory that no file backs, zero-filled by the kernel. MAP_PRIVATE: the
	 * mapping is not shared with other processes, nor with a child after fork(). The mapping
	 * is aligned to the page size.
	 */
	errno = 0;
	ptr = mmap(NULL, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	/* Report why the allocation failed (errno if set), so the caller can print it. */
	if (ptr == MAP_FAILED)
		return mem_errno();

	/*
	 * Base pages must stay base pages, whatever the THP policy of the system is. A kernel
	 * without THP support returns EINVAL: there are only base pages then.
	 */
	if (madvise(ptr, alloc_size, MADV_NOHUGEPAGE) && errno != EINVAL) {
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
	size_t page_size, total_chunks, chunk_stride;
	size_t data_offset;
	struct mem_region region;
	int ret;

	/* Reject missing arguments or no chunks at all: nothing to create. */
	if (!pool || !cfg || (!cfg->num_rx_chunks && !cfg->num_tx_chunks))
		return -EINVAL;

	/* Chunk size: power of 2 up to a page, so chunks never cross a page boundary. */
	page_size = mem_get_base_page_size();
	if (!mem_is_power_of_two(cfg->chunk_size) || cfg->chunk_size > page_size)
		return -EINVAL;

	/*
	 * The alignment is required (0 is rejected) and must be a power of 2 not below the chunk
	 * size: chunks must not overlap. The region is aligned to the base page size only, so the
	 * alignment is not above that.
	 */
	if (!mem_is_power_of_two(cfg->chunk_alignment) || cfg->chunk_alignment < cfg->chunk_size ||
	    cfg->chunk_alignment > page_size)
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
	ret = mem_region_alloc(&region, total_chunks * chunk_stride);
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
