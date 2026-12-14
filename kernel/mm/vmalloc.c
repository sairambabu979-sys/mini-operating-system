// SPDX-License-Identifier: MIT
/*
 * vmalloc. See <mm/vmalloc.h>.
 *
 * Layout of the vmalloc region:
 *
 *     [guard][area 0 ...][guard][area 1 ......][guard][area 2] ...
 *
 * Virtual addresses come from a bump pointer. A freed area's range is
 * reused, but only by an allocation of the same size and only after
 * QUARANTINE newer frees: a dangling pointer into a freed area keeps
 * faulting for that long, rather than aliasing a new allocation. Reuse is
 * what bounds the page tables. vfree() never frees one (vmm_translate()
 * walks kernel tables without a lock), so with fresh VA for every kernel
 * stack, each task creation used to cost page-table memory for good: one
 * frame per ~100 tasks, from any user program that spawns in a loop.
 * Other CPUs may still cache a freed area's global translations, so its
 * frames and range come back only after a TLB shootdown. The extent of an area
 * needs no metadata: it ends at the next unmapped page, the following
 * area's guard. A range whose allocation failed never reached a caller:
 * it goes back to the bump pointer if it was the last one taken from it,
 * otherwise (it came from the ring, as kernel stacks do once tasks have
 * exited) to the ring's oldest end. There it ages no freed range, as one
 * more entry at the new end would: sixteen failed allocations would let
 * a just-freed stack be handed out again at once.
 */
#include <arch/cpuid.h>
#include <arch/paging.h>
#include <arch/smp.h>
#include <core/panic.h>
#include <core/spinlock.h>
#include <lib/string.h>
#include <mm/pmm.h>
#include <mm/vmalloc.h>
#include <mm/vmm.h>

#define FREED_MAX   VMALLOC_REUSE_SLOTS
#define QUARANTINE  VMALLOC_QUARANTINE
#define UNMAP_BATCH 16 /* pages shot down together: a kernel stack in one go */

struct freed_range {
    uptr base; /* first page after the guard */
    usize npages;
};

static uptr next_va = VMALLOC_BASE;
static struct freed_range freed[FREED_MAX]; /* FIFO ring, oldest at freed_head */
static unsigned freed_head, nfreed;
/* Protects next_va and the ring: once reserved, an area belongs to its caller. */
static struct spinlock va_lock = SPINLOCK_INIT("vmalloc");

/* The oldest freed range of exactly `npages` past the quarantine, removed; or 0. */
static uptr reuse_va_locked(usize npages)
{
    for (unsigned i = 0; i + QUARANTINE < nfreed; i++) {
        struct freed_range *r = &freed[(freed_head + i) % FREED_MAX];

        if (r->npages != npages)
            continue;
        uptr base = r->base;

        /* Close the gap: shift the older entries up by one. */
        for (unsigned j = i; j > 0; j--)
            freed[(freed_head + j) % FREED_MAX] = freed[(freed_head + j - 1) % FREED_MAX];
        freed_head = (freed_head + 1) % FREED_MAX;
        nfreed--;
        return base;
    }
    return 0;
}

/*
 * Gives a range back. One whose allocation failed (`unused`) goes to the
 * bump pointer if it was the last taken (guard and all), else to the
 * ring's oldest end, ageing nothing; dropped if the ring is full. A freed
 * one goes to the newest end, evicting the oldest if need be.
 */
static void release_va(uptr base, usize npages, bool unused)
{
    irqflags_t flags = spin_lock_irqsave(&va_lock);

    if (unused && base + npages * PAGE_SIZE_4K == next_va) {
        next_va = base - PAGE_SIZE_4K;
    } else if (unused) {
        if (nfreed < FREED_MAX) {
            freed_head = (freed_head + FREED_MAX - 1) % FREED_MAX;
            freed[freed_head] = (struct freed_range){base, npages};
            nfreed++;
        }
    } else {
        if (nfreed == FREED_MAX) {
            freed_head = (freed_head + 1) % FREED_MAX;
            nfreed--;
        }
        freed[(freed_head + nfreed) % FREED_MAX] = (struct freed_range){base, npages};
        nfreed++;
    }
    spin_unlock_irqrestore(&va_lock, flags);
}

static bool page_mapped(uptr va)
{
    u64 pa, pte;

    return vmm_translate(vmm_kernel_space(), va, &pa, &pte);
}

/*
 * Unmaps the `npages` mapped pages from `base` and gives their frames back,
 * each batch once no CPU can still reach it through its TLB.
 */
static void unmap_and_free(uptr base, usize npages)
{
    u64 frames[UNMAP_BATCH];

    for (usize done = 0; done < npages;) {
        usize n = MIN(npages - done, (usize)UNMAP_BATCH);
        uptr va = base + done * PAGE_SIZE_4K;

        for (usize i = 0; i < n; i++)
            BUG_ON(vmm_unmap_page(vmm_kernel_space(), va + i * PAGE_SIZE_4K, &frames[i]) != 0);
        tlb_shootdown(va, n);
        for (usize i = 0; i < n; i++)
            pmm_free_page(frames[i]);
        done += n;
    }
}

/* Reserves a guard page plus `npages`; returns the first page after the guard, or 0. */
static uptr reserve_va(usize npages)
{
    usize span = (npages + 1) * PAGE_SIZE_4K; /* + guard */
    irqflags_t flags = spin_lock_irqsave(&va_lock);

    if (npages == 0 || span / PAGE_SIZE_4K != npages + 1) {
        spin_unlock_irqrestore(&va_lock, flags);
        return 0;
    }
    uptr base = reuse_va_locked(npages);

    if (base || span > VMALLOC_BASE + VMALLOC_SIZE - next_va) {
        spin_unlock_irqrestore(&va_lock, flags);
        return base;
    }
    base = next_va + PAGE_SIZE_4K; /* the first page stays unmapped */

    next_va += span;
    spin_unlock_irqrestore(&va_lock, flags);
    return base;
}

void *vmalloc(usize size)
{
    if (size == 0)
        return NULL;
    usize npages = ALIGN_UP(size, PAGE_SIZE_4K) / PAGE_SIZE_4K;
    uptr base = reserve_va(npages);

    if (!base)
        return NULL;
    for (usize i = 0; i < npages; i++) {
        u64 frame = pmm_alloc_page();
        uptr va = base + i * PAGE_SIZE_4K;

        if (frame == PMM_ALLOC_FAILED ||
            vmm_map(vmm_kernel_space(), va, frame, PAGE_SIZE_4K, VM_WRITE | VM_GLOBAL) != 0) {
            if (frame != PMM_ALLOC_FAILED)
                pmm_free_page(frame);
            /* Roll back what was mapped, then give the range back: it never escaped. */
            unmap_and_free(base, i);
            release_va(base, npages, true);
            return NULL;
        }
        memset((void *)va, 0, PAGE_SIZE_4K);
    }
    return (void *)base;
}

void vfree(void *ptr)
{
    uptr va = (uptr)ptr;

    if (ptr == NULL)
        return;
    if (va < VMALLOC_BASE + PAGE_SIZE_4K || va >= __atomic_load_n(&next_va, __ATOMIC_RELAXED) ||
        !IS_ALIGNED(va, PAGE_SIZE_4K) || page_mapped(va - PAGE_SIZE_4K) || !page_mapped(va))
        panic("vfree: %p is not the start of a live vmalloc area", ptr);

    u64 frame, pte;

    if (vmm_translate(vmm_kernel_space(), va, &frame, &pte) && (pte & PTE_SW_IOMAP))
        panic("vfree: %p is an iomap() mapping; its frames are not the PMM's", ptr);

    usize npages = 0;

    while (page_mapped(va + npages * PAGE_SIZE_4K))
        npages++; /* the area ends at the next one's guard */
    unmap_and_free(va, npages);
    release_va(va, npages, false);
}

void *iomap(u64 phys, usize size, unsigned flags)
{
    u64 first = ALIGN_DOWN(phys, PAGE_SIZE_4K);

    if (size == 0 || (flags & ~(VM_WRITE | VM_NOCACHE | VM_WC)) || phys + size < phys ||
        phys + size - 1 >= 1ull << cpu_features()->phys_addr_bits)
        return NULL;
    usize npages = (ALIGN_UP(phys + size, PAGE_SIZE_4K) - first) / PAGE_SIZE_4K;

    /*
     * Two mappings of one frame with different memory types are undefined
     * (SDM Vol. 3A, 12.12.4): device memory must not also be cached RAM.
     */
    if (flags & (VM_NOCACHE | VM_WC))
        for (usize i = 0; i < npages; i++)
            if (first + i * PAGE_SIZE_4K < HHDM_SIZE &&
                page_mapped((uptr)phys_to_virt(first + i * PAGE_SIZE_4K)))
                return NULL;

    uptr base = reserve_va(npages);

    if (!base)
        return NULL;
    if (vmm_map(vmm_kernel_space(), base, first, npages * PAGE_SIZE_4K,
                flags | VM_GLOBAL | VM_IOMAP) != 0) {
        tlb_shootdown(base, npages); /* vmm_map took back what it mapped, here only */
        release_va(base, npages, true);
        return NULL;
    }
    return (void *)(base + (phys - first));
}
