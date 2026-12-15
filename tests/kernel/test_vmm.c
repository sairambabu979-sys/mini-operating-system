// SPDX-License-Identifier: MIT
/*
 * Virtual memory tests. Protections are verified by attempting the
 * forbidden access and checking the resulting #PF in detail.
 */
#include <arch/cpu.h>
#include <arch/cpuid.h>
#include <arch/extable.h>
#include <arch/irqflags.h>
#include <arch/msr.h>
#include <arch/paging.h>
#include <arch/setjmp.h>
#include <arch/trap.h>
#include <core/boot.h>
#include <core/ktest.h>
#include <core/panic.h>
#include <core/preempt.h>
#include <core/sections.h>
#include <lib/errno.h>
#include <lib/string.h>
#include <mm/pmm.h>
#include <mm/vmalloc.h>
#include <mm/vmm.h>

/* Attempts an 8-byte write at addr. Returns the trap record. */
static struct trap_expectation try_write(uptr addr)
{
    struct trap_expectation e;

    trap_expect(&e, VEC_PAGE_FAULT, NULL);
    __asm__ volatile("1: movq %[v], (%[p])\n2:\n" EXTABLE_ENTRY(1b, 2b)
                     :
                     : [v] "r"(0x5A5Aull), [p] "r"(addr)
                     : "memory");
    trap_expect_clear();
    return e;
}

static struct trap_expectation try_read(uptr addr)
{
    struct trap_expectation e;
    u64 v = 0;

    trap_expect(&e, VEC_PAGE_FAULT, NULL);
    __asm__ volatile("1: movq (%[p]), %[v]\n2:\n" EXTABLE_ENTRY(1b, 2b)
                     : [v] "+r"(v)
                     : [p] "r"(addr)
                     : "memory");
    trap_expect_clear();
    return e;
}

/* Calls code at addr; a fault there (instruction fetch) resumes via longjmp. */
static struct trap_expectation try_execute(uptr addr)
{
    struct kjmp_buf jb;
    struct trap_expectation e;

    trap_expect(&e, VEC_PAGE_FAULT, &jb);
    if (ksetjmp(&jb) == 0)
        ((void (*)(void))addr)();
    trap_expect_clear();
    return e;
}

static int __attribute__((noinline)) answer(void)
{
    return 42;
}

static const u64 rodata_word = 0x1122334455667788ull;
static u64 data_word = 1;
static u8 data_code[16] = {0xC3}; /* ret */

KTEST(cpu_protection_features_are_enabled)
{
    const struct cpu_features *cpu = cpu_features();

    KEXPECT(read_cr0() & CR0_WP);
    KEXPECT(rdmsr(MSR_EFER) & EFER_NXE);
    KEXPECT_EQ(!!(read_cr4() & CR4_SMEP), cpu->smep);
    KEXPECT_EQ(!!(read_cr4() & CR4_SMAP), cpu->smap);
    KEXPECT_EQ(read_cr3(), vmm_kernel_space()->pml4_phys);
}

KTEST(kernel_text_is_read_only)
{
    struct trap_expectation e = try_write((uptr)&answer);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.error_code, PF_PRESENT | PF_WRITE);
    KEXPECT_EQ(e.cr2, (uptr)&answer);
    KEXPECT_EQ(answer(), 42); /* and still intact */
}

KTEST(kernel_rodata_is_read_only)
{
    struct trap_expectation e = try_write((uptr)&rodata_word);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.error_code, PF_PRESENT | PF_WRITE);
    KEXPECT_EQ(rodata_word, 0x1122334455667788ull);
}

KTEST(kernel_data_is_not_executable)
{
    struct trap_expectation e = try_execute((uptr)data_code);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.error_code, PF_PRESENT | PF_INSTR);
    KEXPECT_EQ(e.cr2, (uptr)data_code);
}

KTEST(direct_map_is_not_executable)
{
    uptr alias = (uptr)phys_to_virt((uptr)&answer - KERNEL_VMA);
    struct trap_expectation e = try_execute(alias);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.error_code, PF_PRESENT | PF_INSTR);
}

KTEST(direct_map_alias_of_kernel_image_is_read_only)
{
    /* Writing .data through the kernel image is fine; through the alias it is not. */
    uptr slide = boot_info_get()->kernel_phys_start - ((uptr)__kernel_start - KERNEL_VMA);
    uptr alias = (uptr)phys_to_virt((uptr)&data_word - KERNEL_VMA + slide);
    struct trap_expectation e = try_write(alias);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.error_code, PF_PRESENT | PF_WRITE);
    data_word = 2;
    KEXPECT_EQ(*(volatile u64 *)alias, 2); /* same frame, readable */
}

KTEST(null_and_old_identity_map_are_unmapped)
{
    struct trap_expectation e = try_read(0);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.cr2, 0);
    KEXPECT_EQ(e.error_code, 0); /* not present */
    e = try_read(0x100000);      /* the bootloader's identity map is gone */
    KEXPECT(e.hit);
    KEXPECT_EQ(e.error_code, 0);
}

KTEST(translate_reports_section_permissions)
{
    u64 pa, pte;
    struct address_space *as = vmm_kernel_space();
    uptr slide = boot_info_get()->kernel_phys_start - ((uptr)__kernel_start - KERNEL_VMA);

    KEXPECT(vmm_translate(as, (uptr)&answer, &pa, &pte));
    KEXPECT_EQ(pa, (uptr)&answer - KERNEL_VMA + slide);
    KEXPECT(!(pte & PTE_WRITE) && !(pte & PTE_NX));
    KEXPECT(vmm_translate(as, (uptr)&rodata_word, &pa, &pte));
    KEXPECT(!(pte & PTE_WRITE) && (pte & PTE_NX));
    KEXPECT(vmm_translate(as, (uptr)&data_word, &pa, &pte));
    KEXPECT((pte & PTE_WRITE) && (pte & PTE_NX));
    KEXPECT(!vmm_translate(as, 0, &pa, &pte));
}

KTEST(kernel_half_is_fully_preallocated)
{
    const u64 *pml4 = phys_to_virt(read_cr3());

    for (unsigned i = PT_ENTRIES / 2; i < PT_ENTRIES; i++)
        KEXPECT(pml4[i] & PTE_PRESENT);
}

KTEST(vmm_map_unmap_roundtrip)
{
    struct address_space *as = vmm_kernel_space();
    uptr va = VMALLOC_BASE + (256ull << 30); /* far from vmalloc's bump pointer */
    u64 frame = pmm_alloc_page(), pa;

    KEXPECT(frame != PMM_ALLOC_FAILED);
    KEXPECT_EQ(vmm_map(as, va, frame, PAGE_SIZE_4K, VM_WRITE | VM_EXEC), -EINVAL); /* W^X */
    KEXPECT_EQ(vmm_map(as, va + 1, frame, PAGE_SIZE_4K, VM_WRITE), -EINVAL);
    KEXPECT_EQ(vmm_map(as, va, frame, PAGE_SIZE_4K, VM_WRITE), 0);
    KEXPECT_EQ(vmm_map(as, va, frame, PAGE_SIZE_4K, VM_WRITE), -EEXIST);

    *(volatile u64 *)va = 0xFEEDFACE;
    KEXPECT_EQ(*(volatile u64 *)phys_to_virt(frame), 0xFEEDFACE); /* same frame */

    KEXPECT_EQ(vmm_unmap_page(as, va, &pa), 0);
    KEXPECT_EQ(pa, frame);
    KEXPECT(try_read(va).hit); /* TLB was flushed */
    KEXPECT_EQ(vmm_unmap_page(as, va, &pa), -ENOENT);
    pmm_free_page(frame);
}

/* A range that fails part-way leaves none of it mapped, and a page mapped before stays. */
KTEST(vmm_map_failure_leaves_nothing_mapped)
{
    struct address_space *as = vmm_kernel_space();
    uptr va = VMALLOC_BASE + (257ull << 30); /* far from vmalloc, and from the test above */
    u64 frame = pmm_alloc_page(), pa, pte;

    KEXPECT(frame != PMM_ALLOC_FAILED);
    if (frame == PMM_ALLOC_FAILED)
        return;
    KEXPECT_EQ(vmm_map(as, va + 2 * PAGE_SIZE_4K, frame, PAGE_SIZE_4K, VM_WRITE), 0);
    KEXPECT_EQ(vmm_map(as, va, frame, 3 * PAGE_SIZE_4K, VM_WRITE), -EEXIST); /* the 3rd page */
    KEXPECT(!vmm_translate(as, va, &pa, &pte));
    KEXPECT(!vmm_translate(as, va + PAGE_SIZE_4K, &pa, &pte));
    KEXPECT(vmm_translate(as, va + 2 * PAGE_SIZE_4K, &pa, &pte) && pa == frame);
    KEXPECT_EQ(vmm_unmap_page(as, va + 2 * PAGE_SIZE_4K, &pa), 0);

    /*
     * Out of memory part-way: the 2 MiB boundary needs a new page table.
     * The page below it has one already (mapped and unmapped first), so it
     * maps, then the allocation for the next fails, and it is taken back.
     */
    uptr edge = va + (2ull << 20);

    KEXPECT_EQ(vmm_map(as, edge - PAGE_SIZE_4K, frame, PAGE_SIZE_4K, VM_WRITE), 0);
    KEXPECT_EQ(vmm_unmap_page(as, edge - PAGE_SIZE_4K, &pa), 0);
    preempt_disable();
    long previous = pmm_test_fail_after(0);
    int err = vmm_map(as, edge - PAGE_SIZE_4K, frame, 2 * PAGE_SIZE_4K, VM_WRITE);

    (void)pmm_test_fail_after(previous);
    preempt_enable();
    KEXPECT_EQ(err, -ENOMEM);
    KEXPECT(!vmm_translate(as, edge - PAGE_SIZE_4K, &pa, &pte));
    pmm_free_page(frame);
}

/* Ranges that wrap, leave the canonical addresses, or cross into the other half are refused. */
KTEST(vmm_map_refuses_ranges_leaving_their_half)
{
    struct address_space *as = vmm_create_user_space();
    u64 pa, pte;

    KEXPECT(as != NULL);
    if (!as)
        return;
    uptr last_user = 0x00007FFFFFFFF000ull; /* the next page is not canonical */

    KEXPECT_EQ(vmm_map(as, last_user, 0x200000, 2 * PAGE_SIZE_4K, VM_WRITE), -EINVAL);
    KEXPECT(!vmm_translate(as, last_user, &pa, &pte)); /* refused before anything was mapped */
    KEXPECT_EQ(vmm_map(as, 0xFFFFFFFFFFFFF000ull, 0x200000, 2 * PAGE_SIZE_4K, VM_WRITE), -EINVAL);
    KEXPECT_EQ(vmm_map(as, 0x400000, ~0ull & ~0xFFFull, 2 * PAGE_SIZE_4K, VM_WRITE), -EINVAL);
    /* canonical at both ends and no wrap, but from the user half into the kernel half */
    KEXPECT_EQ(vmm_map(as, last_user, 0, 0xFFFF800000001000ull - last_user, VM_WRITE), -EINVAL);
    vmm_destroy_user_space(as);
}

/*
 * Failed allocations hand back their frames and their addresses: a
 * thousand of them in a row leave the free frames as they were and do
 * not move vmalloc's bump pointer (seen through an allocation of an
 * unusual size, which can only come from it, before and after).
 */
KTEST(vmalloc_failures_give_back_frames_and_addresses)
{
    struct pmm_stats before, after;
    void *warm = vmalloc(2 * PAGE_SIZE_4K); /* page tables for the region, made now */

    KEXPECT(warm != NULL);
    vfree(warm);
    preempt_disable();
    u8 *probe1 = vmalloc(97 * PAGE_SIZE_4K);

    KEXPECT(probe1 != NULL);
    vfree(probe1); /* quarantined: the next 97 pages must come from the bump pointer */
    pmm_get_stats(&before);
    for (int i = 0; i < 1000; i++) {
        long previous = pmm_test_fail_after(1); /* the first page's frame, then nothing */
        void *p = vmalloc(2 * PAGE_SIZE_4K);

        (void)pmm_test_fail_after(previous);
        KEXPECT(p == NULL);
        if (p)
            vfree(p);
    }
    pmm_get_stats(&after);
    u8 *probe2 = vmalloc(97 * PAGE_SIZE_4K);

    preempt_enable();
    KEXPECT_EQ(after.free_frames, before.free_frames);
    KEXPECT(probe2 != NULL);
    KEXPECT_EQ((uptr)probe2, (uptr)probe1 + 98 * PAGE_SIZE_4K); /* right after: no gap */
    if (probe2)
        vfree(probe2);
}

/*
 * The same for iomap(): 4 MiB of physical addresses far above any RAM a
 * test machine has (half the CPU's physical range: nothing is ever read,
 * and iomap()'s check against RAM's direct map cannot refuse it first)
 * cross a 2 MiB boundary into a page table that does not exist yet, which
 * cannot be allocated. The mapping fails, and its range goes back to the
 * bump pointer.
 */
KTEST(iomap_failure_gives_back_its_range)
{
    u64 phys = 1ull << (cpu_features()->phys_addr_bits - 1);

    preempt_disable();
    u8 *probe1 = vmalloc(97 * PAGE_SIZE_4K);

    KEXPECT(probe1 != NULL);
    vfree(probe1);
    long previous = pmm_test_fail_after(0);
    void *io = iomap(phys, 4ull << 20, VM_NOCACHE);

    (void)pmm_test_fail_after(previous);
    u8 *probe2 = vmalloc(97 * PAGE_SIZE_4K);

    preempt_enable();
    KEXPECT(io == NULL);
    KEXPECT(probe2 != NULL);
    KEXPECT_EQ((uptr)probe2, (uptr)probe1 + 98 * PAGE_SIZE_4K);
    if (probe2)
        vfree(probe2);
}

/*
 * A failed allocation whose range came from the reuse ring (as kernel
 * stacks do) must not age the quarantine: sixteen of them must not make
 * a range freed just before reusable.
 */
KTEST(vmalloc_failed_reuse_does_not_age_the_quarantine)
{
    u8 *areas[VMALLOC_QUARANTINE + 1];

    preempt_disable();
    for (unsigned i = 0; i < ARRAY_SIZE(areas); i++)
        areas[i] = vmalloc(11 * PAGE_SIZE_4K);
    for (unsigned i = 0; i < ARRAY_SIZE(areas); i++) /* past the quarantine, the oldest */
        if (areas[i])
            vfree(areas[i]);
    u8 *s = vmalloc(13 * PAGE_SIZE_4K);

    KEXPECT(s != NULL);
    vfree(s); /* the newest: no newer frees */
    for (int i = 0; i < VMALLOC_QUARANTINE; i++) {
        long previous = pmm_test_fail_after(0);
        void *p = vmalloc(11 * PAGE_SIZE_4K); /* takes an 11-page range from the ring, fails */

        (void)pmm_test_fail_after(previous);
        KEXPECT(p == NULL);
    }
    u8 *s2 = vmalloc(13 * PAGE_SIZE_4K);

    preempt_enable();
    KEXPECT(s2 != NULL && s2 != s); /* still quarantined */
    if (s2)
        vfree(s2);
}

KTEST(vmalloc_areas_have_guard_pages)
{
    u8 *p = vmalloc(4 * PAGE_SIZE_4K);

    KEXPECT(p != NULL);
    for (usize i = 0; i < 4 * PAGE_SIZE_4K; i++)
        KEXPECT_EQ(p[i], 0); /* zeroed */
    p[0] = 1;
    p[4 * PAGE_SIZE_4K - 1] = 1;

    struct trap_expectation e = try_read((uptr)p - 8);

    KEXPECT(e.hit);
    KEXPECT_EQ(e.cr2, (uptr)p - 8);
    vfree(p);
    KEXPECT(try_read((uptr)p).hit); /* freed VA is quarantined, not reused at once: it faults */
}

/* Frees `n` fresh one-page areas: n newer entries in vmalloc's reuse ring. */
static void free_n_pages(int n)
{
    for (int i = 0; i < n; i++)
        vfree(vmalloc(PAGE_SIZE_4K));
}

/*
 * A freed range is reused, by the same size only, once VMALLOC_QUARANTINE
 * newer ranges were freed: until then a stale pointer into it faults
 * rather than aliasing a new owner. Sizes no other code allocates keep
 * this deterministic.
 */
KTEST(vmalloc_reuses_a_range_only_after_the_quarantine)
{
    u8 *a = vmalloc(7 * PAGE_SIZE_4K);

    KEXPECT(a != NULL);
    vfree(a);
    free_n_pages(VMALLOC_QUARANTINE - 1);

    u8 *b = vmalloc(7 * PAGE_SIZE_4K); /* `a` has one newer free too few */

    KEXPECT(b != NULL && b != a);
    vfree(b); /* the sixteenth */

    u8 *c = vmalloc(7 * PAGE_SIZE_4K);

    KEXPECT(c == a);
    vfree(c);
}

/*
 * Reuse can take an entry from the middle of the ring (the oldest of its
 * size, not the oldest overall). It must leave the ring then: a range
 * still listed would go to a second owner while the first uses it.
 */
KTEST(vmalloc_reuse_takes_a_range_out_of_the_ring)
{
    u8 *x = vmalloc(5 * PAGE_SIZE_4K), *y = vmalloc(6 * PAGE_SIZE_4K);

    KEXPECT(x != NULL && y != NULL);
    vfree(x);
    vfree(y);
    free_n_pages(VMALLOC_QUARANTINE);

    u8 *y2 = vmalloc(6 * PAGE_SIZE_4K); /* behind `x` in the ring */
    u8 *x2 = vmalloc(5 * PAGE_SIZE_4K);
    u8 *y3 = vmalloc(6 * PAGE_SIZE_4K);

    KEXPECT(y2 == y);
    KEXPECT(x2 == x);
    KEXPECT(y3 != NULL && y3 != y); /* not handed out twice */
    vfree(y3);
    vfree(x2);
    vfree(y2);
}

KTEST(vfree_rejects_foreign_pointers)
{
    struct kjmp_buf jb;
    struct panic_expectation e;
    u8 *p = vmalloc(PAGE_SIZE_4K * 2);

    panic_expect(&e, &jb);
    if (ksetjmp(&jb) == 0)
        vfree(p + PAGE_SIZE_4K); /* interior page */
    panic_expect_clear();
    KEXPECT(e.hit);
    vfree(p);

    /* Shaped like a vmalloc area (guard page, then mappings), but device memory. */
    void *dev = iomap(0xFEC00000ull, PAGE_SIZE_4K, VM_WRITE | VM_NOCACHE);

    KEXPECT(dev != NULL);
    panic_expect(&e, &jb);
    if (ksetjmp(&jb) == 0)
        vfree(dev);
    panic_expect_clear();
    KEXPECT(e.hit);
}

/*
 * Recurses until the stack runs out. volatile keeps every frame real; the
 * never-true exit (the limit is far beyond any stack) keeps the compiler
 * from proving the recursion infinite.
 */
static volatile uptr recursion_limit = ~(uptr)0;

static void __attribute__((noinline)) recurse_forever(void *depth)
{
    volatile u8 frame[256];

    frame[0] = (u8)(uptr)depth;
    if ((uptr)depth == recursion_limit)
        return;
    recurse_forever((void *)((uptr)depth + 1));
    frame[1] = frame[0]; /* not a tail call */
}

/*
 * The scenario guard pages exist for: a kernel stack overflow. The push
 * into the guard faults (#PF); delivering that #PF needs the same broken
 * stack and faults again, so the CPU raises #DF, which runs on its IST
 * stack. Without guard + IST this is a silent corruption or a triple fault.
 */
KTEST(iomap_maps_device_registers_uncached)
{
    u64 phys = 0xFEC00010ull; /* inside the I/O APIC page, a hole in every QEMU memory map */
    volatile u32 *p = iomap(phys, 8, VM_WRITE | VM_NOCACHE);
    u64 pa, pte;

    KEXPECT(p != NULL);
    KEXPECT_EQ((uptr)p & (PAGE_SIZE_4K - 1), 0x10); /* the offset survives */
    KEXPECT(vmm_translate(vmm_kernel_space(), (uptr)p, &pa, &pte));
    KEXPECT_EQ(pa, phys);
    KEXPECT((pte & PTE_PCD) && (pte & PTE_PWT)); /* strong uncacheable */
    KEXPECT((pte & PTE_NX) && (pte & PTE_WRITE) && (pte & PTE_GLOBAL) && !(pte & PTE_USER));
    KEXPECT(try_read(ALIGN_DOWN((uptr)p, PAGE_SIZE_4K) - 8).hit); /* guard page */
}

KTEST(iomap_refuses_bad_requests_and_uncached_ram)
{
    u64 kernel_phys = boot_info_get()->kernel_phys_start;

    /* RAM is cached in the direct map; an uncached alias would be undefined. */
    KEXPECT(iomap(kernel_phys, 16, VM_NOCACHE) == NULL);
    KEXPECT(iomap(kernel_phys, 16, VM_EXEC) == NULL);
    KEXPECT(iomap(kernel_phys, 0, 0) == NULL);
    KEXPECT(iomap(1ull << 52, 16, 0) == NULL); /* beyond any physical address */
    KEXPECT(iomap(~0ull - 8, 16, 0) == NULL);  /* wraps */

    /* A cached, read-only view of the same frame is fine: same memory type. */
    const u32 *view = iomap(kernel_phys, 16, 0);

    KEXPECT(view != NULL);
    u32 expected;

    memcpy(&expected, __kernel_start, sizeof(expected));
    KEXPECT_EQ(*view, expected);
    KEXPECT(try_write((uptr)view).hit);
}

KTEST(kernel_stack_overflow_hits_guard_page)
{
    enum { STACK = 4 * PAGE_SIZE_4K };
    u8 *stack = vmalloc(STACK);
    struct kjmp_buf jb;
    struct trap_expectation e;

    KEXPECT(stack != NULL);
    irqflags_t flags = arch_irq_save();

    trap_expect(&e, VEC_DOUBLE_FAULT, &jb);
    if (ksetjmp(&jb) == 0)
        call_on_stack(recurse_forever, NULL, stack + STACK);
    trap_expect_clear();
    arch_irq_restore(flags);
    KEXPECT(e.hit);
    KEXPECT(e.cr2 >= (uptr)stack - PAGE_SIZE_4K && e.cr2 < (uptr)stack); /* in the guard */
    vfree(stack);
}

/*
 * fork()'s memory half: the child starts out sharing every page with the
 * parent, writable ones read-only and copy-on-write, and the first write on
 * either side gets that side a private frame.
 */
KTEST(vmm_cow_fork_shares_until_written)
{
    struct address_space *parent, *child;
    const char *why = NULL;
    uptr va = 0x40000000ull;
    u64 frame = pmm_alloc_page(), pa, pte, parent_pa;

    KEXPECT(frame != PMM_ALLOC_FAILED);
    parent = vmm_create_user_space();
    KEXPECT(parent != NULL);
    if (frame == PMM_ALLOC_FAILED || !parent) {
        if (parent)
            vmm_destroy_user_space(parent);
        return;
    }
    memset(phys_to_virt(frame), 0x11, PAGE_SIZE_4K);
    KEXPECT_EQ(vmm_map(parent, va, frame, PAGE_SIZE_4K, VM_USER | VM_WRITE), 0);

    child = vmm_fork_user_space(parent);
    KEXPECT(child != NULL);
    if (!child) {
        vmm_destroy_user_space(parent);
        return;
    }

    /* Both spaces map the same frame, read-only and marked for copying. */
    KEXPECT(vmm_translate(parent, va, &pa, &pte));
    KEXPECT_EQ(pa, frame);
    KEXPECT(!(pte & PTE_WRITE) && (pte & PTE_SW_COW));
    KEXPECT(vmm_translate(child, va, &pa, &pte));
    KEXPECT_EQ(pa, frame);
    KEXPECT(!(pte & PTE_WRITE) && (pte & PTE_SW_COW));

    /* The child writes through an unaligned address: the page is copied. */
    KEXPECT_EQ(vmm_cow_fault(child, va + 3), 0);
    KEXPECT(vmm_translate(child, va, &pa, &pte));
    KEXPECT(pa != frame);
    KEXPECT((pte & PTE_WRITE) && !(pte & PTE_SW_COW));
    KEXPECT_EQ(*(u8 *)phys_to_virt(pa), 0x11); /* the old contents came along */

    /* The parent still has the original, and its own next write copies it. */
    KEXPECT(vmm_translate(parent, va, &parent_pa, &pte));
    KEXPECT_EQ(parent_pa, frame);
    KEXPECT(!(pte & PTE_WRITE) && (pte & PTE_SW_COW));
    KEXPECT_EQ(vmm_cow_fault(parent, va), 0);
    KEXPECT(vmm_translate(parent, va, &parent_pa, &pte));
    KEXPECT(parent_pa != frame && (pte & PTE_WRITE) && !(pte & PTE_SW_COW));

    /* Nothing maps a COW page any more; the shared frame was freed. */
    KEXPECT_EQ(vmm_cow_fault(parent, va), -EINVAL);

    vmm_destroy_user_space(child);
    vmm_destroy_user_space(parent);
    /* The original frame went with the last reference to it. */
    KEXPECT_EQ(pmm_block_order(frame), -1);
    KEXPECT_EQ(pmm_verify(&why), 0);
}

/* A read-only page needs no copy: both spaces use the frame as it is. */
KTEST(vmm_cow_fork_shares_read_only_pages)
{
    struct address_space *parent = vmm_create_user_space(), *child;
    uptr va = 0x40001000ull;
    u64 frame = pmm_alloc_page(), pa, pte;

    KEXPECT(parent != NULL && frame != PMM_ALLOC_FAILED);
    if (!parent || frame == PMM_ALLOC_FAILED) {
        if (parent)
            vmm_destroy_user_space(parent);
        return;
    }
    memset(phys_to_virt(frame), 0x22, PAGE_SIZE_4K);
    KEXPECT_EQ(vmm_map(parent, va, frame, PAGE_SIZE_4K, VM_USER), 0);
    child = vmm_fork_user_space(parent);
    KEXPECT(child != NULL);
    if (!child) {
        vmm_destroy_user_space(parent);
        return;
    }
    KEXPECT(vmm_translate(child, va, &pa, &pte));
    KEXPECT_EQ(pa, frame);
    KEXPECT(!(pte & PTE_WRITE) && !(pte & PTE_SW_COW));
    KEXPECT_EQ(vmm_cow_fault(child, va), -EINVAL); /* not a COW page */
    KEXPECT_EQ(*(u8 *)phys_to_virt(frame), 0x22);

    vmm_destroy_user_space(child);
    /* The frame outlived the child: the parent still maps it. */
    KEXPECT(vmm_translate(parent, va, &pa, &pte));
    KEXPECT_EQ(pa, frame);
    vmm_destroy_user_space(parent);
}

/* A fork that runs out of page-table pages changes nothing, not even a permission. */
KTEST(vmm_cow_fork_rolls_back_on_out_of_memory)
{
    struct address_space *parent = vmm_create_user_space(), *child;
    const char *why = NULL;
    uptr va = 0x40002000ull;
    u64 frame = pmm_alloc_page(), pa, pte;

    KEXPECT(parent != NULL && frame != PMM_ALLOC_FAILED);
    if (!parent || frame == PMM_ALLOC_FAILED) {
        if (parent)
            vmm_destroy_user_space(parent);
        return;
    }
    KEXPECT_EQ(vmm_map(parent, va, frame, PAGE_SIZE_4K, VM_USER | VM_WRITE), 0);

    preempt_disable();
    long previous = pmm_test_fail_after(1); /* the child PML4, then nothing */
    child = vmm_fork_user_space(parent);

    (void)pmm_test_fail_after(previous);
    preempt_enable();
    KEXPECT(child == NULL);

    /* The parent's page is still its own, writable, and not marked copy-on-write. */
    KEXPECT(vmm_translate(parent, va, &pa, &pte));
    KEXPECT_EQ(pa, frame);
    KEXPECT((pte & PTE_WRITE) && !(pte & PTE_SW_COW));
    vmm_destroy_user_space(parent); /* frees the frame the parent still maps */
    KEXPECT_EQ(pmm_verify(&why), 0);
}

KTEST(vmm_walk_reports_the_active_mappings)
{
    struct vmm_walk w;
    uptr va = (uptr)&vmm_walk_current;

    KEXPECT(vmm_walk_current(va, &w));
    KEXPECT(w.complete);
    KEXPECT(!w.huge); /* the image is mapped with 4 KiB pages */
    KEXPECT_EQ(w.levels, 4);
    uptr slide = boot_info_get()->kernel_phys_start - ((uptr)__kernel_start - KERNEL_VMA);
    KEXPECT_EQ(w.phys, ((va - KERNEL_VMA + slide) & PTE_ADDR));
    KEXPECT_EQ(w.level[3].entry & PTE_USER, 0);

    /* A user address the kernel's own space does not map stops at the PML4. */
    KEXPECT(vmm_walk_current(0, &w));
    KEXPECT(!w.complete);
    KEXPECT_EQ(w.levels, 1);
    KEXPECT_EQ(w.level[0].entry & PTE_PRESENT, 0);

    /* The direct map is mapped with 2 MiB (or 1 GiB) pages where aligned. */
    u64 phys = (((uptr)&vmm_walk_current - KERNEL_VMA) + slide) & PTE_ADDR;
    u64 base2m = (phys + PAGE_SIZE_2M) & ~(PAGE_SIZE_2M - 1); /* next 2 MiB boundary: inside RAM */

    KEXPECT(vmm_walk_current((uptr)phys_to_virt(base2m), &w));
    KEXPECT(w.complete);
    KEXPECT(w.huge);
}
