// SPDX-License-Identifier: MIT
/*
 * Process creation and death. See <proc/process.h>.
 */
#define pr_fmt(fmt) "proc: " fmt

#include <arch/cpu.h>
#include <arch/fpu.h>
#include <arch/irqflags.h>
#include <arch/paging.h>
#include <arch/segments.h>
#include <core/klog.h>
#include <core/panic.h>
#include <fs/file.h>
#include <fs/initrd.h>
#include <lib/errno.h>
#include <lib/string.h>
#include <lib/tar.h>
#include <mm/kmalloc.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <proc/elf.h>
#include <proc/process.h>
#include <proc/uaccess.h>
#include <uapi/syscall.h>

#include "../sched/sched_internal.h"

bool user_image_find(const char *name, struct user_image *out)
{
    char path[sizeof("bin/") + TASK_NAME_MAX] = "bin/";
    struct tar_entry e;
    usize len;
    const u8 *rd = initrd_get(&len);
    usize n = strlen(name);

    /*
     * Names in the archive are normalised and mkinitrd refuses "..", so
     * whatever the name, only a file under bin/ can match ("" is bin/, a
     * directory, which tar_find never returns).
     */
    if (!rd || n >= TASK_NAME_MAX) /* the path must fit */
        return false;
    memcpy(path + 4, name, n + 1);
    if (!tar_find(rd, len, path, &e))
        return false;
    *out = (struct user_image){name, e.data, e.size};
    return true;
}

/* Maps one zeroed page at va, filled from [src, src + len) at offset `skip`. */
static int map_user_page(struct address_space *as, uptr va, const u8 *src, usize skip, usize len,
                         unsigned flags)
{
    u64 frame = pmm_alloc_page();

    if (frame == PMM_ALLOC_FAILED)
        return -ENOMEM;
    u8 *page = phys_to_virt(frame);

    memset(page, 0, PAGE_SIZE_4K);
    if (len)
        memcpy(page + skip, src, len);

    int err = vmm_map(as, va, frame, PAGE_SIZE_4K, flags | VM_USER);

    if (err)
        pmm_free_page(frame);
    return err;
}

/*
 * Copies each segment through the direct map into fresh frames, then maps
 * them with the segment's own permissions. The kernel never writes through
 * the user mapping, so SMAP stays on and read-only segments really are.
 */
static int load_segments(struct address_space *as, const struct elf_image *img, const u8 *file)
{
    for (u32 i = 0; i < img->nsegments; i++) {
        const struct elf_segment *s = &img->segments[i];
        unsigned flags = (s->writable ? VM_WRITE : 0) | (s->executable ? VM_EXEC : 0);
        u64 file_lo = s->vaddr, file_hi = s->vaddr + s->filesz;

        for (u64 page = ALIGN_DOWN(s->vaddr, PAGE_SIZE_4K); page < s->vaddr + s->memsz;
             page += PAGE_SIZE_4K) {
            /* The part of the file-backed range that falls into this page. */
            u64 lo = MAX(page, file_lo), hi = MIN(page + PAGE_SIZE_4K, file_hi);
            usize len = lo < hi ? (usize)(hi - lo) : 0;
            const u8 *src = len ? file + s->offset + (lo - s->vaddr) : NULL;
            int err = map_user_page(as, page, src, len ? (usize)(lo - page) : 0, len, flags);

            if (err)
                return err;
        }
    }
    return 0;
}

static int map_user_stack(struct address_space *as)
{
    for (uptr va = USER_STACK_TOP - USER_STACK_SIZE; va < USER_STACK_TOP; va += PAGE_SIZE_4K) {
        int err = map_user_page(as, va, NULL, 0, 0, VM_WRITE);

        if (err)
            return err;
    }
    return 0;
}

int spawn_args_add(struct spawn_args *a, const char *arg)
{
    usize n = strlen(arg) + 1;

    if (a->argc == SPAWN_ARGS_MAX || n > sizeof(a->strings) - a->len)
        return -E2BIG;
    memcpy(a->strings + a->len, arg, n);
    a->len += n;
    a->argc++;
    return 0;
}

/* argv as the new process will see it: its name, then the arguments. */
struct start_args {
    int argc;
    usize len;
    struct trap_frame frame;
    char strings[TASK_NAME_MAX + SPAWN_ARGS_SIZE];
};

/* Writes into `as` through the direct map; the pages must already be mapped writable. */
static int write_user_as(struct address_space *as, uptr va, const void *src, usize len)
{
    const u8 *s = src;

    while (len) {
        u64 pa, pte;

        if (!vmm_translate(as, va, &pa, &pte) || !(pte & PTE_WRITE))
            return -EFAULT;
        usize n = MIN(len, PAGE_SIZE_4K - (va & (PAGE_SIZE_4K - 1)));

        memcpy(phys_to_virt(pa), s, n);
        va += n;
        s += n;
        len -= n;
    }
    return 0;
}

/*
 * Puts argv at the top of `as`'s stack: the strings, then the vector below
 * them, NULL-terminated. RSP ends 16-byte aligned below both, as the SysV
 * ABI wants at _start. Fills sa->frame for the first return to ring 3.
 */
static int build_start_frame(struct address_space *as, struct start_args *sa, uptr entry)
{
    u64 argv[1 + SPAWN_ARGS_MAX + 1];
    uptr strings = USER_STACK_TOP - sa->len;
    uptr vec = (strings & ~(uptr)7) - (uptr)(sa->argc + 1) * sizeof(u64);
    usize off = 0;

    for (int i = 0; i < sa->argc; i++) {
        argv[i] = strings + off;
        off += strlen(sa->strings + off) + 1;
    }
    argv[sa->argc] = 0;
    if (write_user_as(as, strings, sa->strings, sa->len) != 0 ||
        write_user_as(as, vec, argv, (usize)(sa->argc + 1) * sizeof(u64)) != 0)
        return -EFAULT;
    memset(&sa->frame, 0, sizeof(sa->frame));
    sa->frame.rip = entry;
    sa->frame.cs = GDT_USER_CODE | RPL_USER;
    sa->frame.ss = GDT_USER_DATA | RPL_USER;
    sa->frame.rflags = RFLAGS_IF | RFLAGS_RESERVED;
    sa->frame.rdi = (u64)sa->argc;
    sa->frame.rsi = vec;
    sa->frame.rsp = vec & ~(uptr)15;
    return 0;
}

/* Kernel-side start of every process: the frame built before it was admitted. */
static int process_start(void *arg)
{
    struct start_args *sa = arg;
    struct trap_frame frame = sa->frame;

    kfree(sa);
    enter_user(&frame);
}

int process_spawn(const char *name)
{
    return process_spawn_args(name, NULL, NULL);
}

int process_spawn_args(const char *name, const struct spawn_args *args, struct file *const *std)
{
    struct user_image image;
    const struct user_image *img = &image;
    struct elf_image elf;
    int err;

    if (strlen(name) >= TASK_NAME_MAX)
        return -ENAMETOOLONG;
    if (!user_image_find(name, &image))
        return -ENOENT;
    err = elf_parse(img->data, img->size, USER_MIN, USER_TOP, &elf);
    if (err)
        return err;

    struct start_args *sa = kmalloc(sizeof(*sa));

    if (!sa)
        return -ENOMEM;
    sa->argc = 1 + (args ? args->argc : 0);
    sa->len = strlen(name) + 1;
    memcpy(sa->strings, name, sa->len);
    if (args) {
        memcpy(sa->strings + sa->len, args->strings, args->len);
        sa->len += args->len;
    }

    struct task *t = sched_task_alloc(process_start, sa, name, &err);

    if (!t) {
        kfree(sa);
        return err;
    }
    t->as = vmm_create_user_space();
    t->fpu_state = fpu_state_alloc();
    if (!t->as || !t->fpu_state) {
        sched_task_discard(t);
        kfree(sa);
        return -ENOMEM;
    }
    err = load_segments(t->as, &elf, img->data);
    if (!err)
        err = map_user_stack(t->as);
    if (!err)
        err = build_start_frame(t->as, sa, elf.entry);
    if (err) {
        sched_task_discard(t); /* frees the partially built address space too */
        kfree(sa);
        return err;
    }
    t->user_entry = elf.entry;
    fd_set_std(t, std); /* last: no failure path above has files to drop */
    sched_admit(t, 0);
    return t->pid;
}

struct fork_args {
    struct trap_frame frame;
};

/* The child of fork(): return to ring 3 with the parent's frame and RAX = 0. */
static int process_fork_start(void *arg)
{
    struct fork_args *fa = arg;
    struct trap_frame frame = fa->frame;

    kfree(fa);
    enter_user(&frame);
}

int process_fork(const struct trap_frame *parent_frame)
{
    struct task *self = task_current();
    int err;

    BUG_ON(!self->as || !self->fpu_state); /* fork is only a user process's syscall */
    struct fork_args *fa = kmalloc(sizeof(*fa));

    if (!fa)
        return -ENOMEM;
    fa->frame = *parent_frame;
    fa->frame.rax = 0; /* the child's fork() returns 0 */

    struct task *t = sched_task_alloc(process_fork_start, fa, self->name, &err);

    if (!t) {
        kfree(fa);
        return err;
    }
    t->as = vmm_fork_user_space(self->as);
    t->fpu_state = fpu_state_alloc();
    if (!t->as || !t->fpu_state) {
        sched_task_discard(t);
        kfree(fa);
        return -ENOMEM;
    }
    fpu_save(t->fpu_state); /* the live registers, which fork() copies */
    fd_clone_all(t, self);
    sched_admit(t, 0);
    return t->pid;
}

int process_exec(const char *name, const struct spawn_args *args, struct trap_frame *frame)
{
    struct user_image image;
    struct elf_image elf;
    int err;

    if (strlen(name) >= TASK_NAME_MAX)
        return -ENAMETOOLONG;
    if (!user_image_find(name, &image))
        return -ENOENT;
    err = elf_parse(image.data, image.size, USER_MIN, USER_TOP, &elf);
    if (err)
        return err;

    struct start_args *sa = kmalloc(sizeof(*sa));

    if (!sa)
        return -ENOMEM;
    sa->argc = 1 + (args ? args->argc : 0);
    sa->len = strlen(name) + 1;
    memcpy(sa->strings, name, sa->len);
    if (args) {
        memcpy(sa->strings + sa->len, args->strings, args->len);
        sa->len += args->len;
    }

    /*
     * Build the replacement completely before touching the old image: a
     * failed exec must leave the calling process exactly as it was.
     */
    struct address_space *as = vmm_create_user_space();

    if (!as) {
        kfree(sa);
        return -ENOMEM;
    }
    err = load_segments(as, &elf, image.data);
    if (!err)
        err = map_user_stack(as);
    if (!err)
        err = build_start_frame(as, sa, elf.entry);
    if (err) {
        vmm_destroy_user_space(as);
        kfree(sa);
        return err;
    }

    struct task *self = task_current();
    struct address_space *old = self->as;
    struct trap_frame new_frame = sa->frame;

    BUG_ON(!old);
    kfree(sa);

    /* Switch first, then free: vmm_destroy_user_space() must not run on CR3. */
    irqflags_t irq = arch_irq_save();
    self->as = as;
    self->user_entry = elf.entry;
    write_cr3(as->pml4_phys);
    arch_irq_restore(irq);

    vmm_destroy_user_space(old);
    *frame = new_frame;
    frame->rax = 0;
    return 0;
}

__noreturn void process_kill_on_fault(const struct trap_frame *f)
{
    struct task *self = task_current();

    if (f->vector == VEC_PAGE_FAULT)
        pr_warn("%s[%d]: killed by %s at %#lx (address %#lx, error %#lx)\n", self->name, self->pid,
                trap_name(f->vector), f->rip, read_cr2(), f->error_code);
    else
        pr_warn("%s[%d]: killed by %s at %#lx (error %#lx)\n", self->name, self->pid,
                trap_name(f->vector), f->rip, f->error_code);
    task_exit(EXIT_STATUS_FAULT((int)f->vector));
}

__noreturn void user_bad_iret(const u64 *iret_frame)
{
    struct task *self = task_current();

    if (!(iret_frame[1] & 3))
        panic("iretq to kernel mode faulted (rip %#lx)", iret_frame[0]);
    pr_warn("%s[%d]: killed: cannot return to user rip %#lx (#GP on iretq)\n", self->name,
            self->pid, iret_frame[0]);
    task_exit(EXIT_STATUS_FAULT(VEC_GENERAL_PROTECTION));
}
