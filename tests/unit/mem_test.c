// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (C) 2026 Intel Corporation
 * Author Hector Blanco Alcaine <hector.blanco.alcaine@intel.com>
 */

#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <asm-generic/hugetlb_encode.h>
#include <linux/bpf.h>
#include <linux/types.h>
#include <sys/mman.h>

#include <cmocka.h>

#include "mem.h"
#include "page_size_wrap.h"
#include "xdp_metadata.h"

static void test_pow2_helpers(void **state)
{
	(void)state;

	assert_false(mem_is_power_of_two(0));
	assert_true(mem_is_power_of_two(64));
	assert_false(mem_is_power_of_two(3072));
}

static void test_region_page_rounding(void **state)
{
	const size_t page_size = mem_get_base_page_size();
	struct mem_region region;

	(void)state;

	/* The size is rounded up to a page multiple, the region is aligned to the page. */
	assert_int_equal(mem_region_alloc(&region, 100, page_size), 0);
	assert_non_null(region.addr);
	assert_int_equal((uintptr_t)region.addr % page_size, 0);
	assert_int_equal(region.size, page_size);
	mem_region_free(&region);
	assert_null(region.addr);

	/* One byte more than a page takes two pages. */
	assert_int_equal(mem_region_alloc(&region, page_size + 1, page_size), 0);
	assert_non_null(region.addr);
	assert_int_equal((uintptr_t)region.addr % page_size, 0);
	assert_int_equal(region.size, page_size * 2);
	mem_region_free(&region);

	/* A zero size is rejected. */
	assert_int_equal(mem_region_alloc(&region, 0, page_size), -EINVAL);
}

static void test_pool_chunk_alignment_no_page_crossing(void **state)
{
	const size_t page_size = mem_get_base_page_size();
	struct mem_pool_config cfg = {
		.num_rx_chunks = 4,
		.num_tx_chunks = 4,
		.chunk_size = 2048,
		.chunk_alignment = page_size,
		.buffer_headroom = 0,
		.tx_metadata_len = 16,
		.page_size = page_size,
	};
	struct mem_pool pool;

	(void)state;

	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, page_size);
	assert_int_equal(pool.data_offset, XDP_PACKET_HEADROOM);
	/* The data part, frame and tailroom, is the rest of the buffer: the chunk, as there is one
	 * buffer per chunk. */
	assert_int_equal(mem_pool_buffer_data_size(&pool), cfg.chunk_size - XDP_PACKET_HEADROOM);

	for (size_t i = 0; i < pool.total_chunks; i++) {
		uint64_t off = mem_pool_chunk_offset(&pool, i);

		assert_int_equal(off % page_size, 0);
		assert_int_equal(off / page_size, (off + cfg.chunk_size - 1) / page_size);
		assert_int_equal(mem_pool_chunk_base(&pool, off + 256), off);
	}

	mem_pool_destroy(&pool);
}

static void test_pool_rejects_invalid_params(void **state)
{
	const size_t page_size = mem_get_base_page_size();
	struct mem_pool_config bad_pow2 = {
		.num_rx_chunks = 4,
		.chunk_size = 3072,
		.chunk_alignment = page_size,
		.page_size = page_size,
	};
	struct mem_pool_config bad_page = {
		.num_rx_chunks = 4,
		.chunk_size = page_size * 2,
		.chunk_alignment = page_size * 2,
		.page_size = page_size,
	};
	struct mem_pool_config bad_chunk_align = {
		.num_rx_chunks = 4,
		.chunk_size = page_size,
		.chunk_alignment = 2048,
		.page_size = page_size,
	};
	struct mem_pool_config bad_no_align = {
		.num_rx_chunks = 4,
		.chunk_size = 2048,
		.page_size = page_size,
	};
	struct mem_pool_config bad_small_chunk = {
		.num_rx_chunks = 4,
		.chunk_size = 32,
		.chunk_alignment = 64,
		.page_size = page_size,
	};
	struct mem_pool_config bad_headroom_wrap = {
		.num_rx_chunks = 4,
		.chunk_size = 2048,
		.chunk_alignment = 2048,
		.buffer_headroom = SIZE_MAX,
		.tx_metadata_len = 16,
		.page_size = page_size,
	};
	struct mem_pool_config bad_count_wrap = {
		.num_rx_chunks = SIZE_MAX,
		.num_tx_chunks = 1,
		.chunk_size = 2048,
		.chunk_alignment = 2048,
		.page_size = page_size,
	};
	struct mem_pool_config bad_alignment_above_page = {
		.num_rx_chunks = 4,
		.chunk_size = page_size,
		.chunk_alignment = page_size * 2,
		.page_size = page_size,
	};
	struct mem_pool_config bad_stride_wrap = {
		.num_rx_chunks = SIZE_MAX / 2048 + 1,
		.chunk_size = 2048,
		.chunk_alignment = 2048,
		.page_size = page_size,
	};
	struct mem_pool pool;

	(void)state;

	assert_int_equal(mem_pool_create(&pool, &bad_pow2), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_page), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_chunk_align), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_no_align), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_small_chunk), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_headroom_wrap), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_alignment_above_page), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &bad_count_wrap), -EOVERFLOW);
	assert_int_equal(mem_pool_create(&pool, &bad_stride_wrap), -EOVERFLOW);
}

static void test_pow2_edges(void **state)
{
	(void)state;

	assert_true(mem_is_power_of_two(1));
	assert_true(mem_is_power_of_two((size_t)1 << (sizeof(size_t) * 8 - 1)));
	assert_false(mem_is_power_of_two(SIZE_MAX));
}

static void test_region_edges(void **state)
{
	const size_t page_size = mem_get_base_page_size();
	struct mem_region region = {0};

	(void)state;

	assert_int_equal(mem_region_alloc(NULL, page_size, page_size), -EINVAL);
	assert_int_equal(mem_region_alloc(&region, SIZE_MAX, page_size), -EOVERFLOW);
	assert_int_equal(mem_region_alloc(&region, SIZE_MAX - (page_size - 1) + 1, page_size),
			 -EOVERFLOW);
	/* Largest size that does not overflow: mmap() itself must fail. */
	assert_int_equal(mem_region_alloc(&region, SIZE_MAX - (page_size - 1), page_size), -ENOMEM);
	assert_null(region.addr);
	assert_int_equal(mem_region_alloc(&region, 1, page_size), 0);
	mem_region_free(&region);

	/* free of NULL / zeroed / already freed region is a no-op */
	mem_region_free(NULL);
	mem_region_free(&region);
	mem_pool_destroy(NULL);
}

static void test_pool_invalid_args_and_boundaries(void **state)
{
	const size_t page_size = mem_get_base_page_size();
	struct mem_pool_config cfg = {.num_rx_chunks = 1,
				      .chunk_size = 2048,
				      .chunk_alignment = 2048,
				      .page_size = page_size};
	struct mem_pool pool;

	(void)state;

	assert_int_equal(mem_pool_create(NULL, &cfg), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, NULL), -EINVAL);

	cfg.chunk_size = 0;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	/* no chunks at all */
	cfg = (struct mem_pool_config){
		.chunk_size = 2048, .chunk_alignment = 2048, .page_size = page_size};
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);

	/* Rx-only and Tx-only pools are accepted */
	cfg = (struct mem_pool_config){.num_rx_chunks = 3,
				       .chunk_size = 2048,
				       .chunk_alignment = 2048,
				       .page_size = page_size};
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.total_chunks, 3);
	mem_pool_destroy(&pool);
	cfg = (struct mem_pool_config){.num_tx_chunks = 3,
				       .chunk_size = 2048,
				       .chunk_alignment = 2048,
				       .page_size = page_size};
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.total_chunks, 3);
	mem_pool_destroy(&pool);

	/*
	 * chunk size boundaries: XDP_PACKET_HEADROOM leaves no data room and is rejected, the next
	 * power of 2 is accepted, so is a page
	 */
	cfg = (struct mem_pool_config){.num_rx_chunks = 1,
				       .chunk_size = XDP_PACKET_HEADROOM,
				       .chunk_alignment = XDP_PACKET_HEADROOM,
				       .page_size = page_size};
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	cfg.chunk_size = 2 * XDP_PACKET_HEADROOM;
	cfg.chunk_alignment = 2 * XDP_PACKET_HEADROOM;
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	mem_pool_destroy(&pool);
	cfg.chunk_size = page_size;
	cfg.chunk_alignment = page_size;
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	mem_pool_destroy(&pool);

	/* alignment: == chunk size accepted (stride = chunk), non power of 2 / < chunk rejected */
	cfg = (struct mem_pool_config){.num_rx_chunks = 2,
				       .chunk_size = 2048,
				       .chunk_alignment = 2048,
				       .page_size = page_size};
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, 2048);
	mem_pool_destroy(&pool);
	cfg.chunk_alignment = 3072;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	cfg.chunk_alignment = 1024;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	cfg.chunk_alignment = 0; /* required, there is no default */
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);

	/*
	 * headroom + XDP_PACKET_HEADROOM: no byte left for frame data is rejected, as is one
	 * beyond; the last byte of the chunk is still usable for frame data
	 */
	cfg = (struct mem_pool_config){.num_rx_chunks = 1,
				       .chunk_size = 2048,
				       .chunk_alignment = 2048,
				       .buffer_headroom = 2048 - XDP_PACKET_HEADROOM,
				       .tx_metadata_len = 16,
				       .page_size = page_size};
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	cfg.buffer_headroom = 2048;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	cfg.buffer_headroom = 2048 - XDP_PACKET_HEADROOM - 1;
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.data_offset, 2047);
	mem_pool_destroy(&pool);

	/* the Tx metadata has to fit into XDP_PACKET_HEADROOM, in front of the data */
	cfg.buffer_headroom = 100;
	cfg.tx_metadata_len = XDP_PACKET_HEADROOM;
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.data_offset, 100 + XDP_PACKET_HEADROOM);
	mem_pool_destroy(&pool);
	cfg.tx_metadata_len = XDP_PACKET_HEADROOM + 1;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
}

static void test_pool_overflow_and_alloc_failure(void **state)
{
	struct mem_pool_config cfg;
	struct mem_pool pool;

	(void)state;

#if SIZE_MAX == UINT64_MAX
	/* stride 512, page aligned region: product fits SIZE_MAX but its page round up does not */
	cfg = (struct mem_pool_config){.num_rx_chunks = SIZE_MAX / 512,
				       .chunk_size = 512,
				       .chunk_alignment = 512,
				       .page_size = mem_get_base_page_size()};
	assert_int_equal(mem_pool_create(&pool, &cfg), -EOVERFLOW);
	/* does not wrap, huge (4 PiB) -> mmap() fails */
	cfg = (struct mem_pool_config){.num_rx_chunks = (size_t)1 << 40,
				       .chunk_size = mem_get_base_page_size(),
				       .chunk_alignment = mem_get_base_page_size(),
				       .page_size = mem_get_base_page_size()};
	assert_int_equal(mem_pool_create(&pool, &cfg), -ENOMEM);
#else
	(void)cfg;
	(void)pool;
#endif
}

static void test_alloc_failures(void **state)
{
	const size_t page_size = mem_get_base_page_size();
	struct mem_pool_config cfg = {.num_rx_chunks = 2,
				      .chunk_size = 2048,
				      .chunk_alignment = 2048,
				      .page_size = page_size};
	struct mem_region region;
	struct mem_pool pool;

	(void)state;

	/* mmap() fails without setting errno: -ENOMEM, otherwise the errno, negated. */
	test_reset_mmap_stats();
	test_set_mmap_failure(0);
	assert_int_equal(mem_region_alloc(&region, page_size, page_size), -ENOMEM);
	assert_int_equal(mem_pool_create(&pool, &cfg), -ENOMEM);
	test_set_mmap_failure(EINVAL);
	assert_int_equal(mem_region_alloc(&region, page_size, page_size), -EINVAL);
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	test_set_mmap_failure(-1);
	assert_int_equal(test_mmap_stats()->mmap_calls, 4);
	assert_int_equal(test_mmap_stats()->mapped_bytes, 0);

	/* A failed allocation leaves nothing behind: the next one works. */
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	mem_pool_destroy(&pool);
	assert_int_equal(test_mmap_stats()->mapped_bytes, 0);
}

static void test_pool_layout_and_zeroed(void **state)
{
	struct mem_pool_config cfg = {.num_rx_chunks = 2,
				      .num_tx_chunks = 2,
				      .chunk_size = 2048,
				      .chunk_alignment = 2048,
				      .page_size = mem_get_base_page_size()};
	struct mem_pool pool;
	const unsigned char *p;
	size_t i;

	(void)state;

	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, 2048);
	assert_int_equal(pool.region.size % mem_get_base_page_size(), 0);
	assert_true(pool.region.size >= 4 * 2048);
	assert_ptr_equal(mem_pool_chunk_ptr(&pool, 3),
			 (unsigned char *)pool.region.addr + 3 * 2048);
	assert_int_equal(mem_pool_chunk_base(&pool, 3 * 2048 + 2047), 3 * 2048);
	assert_int_equal(mem_pool_chunk_base(&pool, 3 * 2048), 3 * 2048);
	p = pool.region.addr;
	for (i = 0; i < pool.region.size; i++)
		assert_int_equal(p[i], 0);
	mem_pool_destroy(&pool);
	assert_null(pool.region.addr);
}

static void test_pool_data_offsets(void **state)
{
	static const struct {
		size_t headroom, metadata;
	} tests[] = {
		/* no headroom, no metadata: frames start behind XDP_PACKET_HEADROOM */
		{0, 0},
		/* struct xsk_tx_metadata is 24 bytes (16 with older kernel headers) */
		{0, 24},
		{13, 24},
		{64, 24},
		{100, 16},
		{100, 0},
	};
	struct mem_pool_config cfg = {.num_rx_chunks = 1,
				      .num_tx_chunks = 1,
				      .chunk_size = 2048,
				      .chunk_alignment = 2048,
				      .page_size = mem_get_base_page_size()};
	struct mem_pool pool;
	size_t i;

	(void)state;

	for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		cfg.buffer_headroom = tests[i].headroom;
		cfg.tx_metadata_len = tests[i].metadata;

		/* The data starts at the same place on Rx and Tx, whatever the metadata. */
		assert_int_equal(mem_pool_create(&pool, &cfg), 0);
		assert_int_equal(pool.data_offset, tests[i].headroom + XDP_PACKET_HEADROOM);
		/* The metadata sits right in front of the frame, behind the buffer headroom. */
		assert_true(pool.data_offset - tests[i].metadata >= tests[i].headroom);
		mem_pool_destroy(&pool);
	}

	/* The same with strides above the chunk size. */
	cfg.chunk_alignment = 4096;
	cfg.buffer_headroom = 64;
	cfg.tx_metadata_len = 24;
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, 4096);
	assert_int_equal(pool.data_offset, 64 + XDP_PACKET_HEADROOM);
	mem_pool_destroy(&pool);
}

static void test_rx_metadata_fits_before_rx_data(void **state)
{
	static const size_t headrooms[] = {0, 64, 100, 512};
	struct mem_pool_config cfg = {
		.num_rx_chunks = 1,
		.num_tx_chunks = 1,
		.chunk_size = 4096,
		.chunk_alignment = 4096,
		.tx_metadata_len = 24,
		.page_size = mem_get_base_page_size(),
	};
	struct mem_pool pool;
	size_t i, rx_data, rx_meta;

	(void)state;

	/* The Rx metadata (written by the XDP program with bpf_xdp_adjust_meta()) is 24 bytes. */
	assert_int_equal(sizeof(struct xdp_meta), 24);

	for (i = 0; i < sizeof(headrooms) / sizeof(headrooms[0]); i++) {
		cfg.buffer_headroom = headrooms[i];
		assert_int_equal(mem_pool_create(&pool, &cfg), 0);

		/*
		 * On Rx the kernel places the frame XDP_PACKET_HEADROOM bytes behind the buffer
		 * headroom of the chunk; the XDP program puts its metadata right in front of it.
		 */
		rx_data = XDP_PACKET_HEADROOM + cfg.buffer_headroom;
		rx_meta = rx_data - sizeof(struct xdp_meta);
		assert_true(rx_meta >= cfg.buffer_headroom);

		/* Tx buffers have the same layout: the data starts at the same place. */
		assert_int_equal(pool.data_offset, rx_data);

		/*
		 * The mirror sends the received buffer back: its Tx metadata is written at the same
		 * place, over the Rx metadata, and has to stay out of the buffer headroom.
		 */
		assert_true(cfg.tx_metadata_len <= XDP_PACKET_HEADROOM);
		assert_true(rx_data - cfg.tx_metadata_len >= cfg.buffer_headroom);

		/* Frames of 128 bytes fit into the chunk. */
		assert_true(pool.data_offset + 128 <= cfg.chunk_size);
		mem_pool_destroy(&pool);
	}
}

static void test_pool_chunk_size_alignment_combinations(void **state)
{
	/* Chunk size and alignment combinations (valid on 4 KiB pages), Rx + Tx chunks. */
	static const struct {
		size_t chunk, alignment, stride;
	} tests[] = {
		{4096, 4096, 4096}, {2048, 2048, 2048}, {2048, 4096, 4096},
		{1024, 1024, 1024}, {512, 512, 512},
	};
	struct mem_pool pool;
	size_t i;

	(void)state;

	for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		const struct mem_pool_config cfg = {.num_rx_chunks = 5,
						    .num_tx_chunks = 3,
						    .chunk_size = tests[i].chunk,
						    .chunk_alignment = tests[i].alignment,
						    .page_size = mem_get_base_page_size()};
		size_t n;

		assert_int_equal(mem_pool_create(&pool, &cfg), 0);
		assert_int_equal(pool.chunk_stride, tests[i].stride);
		assert_int_equal(pool.total_chunks, 8);
		assert_int_equal((uintptr_t)pool.region.addr % mem_get_base_page_size(), 0);
		assert_true(pool.region.size >= 8 * tests[i].stride);

		for (n = 0; n < 8; n++) {
			unsigned char *chunk = mem_pool_chunk_ptr(&pool, n);

			assert_int_equal(mem_pool_chunk_offset(&pool, n), n * tests[i].stride);
			assert_ptr_equal(chunk,
					 (unsigned char *)pool.region.addr + n * tests[i].stride);
			/* Any address inside the chunk or its padding maps back to the chunk base.
			 */
			assert_int_equal(mem_pool_chunk_base(&pool, n * tests[i].stride),
					 n * tests[i].stride);
			assert_int_equal(mem_pool_chunk_base(&pool, n * tests[i].stride +
									    tests[i].chunk - 1),
					 n * tests[i].stride);
			assert_int_equal(mem_pool_chunk_base(&pool, (n + 1) * tests[i].stride - 1),
					 n * tests[i].stride);
		}
		mem_pool_destroy(&pool);
	}
}

static void test_pool_simulated_page_sizes(void **state)
{
	static const long page_sizes[] = {4096, 16384, 65536};
	struct mem_pool pool;
	struct mem_region region;
	size_t i;

	(void)state;

	for (i = 0; i < sizeof(page_sizes) / sizeof(page_sizes[0]); i++) {
		const size_t page = page_sizes[i];
		struct mem_pool_config cfg = {
			.num_rx_chunks = 3, .num_tx_chunks = 2, .page_size = page};

		test_set_page_size(page_sizes[i]);
		assert_int_equal(mem_get_base_page_size(), page);

		/* A chunk of a page is the largest accepted one, two pages are rejected. */
		cfg.chunk_size = page;
		cfg.chunk_alignment = page;
		assert_int_equal(mem_pool_create(&pool, &cfg), 0);
		assert_int_equal(pool.chunk_stride, page);
		assert_int_equal((uintptr_t)pool.region.addr % page, 0);
		assert_int_equal(pool.region.size, 5 * page);
		mem_pool_destroy(&pool);
		cfg.chunk_size = page * 2;
		cfg.chunk_alignment = page * 2;
		assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);

		/* Smaller chunks aligned to the page size use a page each. */
		cfg.chunk_size = 2048;
		cfg.chunk_alignment = page;
		assert_int_equal(mem_pool_create(&pool, &cfg), 0);
		assert_int_equal(pool.chunk_stride, page);
		mem_pool_destroy(&pool);
		cfg.chunk_alignment = 2048;
		assert_int_equal(mem_pool_create(&pool, &cfg), 0);
		assert_int_equal(pool.chunk_stride, 2048);
		assert_int_equal(pool.region.size, (5 * 2048 + page - 1) / page * page);
		mem_pool_destroy(&pool);

		/* The alignment is not above the page size: the region is aligned to the page. */
		cfg.chunk_size = page;
		cfg.chunk_alignment = page * 2;
		assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);

		/* Regions are aligned to the page size. */
		assert_int_equal(mem_region_alloc(&region, 1, page), 0);
		assert_int_equal((uintptr_t)region.addr % page, 0);
		assert_int_equal(region.size, page);
		mem_region_free(&region);
	}

	test_set_page_size(0);
	assert_int_equal(mem_get_base_page_size(), (size_t)sysconf(_SC_PAGE_SIZE));
}

/* ------------------------------------------------------------------------- */
/* Page size of the backing memory                                           */
/* ------------------------------------------------------------------------- */

#define SZ_2M ((size_t)2 << 20)
#define SZ_1G ((size_t)1 << 30)

/* The huge page sizes of a system with 2 MiB and 1 GiB pages, as listed in sysfs. */
static const size_t huge_sizes[] = {SZ_2M, SZ_1G};

static int page_size_setup(void **state)
{
	(void)state;

	test_set_huge_page_sizes(huge_sizes, 2);

	return 0;
}

static int page_size_teardown(void **state)
{
	(void)state;

	test_set_page_size(0);
	test_set_mmap_failure(-1);
	test_set_madvise_failure(-1);
	test_set_simulate_hugetlb(false);
	test_set_huge_page_sizes(NULL, 0);
	test_set_huge_page_dir_missing(false);
	test_reset_mmap_stats();

	return 0;
}

static void test_page_size_supported(void **state)
{
	const size_t page = mem_get_base_page_size();
	struct mem_pool_config cfg = {
		.num_rx_chunks = 2, .chunk_size = 2048, .chunk_alignment = 2048};
	struct mem_region region;
	size_t sizes[MEM_MAX_PAGE_SIZES];
	struct mem_pool pool;

	(void)state;

	/* The base page size and the huge page sizes in sysfs, nothing else. */
	assert_true(mem_page_size_is_supported(page));
	assert_true(mem_page_size_is_supported(SZ_2M));
	assert_true(mem_page_size_is_supported(SZ_1G));
	assert_false(mem_page_size_is_supported(0));
	assert_false(mem_page_size_is_supported(page / 2));
	assert_false(mem_page_size_is_supported(page + 1));
	assert_false(mem_page_size_is_supported(page * 2));
	assert_false(mem_page_size_is_supported(page * 16));
	assert_false(mem_page_size_is_supported(SZ_2M * 2));
	assert_false(mem_page_size_is_supported(3 * SZ_2M / 2));
	assert_false(mem_page_size_is_supported(SZ_1G * 2));

	assert_false(mem_page_size_is_huge(page));
	assert_true(mem_page_size_is_huge(SZ_2M));

	/* The list starts with the base page size and is sorted. */
	assert_int_equal(mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES), 3);
	assert_int_equal(sizes[0], page);
	assert_int_equal(sizes[1], SZ_2M);
	assert_int_equal(sizes[2], SZ_1G);
	assert_int_equal(mem_get_supported_page_sizes(sizes, 2), 2);
	assert_int_equal(mem_get_supported_page_sizes(sizes, 0), 0);

	/* A system with 2 MiB pages only. */
	test_set_huge_page_sizes(huge_sizes, 1);
	assert_false(mem_page_size_is_supported(SZ_1G));
	assert_int_equal(mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES), 2);

	/* No huge pages at all (no sysfs entries): only the base page size. */
	test_set_huge_page_sizes(huge_sizes, 0);
	assert_false(mem_page_size_is_supported(SZ_2M));
	assert_int_equal(mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES), 1);
	test_set_huge_page_sizes(huge_sizes, 2);

	/* An unsupported page size is refused before anything is mapped. */
	test_reset_mmap_stats();
	assert_int_equal(mem_region_alloc(&region, page, 0), -EINVAL);
	assert_int_equal(mem_region_alloc(&region, page, page / 2), -EINVAL);
	assert_int_equal(mem_region_alloc(&region, page, page + 1), -EINVAL);
	assert_int_equal(mem_region_alloc(&region, page, SZ_2M * 2), -EINVAL);
	/* A huge page size the kernel lists is accepted: it fails further on, not here. */
	assert_true(mem_page_size_is_supported(SZ_2M));
	cfg.page_size = 0;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	cfg.page_size = page * 2;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);
	assert_int_equal(test_mmap_stats()->mmap_calls, 0);
}

/*
 * The sizes come from the listing of MEM_HUGEPAGES_SYSFS: in whatever order the kernel lists
 * them, whatever their size, and only those that are huge page sizes.
 */
static void test_page_size_supported_listing(void **state)
{
	const size_t page = mem_get_base_page_size();
	size_t sizes[MEM_MAX_PAGE_SIZES];

	(void)state;

#if SIZE_MAX == UINT64_MAX
	/* Unsorted listing, with a size beyond 1 GiB: the result is sorted. */
	{
		static const size_t unsorted[] = {SZ_1G, (size_t)16 << 30, SZ_2M};

		test_set_huge_page_sizes(unsorted, 3);
		assert_int_equal(mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES), 4);
		assert_int_equal(sizes[0], page);
		assert_int_equal(sizes[1], SZ_2M);
		assert_int_equal(sizes[2], SZ_1G);
		assert_int_equal(sizes[3], (size_t)16 << 30);
		assert_true(mem_page_size_is_supported((size_t)16 << 30));
		assert_false(mem_page_size_is_supported((size_t)32 << 30));

		/* A full array keeps the smallest sizes, whatever the listing order is. */
		assert_int_equal(mem_get_supported_page_sizes(sizes, 3), 3);
		assert_int_equal(sizes[1], SZ_2M);
		assert_int_equal(sizes[2], SZ_1G);
		assert_int_equal(mem_get_supported_page_sizes(sizes, 2), 2);
		assert_int_equal(sizes[1], SZ_2M);
		assert_int_equal(mem_get_supported_page_sizes(sizes, 1), 1);
		assert_int_equal(sizes[0], page);
		assert_int_equal(mem_get_supported_page_sizes(sizes, 0), 0);
	}
#endif

	/* A kernel without huge page support has no listing: only the base page size. */
	test_set_huge_page_dir_missing(true);
	assert_int_equal(mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES), 1);
	assert_int_equal(sizes[0], page);
	test_set_huge_page_dir_missing(false);

	/* A size listed twice counts once. */
	{
		const size_t twice[] = {SZ_2M, SZ_1G, SZ_2M};

		test_set_huge_page_sizes(twice, 3);
		assert_int_equal(mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES), 3);
		assert_int_equal(sizes[0], page);
		assert_int_equal(sizes[1], SZ_2M);
		assert_int_equal(sizes[2], SZ_1G);
	}
}

static void test_page_size_on_real_system(void **state)
{
	size_t sizes[MEM_MAX_PAGE_SIZES], n, i;

	(void)state;

	/* Whatever the system has: the base page size first, all of them supported. */
	n = mem_get_supported_page_sizes(sizes, MEM_MAX_PAGE_SIZES);
	assert_true(n >= 1);
	assert_int_equal(sizes[0], mem_get_base_page_size());
	for (i = 0; i < n; i++) {
		assert_true(mem_page_size_is_supported(sizes[i]));
		if (i)
			assert_true(sizes[i] > sizes[i - 1]);
	}
}

static void test_format_size(void **state)
{
	static const struct {
		size_t size;
		const char *s;
	} tests[] = {
		{0, "0"},
		{1, "1"},
		{1000, "1000"},
		{1023, "1023"},
		{1024, "1KiB"},
		{1536, "1536"},
		{4096, "4KiB"},
		{SZ_2M - 1024, "2047KiB"},
		{SZ_2M, "2MiB"},
		{SZ_2M + 4096, "2052KiB"},
		{SZ_1G, "1GiB"},
		{SZ_1G + SZ_2M, "1026MiB"},
		{3 * SZ_1G, "3GiB"},
	};
	char buf[32];

	(void)state;

	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		int len = mem_format_size(tests[i].size, buf, sizeof(buf));

		assert_string_equal(buf, tests[i].s);
		assert_int_equal(len, strlen(tests[i].s));
	}
}

static void test_base_pages_exclude_thp(void **state)
{
	const size_t page = mem_get_base_page_size();
	const struct test_mmap_stats *st = test_mmap_stats();
	struct mem_region region;

	(void)state;

	test_reset_mmap_stats();
	assert_int_equal(mem_region_alloc(&region, 3 * page + 1, page), 0);
	assert_int_equal(region.size, 4 * page);

	/* An anonymous mapping of base pages, which THP must not touch. */
	assert_int_equal(st->mmap_calls, 1);
	assert_int_equal(st->last_mmap_flags, MAP_PRIVATE | MAP_ANONYMOUS);
	assert_int_equal(st->madvise_calls, 1);
	assert_int_equal(st->last_madvise_advice, MADV_NOHUGEPAGE);
	assert_ptr_equal(st->last_madvise_addr, region.addr);
	assert_int_equal(st->last_madvise_len, region.size);

	mem_region_free(&region);
	assert_int_equal(st->mapped_bytes, 0);
	assert_null(region.addr);
}

static void test_base_pages_madvise_errors(void **state)
{
	const size_t page = mem_get_base_page_size();
	const struct test_mmap_stats *st = test_mmap_stats();
	struct mem_region region;

	(void)state;

	/* EINVAL: a kernel without THP has base pages only, which is what is asked for. */
	test_reset_mmap_stats();
	test_set_madvise_failure(EINVAL);
	assert_int_equal(mem_region_alloc(&region, page, page), 0);
	assert_non_null(region.addr);
	mem_region_free(&region);
	assert_int_equal(st->mapped_bytes, 0);

	/* Any other error: base pages are not guaranteed, nothing is left mapped. */
	test_set_madvise_failure(EAGAIN);
	assert_int_equal(mem_region_alloc(&region, page, page), -EAGAIN);
	test_set_madvise_failure(ENOMEM);
	assert_int_equal(mem_region_alloc(&region, page, page), -ENOMEM);
	assert_int_equal(st->mapped_bytes, 0);
}

static void test_huge_pages_mapping(void **state)
{
	const struct test_mmap_stats *st = test_mmap_stats();
	struct mem_region region;

	(void)state;

	test_set_simulate_hugetlb(true);
	test_reset_mmap_stats();

	/* hugetlbfs pages of exactly the requested size, rounded up to whole huge pages. */
	assert_int_equal(mem_region_alloc(&region, SZ_2M + 1, SZ_2M), 0);
	assert_int_equal(st->last_mmap_flags, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB |
						      (21 << HUGETLB_FLAG_ENCODE_SHIFT));
	assert_int_equal(st->last_mmap_len, 2 * SZ_2M);
	assert_int_equal(region.size, 2 * SZ_2M);
	assert_int_equal((uintptr_t)region.addr % SZ_2M, 0);
	/* Huge pages need no THP advice, and the whole region is pre-faulted (zeroed). */
	assert_int_equal(st->madvise_calls, 0);
	assert_int_equal(((unsigned char *)region.addr)[region.size - 1], 0);
	mem_region_free(&region);
	assert_int_equal(st->mapped_bytes, 0);

	/* 1 GiB pages: only the request is checked, nothing that large is mapped here. */
	test_set_mmap_failure(ENOMEM);
	assert_int_equal(mem_region_alloc(&region, SZ_2M, SZ_1G), -ENOMEM);
	assert_int_equal(st->last_mmap_flags, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB |
						      (30 << HUGETLB_FLAG_ENCODE_SHIFT));
	assert_int_equal(st->last_mmap_len, SZ_1G);
	assert_null(region.addr);
	assert_int_equal(st->mapped_bytes, 0);
}

static void test_huge_pages_errors(void **state)
{
	const struct test_mmap_stats *st = test_mmap_stats();
	struct mem_region region = {0};

	(void)state;

	/* The pool is too small (ENOMEM) or the size is not supported (EINVAL): passed on. */
	test_reset_mmap_stats();
	test_set_mmap_failure(ENOMEM);
	assert_int_equal(mem_region_alloc(&region, SZ_2M, SZ_2M), -ENOMEM);
	test_set_mmap_failure(EINVAL);
	assert_int_equal(mem_region_alloc(&region, SZ_2M, SZ_2M), -EINVAL);
	assert_null(region.addr);
	assert_int_equal(st->mapped_bytes, 0);
	assert_int_equal(st->madvise_calls, 0);
}

static void test_pool_on_huge_pages(void **state)
{
	const size_t page = mem_get_base_page_size();
	const struct test_mmap_stats *st = test_mmap_stats();
	struct mem_pool_config cfg = {.num_rx_chunks = 4096,
				      .num_tx_chunks = 4096,
				      .chunk_size = page,
				      .chunk_alignment = page,
				      .page_size = SZ_2M};
	struct mem_pool pool;

	(void)state;

	test_set_simulate_hugetlb(true);
	test_reset_mmap_stats();

	/* 8192 chunks of a page on 2 MiB pages: the same geometry as on base pages. */
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, page);
	assert_int_equal(pool.total_chunks, 8192);
	assert_int_equal(pool.cfg.page_size, SZ_2M);
	assert_int_equal(pool.region.size, MEM_ALIGN_UP(8192 * page, SZ_2M));
	assert_int_equal((uintptr_t)pool.region.addr % SZ_2M, 0);
	assert_int_equal(mem_pool_chunk_offset(&pool, 8191), 8191 * page);
	mem_pool_destroy(&pool);
	assert_int_equal(st->mapped_bytes, 0);

	/* A small pool still takes a whole huge page. */
	cfg = (struct mem_pool_config){.num_rx_chunks = 8,
				       .num_tx_chunks = 8,
				       .chunk_size = 2048,
				       .chunk_alignment = 2048,
				       .page_size = SZ_2M};
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, 2048);
	assert_int_equal(pool.region.size, SZ_2M);
	mem_pool_destroy(&pool);

	/* Chunks stay limited to the base page, also on huge pages (kernel limit of AF_XDP). */
	cfg.chunk_size = page * 2;
	cfg.chunk_alignment = page * 2;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);

	/* A chunk alignment up to the huge page size is accepted, one above it is not. */
	cfg.chunk_size = page;
	cfg.chunk_alignment = SZ_2M;
	assert_int_equal(mem_pool_create(&pool, &cfg), 0);
	assert_int_equal(pool.chunk_stride, SZ_2M);
	assert_int_equal(pool.region.size, 16 * SZ_2M);
	assert_int_equal((uintptr_t)pool.region.addr % SZ_2M, 0);
	mem_pool_destroy(&pool);
	assert_int_equal(st->mapped_bytes, 0);
	cfg.chunk_alignment = SZ_2M * 2;
	assert_int_equal(mem_pool_create(&pool, &cfg), -EINVAL);

	/* A failing huge page allocation leaves the pool untouched. */
	cfg.chunk_size = 2048;
	cfg.chunk_alignment = 2048;
	test_set_mmap_failure(ENOMEM);
	assert_int_equal(mem_pool_create(&pool, &cfg), -ENOMEM);
	assert_int_equal(st->mapped_bytes, 0);
}

/* Value of a field (e.g. "KernelPageSize") of the mapping containing addr in /proc/self/smaps. */
static long smaps_field(const void *addr, const char *field)
{
	const size_t field_len = strlen(field);
	bool in_mapping = false;
	char line[256];
	long value = -1;
	FILE *f;

	f = fopen("/proc/self/smaps", "r");
	if (!f)
		return -1;

	while (fgets(line, sizeof(line), f)) {
		unsigned long start, end;

		if (sscanf(line, "%lx-%lx ", &start, &end) == 2) {
			if (in_mapping)
				break;
			in_mapping = (uintptr_t)addr >= start && (uintptr_t)addr < end;
			continue;
		}

		if (in_mapping && !strncmp(line, field, field_len) && line[field_len] == ':') {
			if (sscanf(line + field_len + 1, "%ld", &value) != 1)
				value = -1;
			break;
		}
	}

	fclose(f);
	return value;
}

static long read_long_file(const char *path)
{
	long value = -1;
	FILE *f;

	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%ld", &value) != 1)
		value = -1;
	fclose(f);

	return value;
}

/* The real kernel: base pages are excluded from THP, whatever the system policy is. */
static void test_real_base_pages(void **state)
{
	const size_t page = mem_get_base_page_size();
	struct mem_region region;
	long eligible;

	(void)state;

	/* Large enough to hold 2 MiB aligned ranges, so THP would apply if the mapping were
	 * eligible. */
	assert_int_equal(mem_region_alloc(&region, 4 * SZ_2M, page), 0);
	assert_int_equal(smaps_field(region.addr, "KernelPageSize"), (long)(page / 1024));
	assert_int_equal(smaps_field(region.addr, "AnonHugePages"), 0);
	eligible = smaps_field(region.addr, "THPeligible");
	if (eligible >= 0)
		assert_int_equal(eligible, 0);
	mem_region_free(&region);
}

/* The real kernel: 2 MiB hugetlbfs pages, if the system has some free. */
static void test_real_huge_pages(void **state)
{
	static const char free_path[] = "/sys/kernel/mm/hugepages/hugepages-2048kB/free_hugepages";
	struct mem_region region;
	long free_before;

	(void)state;

	free_before = read_long_file(free_path);
	if (free_before < 2) {
		print_message("[  SKIP    ] needs 2 free huge pages of 2 MiB (%s)\n", free_path);
		skip();
	}

	assert_int_equal(mem_region_alloc(&region, 2 * SZ_2M, SZ_2M), 0);
	assert_int_equal((uintptr_t)region.addr % SZ_2M, 0);
	assert_int_equal(smaps_field(region.addr, "KernelPageSize"), 2048);
	/* Pre-faulted: the pages are taken from the pool now, not on first use. */
	assert_int_equal(read_long_file(free_path), free_before - 2);
	mem_region_free(&region);
	assert_int_equal(read_long_file(free_path), free_before);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_pow2_helpers),
		cmocka_unit_test(test_region_page_rounding),
		cmocka_unit_test(test_pool_chunk_alignment_no_page_crossing),
		cmocka_unit_test(test_pool_rejects_invalid_params),
		cmocka_unit_test(test_pow2_edges),
		cmocka_unit_test(test_region_edges),
		cmocka_unit_test(test_pool_invalid_args_and_boundaries),
		cmocka_unit_test(test_pool_overflow_and_alloc_failure),
		cmocka_unit_test(test_alloc_failures),
		cmocka_unit_test(test_pool_layout_and_zeroed),
		cmocka_unit_test(test_pool_data_offsets),
		cmocka_unit_test(test_rx_metadata_fits_before_rx_data),
		cmocka_unit_test(test_pool_chunk_size_alignment_combinations),
		cmocka_unit_test(test_pool_simulated_page_sizes),
		cmocka_unit_test_setup_teardown(test_page_size_supported, page_size_setup,
						page_size_teardown),
		cmocka_unit_test_setup_teardown(test_page_size_supported_listing, page_size_setup,
						page_size_teardown),
		cmocka_unit_test(test_page_size_on_real_system),
		cmocka_unit_test(test_format_size),
		cmocka_unit_test_setup_teardown(test_base_pages_exclude_thp, page_size_setup,
						page_size_teardown),
		cmocka_unit_test_setup_teardown(test_base_pages_madvise_errors, page_size_setup,
						page_size_teardown),
		cmocka_unit_test_setup_teardown(test_huge_pages_mapping, page_size_setup,
						page_size_teardown),
		cmocka_unit_test_setup_teardown(test_huge_pages_errors, page_size_setup,
						page_size_teardown),
		cmocka_unit_test_setup_teardown(test_pool_on_huge_pages, page_size_setup,
						page_size_teardown),
		/* The real kernel and its sysfs. */
		cmocka_unit_test_teardown(test_real_base_pages, page_size_teardown),
		cmocka_unit_test_teardown(test_real_huge_pages, page_size_teardown),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
