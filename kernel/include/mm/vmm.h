/* SPDX-License-Identifier: MIT */
/*
 * Virtual memory manager: page tables and address spaces.
 *
 * Invariants (checked where cheap, documented everywhere):
 *   - W^X: no mapping is both writable and executable.
 *   - The direct map (HHDM) covers firmware-described RAM only (never MMIO
 *     holes), is never executable, and maps the kernel image read-only.
 *   - After vmm_init_late(), the kernel-half PML4 entries [256, 511] never
 *     change, so every address space can share them by copying them once.
 */
#ifndef MINIOS_MM_VMM_H
#define MINIOS_MM_VMM_H

#include <boot/boot_info.h>
#include <compiler.h>
#include <core/spinlock.h>
#include <mm/memmap.h>
#include <types.h>

/* Mapping permissions. Readable is implied. */
enum vm_flags {
    VM_WRITE = 1u << 0,
    VM_EXEC = 1u << 1,
    VM_USER = 1u << 2,
    VM_NOCACHE = 1u << 3, /* device memory */
    VM_GLOBAL = 1u << 4,  /* kernel mappings: survive CR3 switches in the TLB */
    VM_IOMAP = 1u << 5,   /* memory the PMM does not own (iomap()): vfree() refuses it */
    VM_WC = 1u << 6,      /* write-combining (framebuffers); uncached if the CPU has no PAT */
};

struct address_space {
    u64 pml4_phys;
    struct spinlock lock; /* serializes page-table updates */
};

struct address_space *vmm_kernel_space(void);

/*
 * Phase 1: builds the kernel's own page tables from a static pool (no
 * allocator needed), enables NX/WP/PGE/SMEP/SMAP, and switches CR3. The
 * bootloader's identity map is gone afterwards.
 */
void vmm_init(const struct mem_region *regions, usize nregions, const struct boot_info *bi);

/* Phase 2 (needs the PMM): pre-allocates every kernel-half PDPT. */
void vmm_init_late(void);

/* True once vmm_init() has switched to the kernel's page tables. */
bool vmm_is_active(void);

/*
 * Maps [va, va + size) to [pa, pa + size) with 4 KiB pages. All arguments
 * page-aligned. -EINVAL on misalignment, a W+X request, or a range that
 * wraps, leaves the canonical addresses or crosses into the other half;
 * -EEXIST if any page is already mapped, -ENOMEM if a page table cannot be
 * allocated. On failure no page of the range is left mapped by this call.
 */
__must_check int vmm_map(struct address_space *as, uptr va, u64 pa, usize size, unsigned flags);

/* Unmaps one 4 KiB page, flushing the TLB entry. Returns its frame in *pa. */
__must_check int vmm_unmap_page(struct address_space *as, uptr va, u64 *pa);

/* Looks up va; on success stores the physical address and the leaf entry. */
bool vmm_translate(const struct address_space *as, uptr va, u64 *pa, u64 *pte);

/*
 * The same walk, for diagnostics: no address space argument, and no failure
 * on a hole. It reads the active CR3, so a panic can report why va faulted
 * even when the faulting task's space is not the kernel's. `levels` counts
 * the entries reached (1-4); `complete` is true if one is a leaf, whose
 * frame is in phys (huge pages included). False before the kernel's page
 * tables are active.
 */
struct vmm_walk_level {
    u64 entry;
    u64 table_phys;
};

struct vmm_walk {
    int levels;
    bool complete;
    bool huge;
    u64 phys;
    struct vmm_walk_level level[4]; /* PML4, PDPT, PD, PT */
};

bool vmm_walk_current(uptr va, struct vmm_walk *out);

/*
 * User address spaces: a fresh PML4 whose kernel half (entries 256-511) is
 * a copy of the kernel's. Since those entries are frozen, the copy never
 * goes stale.
 */
__must_check struct address_space *vmm_create_user_space(void);

/*
 * A second user address space sharing `parent`'s user pages:
 *   - a writable page becomes read-only in both, with PTE_SW_COW set, and
 *     each space takes a reference to its frame; the next write faults and
 *     vmm_cow_fault() gives the writer a private copy,
 *   - a read-only page stays read-only in both spaces, sharing the frame.
 * `parent` is the only writer to its page tables (a process's address space
 * belongs to its one task) and must not be destroyed meanwhile. Any page
 * tables are copied, never shared. On failure -ENOMEM, nothing changed and
 * NULL; otherwise the child is returned with the kernel half in place.
 */
__must_check struct address_space *vmm_fork_user_space(struct address_space *parent);

/*
 * Resolves a write fault on a copy-on-write page at va in `as`: installs a
 * private writable copy and drops the reference to the shared frame. `as`
 * must be the current task's. Returns 0, -EINVAL if va does not map a COW
 * page, or -ENOMEM (the mapping is unchanged).
 */
__must_check int vmm_cow_fault(struct address_space *as, uptr va);

/* Frees every user page, every user page table, and the PML4. Must not be active. */
void vmm_destroy_user_space(struct address_space *as);

#endif /* MINIOS_MM_VMM_H */
