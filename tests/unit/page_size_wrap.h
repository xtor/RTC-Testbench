/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (C) 2026 Intel Corporation
 * Author Hector Blanco Alcaine <hector.blanco.alcaine@intel.com>
 *
 * Lets a unit test pretend that the system uses another page size, make the mapping of a memory
 * region fail and observe the mappings. The test binary is linked with -Wl,--wrap=sysconf
 * -Wl,--wrap=mmap -Wl,--wrap=munmap -Wl,--wrap=madvise, so the sysconf(_SC_PAGE_SIZE) in
 * mem_get_base_page_size() and the mmap(), munmap() and madvise() calls in mem.c end up in the
 * wrappers.
 */

#ifndef _PAGE_SIZE_WRAP_H_
#define _PAGE_SIZE_WRAP_H_

#include <stddef.h>

/*
 * Use a simulated base page size (in bytes), 0 restores the real one. Mappings are then aligned to
 * the simulated page size, as the kernel would do.
 */
void test_set_page_size(long page_size);

/*
 * Make mmap() fail with MAP_FAILED and errno set to err (0: errno is left at 0), -1 restores it.
 * The call is still recorded.
 */
void test_set_mmap_failure(int err);

/* Make madvise() fail with errno set to err, -1 restores it. */
void test_set_madvise_failure(int err);

struct test_mmap_stats {
	int mmap_calls;
	int last_mmap_flags;
	size_t last_mmap_len;
	int madvise_calls;
	int last_madvise_advice;
	void *last_madvise_addr;
	size_t last_madvise_len;
	/* Bytes mapped through the wrapper and not unmapped yet: 0 means nothing leaked. */
	long long mapped_bytes;
};

const struct test_mmap_stats *test_mmap_stats(void);
void test_reset_mmap_stats(void);

#endif /* _PAGE_SIZE_WRAP_H_ */
