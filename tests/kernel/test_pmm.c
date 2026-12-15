// SPDX-License-Identifier: MIT
/*
 * Physical memory manager tests, run against the real machine's memory.
 */
#include <arch/paging.h>
#include <arch/setjmp.h>
#include <core/boot.h>
#include <core/ktest.h>
#include <core/panic.h>
#include <mm/mm.h>
#include <mm/pmm.h>

static bool in_usable_ram(u64 phys, u64 len)
{
    usize n;
    const struct mem_region *r = mm_regions(&n);

    for (usize i = 0; i < n; i++) {
        if (r[i].type == E820_USABLE && r[i].base <= phys && phys + len <= r[i].end)
            return true;
    }
    return false;
}

/* True if [p, p + len) overlaps the initrd the loader left (reserved even if unused). */
static bool overlaps_initrd(u64 p, u64 len)
{
    const struct boot_info *bi = boot_info_get();

    return bi->initrd_size && p < bi->initrd_phys + bi->initrd_size && p + len > bi->initrd_phys;
}

KTEST(pmm_is_consistent_after_init)
{
    const char *why = NULL;

    KEXPECT_EQ(pmm_verify(&why), 0);
}

/* All of it below the direct-map limit, that is: the PMM must not hand out frames above it. */
KTEST(pmm_manages_nearly_all_usable_ram)
{
    struct pmm_stats st;
    usize n;
    const struct mem_region *r = mm_regions(&n);
    u64 usable = 0;

    for (usize i = 0; i < n; i++) {
        if (r[i].type == E820_USABLE && r[i].base < HHDM_SIZE)
            usable += MIN(r[i].end, HHDM_SIZE) - r[i].base;
    }
    pmm_get_stats(&st);
    u64 managed = st.managed_frames * PAGE_SIZE;
    const struct boot_info *bi = boot_info_get();
    u64 overhead = PMM_LOW_RESERVED_END + (bi->kernel_phys_end - bi->kernel_phys_start) +
                   st.metadata_bytes + ALIGN_UP(bi->initrd_size, PAGE_SIZE);

    KEXPECT(managed <= usable);
    KEXPECT(managed + overhead + 2 * PAGE_SIZE >= usable); /* only the known reservations */
    KEXPECT(st.free_frames <= st.managed_frames);
}

KTEST(pmm_allocations_avoid_reserved_memory)
{
    const struct boot_info *bi = boot_info_get();

    for (unsigned order = 0; order <= 4; order++) {
        u64 p = pmm_alloc_pages(order);
        u64 len = PAGE_SIZE << order;

        KEXPECT(p != PMM_ALLOC_FAILED);
        KEXPECT(IS_ALIGNED(p, len));
        KEXPECT(p >= PMM_LOW_RESERVED_END);
        KEXPECT(p + len <= bi->kernel_phys_start || p >= bi->kernel_phys_end);
        KEXPECT(!overlaps_initrd(p, len));
        KEXPECT(in_usable_ram(p, len));
        pmm_free_pages(p, order);
    }
}

/*
 * Drain the allocator page by page, threading a list through the pages
 * themselves (which also proves each one is real, writable RAM), then give
 * everything back and require the exact starting state. No page handed
 * out may lie in the initrd.
 */
KTEST(pmm_exhaust_and_restore)
{
    struct pmm_stats before, drained, after;
    u64 head = 0, count = 0, overlapping = 0;
    const char *why = NULL;

    pmm_get_stats(&before);
    for (;;) {
        u64 p = pmm_alloc_page();

        if (p == PMM_ALLOC_FAILED)
            break;
        if (overlaps_initrd(p, PAGE_SIZE))
            overlapping++;
        *(volatile u64 *)phys_to_virt(p) = head;
        head = p;
        count++;
    }
    pmm_get_stats(&drained);
    KEXPECT_EQ(count, before.free_frames);
    KEXPECT_EQ(drained.free_frames, 0);
    KEXPECT_EQ(overlapping, 0); /* not one free frame lies in the initrd */

    while (head != 0) {
        u64 next = *(volatile u64 *)phys_to_virt(head);

        pmm_free_page(head);
        head = next;
    }
    pmm_get_stats(&after);
    KEXPECT_EQ(after.free_frames, before.free_frames);
    KEXPECT_EQ(pmm_verify(&why), 0);
}

KTEST(pmm_double_free_panics)
{
    struct kjmp_buf jb;
    struct panic_expectation e;
    u64 p = pmm_alloc_page();

    KEXPECT(p != PMM_ALLOC_FAILED);
    pmm_free_page(p);
    panic_expect(&e, &jb);
    if (ksetjmp(&jb) == 0)
        pmm_free_page(p);
    panic_expect_clear();
    KEXPECT(e.hit);
}

/* Sharing an order-0 frame: the last unref frees it, the others only drop a count. */
KTEST(pmm_refcounts_share_one_frame)
{
    struct pmm_stats before, after;
    u64 p = pmm_alloc_page();

    pmm_get_stats(&before);
    KEXPECT(p != PMM_ALLOC_FAILED);
    KEXPECT_EQ(pmm_page_ref(p), p);
    *(volatile u64 *)phys_to_virt(p) = 0x1234;
    pmm_page_unref(p); /* one owner left: the frame stays */
    KEXPECT_EQ(pmm_block_order(p), 0);
    KEXPECT_EQ(*(volatile u64 *)phys_to_virt(p), 0x1234);
    pmm_page_unref(p);
    KEXPECT_EQ(pmm_block_order(p), -1);
    pmm_get_stats(&after);
    KEXPECT_EQ(after.free_frames, before.free_frames + 1);
}

/* pmm_free_page() must not pull a frame out from under its other owners. */
KTEST(pmm_free_of_a_shared_frame_panics)
{
    struct kjmp_buf jb;
    struct panic_expectation e;
    u64 p = pmm_alloc_page();

    KEXPECT(p != PMM_ALLOC_FAILED);
    pmm_page_ref(p);
    panic_expect(&e, &jb);
    if (ksetjmp(&jb) == 0)
        pmm_free_page(p);
    panic_expect_clear();
    KEXPECT(e.hit);
    KEXPECT_EQ(pmm_block_order(p), 0); /* the frame is still there */
    pmm_page_unref(p);
    pmm_page_unref(p);
    KEXPECT_EQ(pmm_block_order(p), -1);
}

/* And an unref must be for a frame the caller actually owns. */
KTEST(pmm_unref_of_an_unowned_frame_panics)
{
    struct kjmp_buf jb;
    struct panic_expectation e;

    panic_expect(&e, &jb);
    if (ksetjmp(&jb) == 0)
        pmm_page_unref(0);
    panic_expect_clear();
    KEXPECT(e.hit);
}
