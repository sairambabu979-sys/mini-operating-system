// SPDX-License-Identifier: MIT
/*
 * UEFI loader: BOOTX64.EFI.
 *
 * Gives the kernel the hand-off the BIOS loader does (struct boot_info
 * passed in RDI, kernel at its link address, identity + higher-half page
 * tables, interrupts off), so one kernel binary, and one test suite,
 * covers both firmwares. See docs/design/boot.md. The BIOS loader puts
 * boot_info at BOOT_INFO_PHYS; this one takes any free page below 1 GiB
 * (the kernel reads it through its window onto that GiB, then copies it):
 * a fixed low page may belong to the firmware.
 *
 *   1. read \minios\kernel.elf (and the optional \minios\cmdline) from the
 *      volume this loader was started from;
 *   2. claim the kernel's physical range from the firmware
 *      (AllocateAddress), so firmware-owned memory is never
 *      overwritten: if it is taken, fail with a clear message;
 *   3. copy and zero the kernel's segments while boot services still work,
 *      then read the optional \minios\initrd into pages of its own;
 *   4. build page tables (0-4 GiB identity, 0-1 GiB at -2 GiB, plus this
 *      loader's own image and stack identity-mapped wherever the firmware
 *      put them: it keeps running across the CR3 switch);
 *   5. fetch the final memory map, ExitBootServices (retrying if the map
 *      changed), convert the map to E820 form, publish boot_info (magic
 *      last), switch CR3 and jump.
 *
 * Built for x86_64-unknown-windows (PE32+, Microsoft x64 ABI). Note LLP64:
 * `long` is 32 bits here, so every 64-bit value is printed with %ll.
 */
#include "efi.h"

#include <boot/boot_info.h>
#include <lib/printf.h>
#include <lib/string.h>

#define KERNEL_VMA      0xFFFFFFFF80000000ull
#define KERNEL_PHYS_MIN 0x100000ull
#define PAGE            4096ull
#define PAGE_2M         0x200000ull
#define IDENTITY_LIMIT  (4ull << 30)
#define BOOT_WINDOW     (1ull << 30) /* the kernel's BOOT_WINDOW_SIZE */
#define COM1            0x3F8
#define CR4_LA57        (1ull << 12)

static struct efi_system_table *st;
static struct efi_boot_services *bs;
static bool boot_services_active = true;

static const struct efi_guid loaded_image_guid = {
    0x5B1B31A1, 0x9562, 0x11D2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const struct efi_guid simple_fs_guid = {
    0x964E5B22, 0x6459, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const struct efi_guid acpi20_guid = {
    0x8868E871, 0xE4F1, 0x11D3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};
static const struct efi_guid acpi10_guid = {
    0xEB9D2D30, 0x2D88, 0x11D3, {0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D}};
static const struct efi_guid gop_guid = {
    0x9042A9DE, 0x23DC, 0x4A38, {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}};

/* --- output ----------------------------------------------------------------- */

static inline void outb(u16 port, u8 v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline u8 inb(u16 port)
{
    u8 v;

    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

/* After ExitBootServices there is no console protocol: poll COM1 directly. */
static void serial_putc(char c)
{
    if (c == '\n')
        serial_putc('\r');
    for (int i = 0; i < 100000 && !(inb(COM1 + 5) & 0x20); i++)
        ;
    outb(COM1, (u8)c);
}

/* Firmware console (OVMF mirrors it to the serial port), UTF-16, CRLF. */
static void con_write(const char *s)
{
    char16 buf[128];
    usize n = 0;

    for (; *s; s++) {
        if (*s == '\n')
            buf[n++] = '\r';
        buf[n++] = (char16)(u8)*s;
        if (n >= ARRAY_SIZE(buf) - 3) {
            buf[n] = 0;
            st->con_out->output_string(st->con_out, buf);
            n = 0;
        }
    }
    buf[n] = 0;
    st->con_out->output_string(st->con_out, buf);
}

static void __printf(1, 2) efi_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    k_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (boot_services_active) {
        con_write("minios-efi: ");
        con_write(buf);
    } else {
        for (const char *p = "minios-efi: "; *p; p++)
            serial_putc(*p);
        for (const char *p = buf; *p; p++)
            serial_putc(*p);
    }
}

static __noreturn void halt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

#define fail(...)                                                                                  \
    do {                                                                                           \
        efi_log("FATAL: " __VA_ARGS__);                                                            \
        halt();                                                                                    \
    } while (0)

/* --- firmware services ------------------------------------------------------ */

static bool claim_pages_at(u64 address, u64 pages)
{
    u64 addr = address;

    return bs->allocate_pages(EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, pages, &addr) == EFI_SUCCESS;
}

/* Zeroed pages below `limit`, which the loader's own page tables identity-map. */
static void *alloc_pages_below(u64 pages, u64 limit)
{
    u64 addr = limit - 1;

    if (bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS, EFI_LOADER_DATA, pages, &addr) != EFI_SUCCESS)
        fail("out of memory below %#llx (%llu pages)\n", (unsigned long long)limit,
             (unsigned long long)pages);
    memset((void *)(uptr)addr, 0, pages * PAGE);
    return (void *)(uptr)addr;
}

static struct efi_loaded_image *loaded_image(efi_handle image)
{
    struct efi_loaded_image *li;

    if (bs->handle_protocol(image, &loaded_image_guid, (void **)&li) != EFI_SUCCESS)
        fail("no LoadedImage protocol\n");
    return li;
}

static struct efi_file *open_boot_volume(const struct efi_loaded_image *li)
{
    struct efi_simple_file_system *fs;
    struct efi_file *root;

    if (bs->handle_protocol(li->device_handle, &simple_fs_guid, (void **)&fs) != EFI_SUCCESS)
        fail("boot device has no file system\n");
    if (fs->open_volume(fs, &root) != EFI_SUCCESS)
        fail("cannot open the boot volume\n");
    return root;
}

/* Opens a file and sizes it. NULL (or fatal, if required) when missing. */
static struct efi_file *open_file(struct efi_file *root, const char16 *path, const char *name,
                                  u64 *size, bool required)
{
    struct efi_file *f;

    if (root->open(root, &f, path, EFI_FILE_MODE_READ, 0) != EFI_SUCCESS) {
        if (required)
            fail("cannot open %s\n", name);
        return NULL;
    }
    if (f->set_position(f, ~0ull) != EFI_SUCCESS || f->get_position(f, size) != EFI_SUCCESS ||
        f->set_position(f, 0) != EFI_SUCCESS)
        fail("cannot size %s\n", name);
    return f;
}

/* Reads all `size` bytes of an open file into buf, and closes it. */
static void read_all(struct efi_file *f, u8 *buf, u64 size, const char *name)
{
    u64 done = 0;

    while (done < size) {
        u64 chunk = size - done;

        if (f->read(f, &chunk, buf + done) != EFI_SUCCESS || chunk == 0)
            fail("read error in %s\n", name);
        done += chunk;
    }
    f->close(f);
}

/* Reads a whole file into pool memory, NUL-terminated. NULL (or fatal, if required) when missing. */
static u8 *read_file(struct efi_file *root, const char16 *path, const char *name, u64 *size,
                     bool required)
{
    struct efi_file *f = open_file(root, path, name, size, required);
    u8 *buf;

    if (!f)
        return NULL;
    if (bs->allocate_pool(EFI_LOADER_DATA, *size + 1, (void **)&buf) != EFI_SUCCESS)
        fail("out of memory reading %s\n", name);
    read_all(f, buf, *size, name);
    buf[*size] = 0;
    return buf;
}

/*
 * Reads the optional \minios\initrd into whole pages below 1 GiB, where
 * the kernel finds it through boot_info. Called after load_kernel has
 * claimed the kernel's fixed range, so the pages cannot land on it. The
 * map will call these pages usable: the kernel reserves them itself.
 */
static void load_initrd(struct efi_file *root, struct boot_info *bi)
{
    u64 size;
    struct efi_file *f = open_file(root, u"\\minios\\initrd", "initrd", &size, false);

    if (!f)
        return;
    if (size == 0) {
        f->close(f);
        return;
    }
    u8 *buf = alloc_pages_below((size + PAGE - 1) / PAGE, BOOT_WINDOW);

    read_all(f, buf, size, "initrd");
    bi->initrd_phys = (uptr)buf;
    bi->initrd_size = size;
}

/* --- kernel ELF --------------------------------------------------------------- */

struct elf64_ehdr {
    u8 ident[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf64_phdr {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
};

static void kaslr_patch_page_tables(u64 orig_lo, u64 orig_hi, u64 slide);

static inline u64 rdtsc64(void)
{
    u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

/*
 * Validates the kernel ELF (the same checks as stage 2), claims a
 * KASLR-slid physical range from the firmware, copies its segments and
 * zeroes .bss. Returns the entry point.
 */
static u64 load_kernel(const u8 *file, u64 size, struct boot_info *bi)
{
    struct elf64_ehdr eh;
    u64 lo = ~0ull, hi = 0, slide = 0;

    if (size < sizeof(eh))
        fail("kernel.elf is truncated\n");
    memcpy(&eh, file, sizeof(eh));
    if (memcmp(eh.ident,
               "\x7f"
               "ELF",
               4) != 0 ||
        eh.ident[4] != 2 || eh.ident[5] != 1 || eh.type != 2 || eh.machine != 62 ||
        eh.phentsize != sizeof(struct elf64_phdr) || eh.entry < KERNEL_VMA)
        fail("kernel.elf is not an x86_64 kernel executable\n");
    if (eh.phoff > size || (u64)eh.phnum * sizeof(struct elf64_phdr) > size - eh.phoff)
        fail("kernel.elf program headers out of bounds\n");

    for (int pass = 0; pass < 2; pass++) {
        for (u16 i = 0; i < eh.phnum; i++) {
            struct elf64_phdr ph;

            memcpy(&ph, file + eh.phoff + (u64)i * sizeof(ph), sizeof(ph));
            if (ph.type != 1 /* PT_LOAD */ || ph.memsz == 0)
                continue;
            if (pass == 0) {
                if (ph.filesz > ph.memsz || ph.offset > size || ph.filesz > size - ph.offset ||
                    ph.paddr < KERNEL_PHYS_MIN || ph.paddr + ph.memsz < ph.paddr ||
                    ph.paddr + ph.memsz > IDENTITY_LIMIT)
                    fail("kernel.elf segment %u is invalid\n", i);
                lo = MIN(lo, ph.paddr);
                hi = MAX(hi, ph.paddr + ph.memsz);
            } else {
                u64 dst = ph.paddr + slide;
                memcpy((void *)(uptr)dst, file + ph.offset, ph.filesz);
                memset((void *)(uptr)(dst + ph.filesz), 0, ph.memsz - ph.filesz);
            }
        }
        if (pass == 0) {
            if (hi == 0)
                fail("kernel.elf has nothing to load\n");
            /*
             * Pick a 2 MiB-aligned physical slide. The kernel VAs stay fixed
             * (ET_EXEC); the page tables map linked VAs to slid PAs.
             */
            u64 max_slide = (IDENTITY_LIMIT - hi) & ~(PAGE_2M - 1);
            u64 slots = max_slide / PAGE_2M + 1;
            bool claimed = false;

            for (u64 tries = 0; tries < slots * 2 && tries < 64; tries++) {
                u64 candidate = (rdtsc64() % slots) * PAGE_2M;
                u64 base = ((lo + candidate) & ~(PAGE - 1));
                u64 pages = ((hi + candidate) - base + PAGE - 1) / PAGE;

                if (claim_pages_at(base, pages)) {
                    slide = candidate;
                    claimed = true;
                    break;
                }
            }
            if (!claimed) {
                /* Fall back to the linked address. */
                u64 base = lo & ~(PAGE - 1), pages = (hi - base + PAGE - 1) / PAGE;

                if (!claim_pages_at(base, pages))
                    fail("physical %#llx-%#llx (kernel) is in use by the firmware\n",
                         (unsigned long long)base, (unsigned long long)(base + pages * PAGE));
                slide = 0;
            }
        }
    }
    bi->kernel_phys_start = lo + slide;
    bi->kernel_phys_end = hi + slide;
    kaslr_patch_page_tables(lo, hi, slide);
    efi_log("KASLR: kernel phys %#llx-%#llx (slide %#llx)\n",
            (unsigned long long)bi->kernel_phys_start, (unsigned long long)bi->kernel_phys_end,
            (unsigned long long)slide);
    return eh.entry;
}

/* --- page tables and hand-off --------------------------------------------------- */

/* The RSDP from the configuration table: ACPI 2.0+ preferred, 1.0 accepted. */
static u64 find_acpi_rsdp(void)
{
    u64 v1 = 0;

    for (u64 i = 0; i < st->number_of_table_entries; i++) {
        const struct efi_configuration_table *t = &st->configuration_table[i];

        if (memcmp(&t->vendor_guid, &acpi20_guid, sizeof(struct efi_guid)) == 0)
            return (u64)(uptr)t->vendor_table;
        if (memcmp(&t->vendor_guid, &acpi10_guid, sizeof(struct efi_guid)) == 0)
            v1 = (u64)(uptr)t->vendor_table;
    }
    return v1;
}

/* A channel mask the kernel can draw with: 8 contiguous bits on a byte boundary. */
static bool mask_shift(u32 mask, u8 *shift)
{
    for (u8 s = 0; s <= 24; s += 8) {
        if (mask == 0xFFu << s) {
            *shift = s;
            return true;
        }
    }
    return false;
}

/*
 * Describes a GOP's current mode as a framebuffer the kernel can draw on:
 * 32-bit pixels with byte-aligned channels, as large as the mode says.
 * On failure, *why says what is missing and *fb is untouched.
 */
static bool describe_gop(const struct efi_graphics_output *gop, struct boot_framebuffer *fb,
                         const char **why)
{
    if (!gop || !gop->mode || !gop->mode->info) {
        *why = "no mode information";
        return false;
    }
    const struct efi_gop_mode_info *info = gop->mode->info;
    u8 r, g, b;

    switch (info->pixel_format) {
    case EFI_PIXEL_RGB_RESERVED_8BIT:
        r = 0, g = 8, b = 16;
        break;
    case EFI_PIXEL_BGR_RESERVED_8BIT:
        r = 16, g = 8, b = 0;
        break;
    case EFI_PIXEL_BIT_MASK:
        /* The masks together span the pixel: nothing above bit 23 means 24-bit pixels. */
        if (!((info->red_mask | info->green_mask | info->blue_mask | info->reserved_mask) >> 24)) {
            *why = "24-bit pixels";
            return false;
        }
        if (mask_shift(info->red_mask, &r) && mask_shift(info->green_mask, &g) &&
            mask_shift(info->blue_mask, &b))
            break;
        *why = "channel masks not byte-aligned";
        return false;
    default:
        *why = "no linear framebuffer (Blt only)";
        return false;
    }
    u64 pitch = (u64)info->pixels_per_scan_line * 4;

    if (!gop->mode->frame_buffer_base || info->pixels_per_scan_line < info->width ||
        gop->mode->frame_buffer_size < pitch * info->height) {
        *why = "framebuffer smaller than its mode";
        return false;
    }
    *fb = (struct boot_framebuffer){
        .phys = gop->mode->frame_buffer_base,
        .width = info->width,
        .height = info->height,
        .pitch = (u32)pitch,
        .bpp = 32,
        .red_shift = r,
        .green_shift = g,
        .blue_shift = b,
    };
    return true;
}

/*
 * The framebuffer the user is looking at, in the firmware's current mode
 * (changing modes is where firmware bugs live, and the kernel draws at any
 * resolution). The GOP on the console-out handle comes first: it drives
 * the visible display. It can be a Blt-only splitter spanning several
 * outputs, so then the first GOP with a usable framebuffer wins.
 */
static bool gop_on(efi_handle handle, struct boot_framebuffer *fb, const char **why)
{
    struct efi_graphics_output *gop = NULL;

    return handle && bs->handle_protocol(handle, &gop_guid, (void **)&gop) == EFI_SUCCESS &&
           describe_gop(gop, fb, why);
}

static void find_framebuffer(struct boot_framebuffer *fb)
{
    const char *why = "no graphics output protocol";
    efi_handle *handles = NULL;
    u64 count = 0;
    bool found = gop_on(st->console_out_handle, fb, &why);

    if (!found && bs->locate_handle_buffer(EFI_LOCATE_BY_PROTOCOL, &gop_guid, NULL, &count,
                                           &handles) == EFI_SUCCESS)
        for (u64 i = 0; i < count && !found; i++)
            found = gop_on(handles[i], fb, &why);
    if (found)
        efi_log("framebuffer %ux%u at %#llx\n", fb->width, fb->height,
                (unsigned long long)fb->phys);
    else
        efi_log("no usable framebuffer (%s); serial console only\n", why);
}

/*
 * Identity-maps [start, end) with 2 MiB pages, adding tables as needed.
 * Firmware may load this loader, and put its stack, above 4 GiB (OVMF does
 * from 8 GiB of RAM): the code after the CR3 switch must still be mapped.
 */
static void identity_map(u64 *pml4, u64 start, u64 end)
{
    for (u64 va = start & ~(PAGE_2M - 1); va < end; va += PAGE_2M) {
        u64 *table = pml4;

        for (int shift = 39; shift > 21; shift -= 9) {
            u64 *e = &table[(va >> shift) & 511];

            if (!(*e & 1))
                *e = (uptr)alloc_pages_below(1, IDENTITY_LIMIT) | 0x3;
            table = (u64 *)(uptr)(*e & ~0xFFFull);
        }
        table[(va >> 21) & 511] = va | 0x83; /* present, writable, 2 MiB */
    }
}

/* 0-4 GiB identity (this loader keeps running after the switch) and 0-1 GiB at
 * KERNEL_VMA, exactly the windows stage 2 provides. 2 MiB pages. The higher-half
 * PD for the first 1 GiB is separate so a physical KASLR slide can be applied. */
static u64 *pd_hi_first;

static u64 build_page_tables(void)
{
    u64 *pml4 = alloc_pages_below(1, IDENTITY_LIMIT);
    u64 *pdpt_lo = alloc_pages_below(1, IDENTITY_LIMIT);
    u64 *pdpt_hi = alloc_pages_below(1, IDENTITY_LIMIT);
    u64 *pd = alloc_pages_below(4, IDENTITY_LIMIT);
    u64 *pdhi = alloc_pages_below(1, IDENTITY_LIMIT);

    for (u64 i = 0; i < 4ull * 512; i++)
        pd[i] = (i << 21) | 0x83; /* present, writable, 2 MiB */
    for (u64 i = 0; i < 512; i++)
        pdhi[i] = pd[i];
    pd_hi_first = pdhi;
    for (u64 i = 0; i < 4; i++)
        pdpt_lo[i] = ((uptr)pd + i * PAGE) | 0x3;
    pdpt_hi[510] = (uptr)pdhi | 0x3; /* -2 GiB -> physical 0 */
    pml4[0] = (uptr)pdpt_lo | 0x3;
    pml4[511] = (uptr)pdpt_hi | 0x3;
    return (uptr)pml4;
}

static void kaslr_patch_page_tables(u64 orig_lo, u64 orig_hi, u64 slide)
{
    /*
     * Slide 0 keeps the linear identity copy. For slide != 0 the kernel lands at
     * 0x100000 + slide (2 MiB aligned), so it never shares the 0-2 MiB page with
     * low memory; whole 2 MiB PDEs are safe here (BIOS splits that page instead,
     * because boot_info lives at 0x1000).
     */
    if (slide == 0)
        return;
    u64 start = orig_lo & ~(PAGE_2M - 1);
    u64 end = (orig_hi + PAGE_2M - 1) & ~(PAGE_2M - 1);

    for (u64 p = start; p < end; p += PAGE_2M)
        pd_hi_first[(p >> 21) & 511] = (p + slide) | 0x83;
}

static u32 e820_type_of(u32 efi_type)
{
    switch (efi_type) {
    case EFI_LOADER_CODE: /* this loader and its data are dead once the kernel runs */
    case EFI_LOADER_DATA:
    case EFI_BOOT_SERVICES_CODE: /* reclaimable after ExitBootServices */
    case EFI_BOOT_SERVICES_DATA:
    case EFI_CONVENTIONAL_MEMORY:
        return E820_USABLE;
    case EFI_ACPI_RECLAIM_MEMORY:
        return E820_ACPI_RECLAIMABLE;
    case EFI_ACPI_MEMORY_NVS:
        return E820_ACPI_NVS;
    case EFI_UNUSABLE_MEMORY:
        return E820_BAD;
    default: /* runtime services, MMIO, reserved, persistent...: hands off */
        return E820_RESERVED;
    }
}

/* EFI map -> E820 entries, merging contiguous runs of the same resulting type. */
static void convert_memory_map(const u8 *map, u64 map_size, u64 desc_size, struct boot_info *bi)
{
    u32 n = 0;

    for (u64 off = 0; off + desc_size <= map_size; off += desc_size) {
        struct efi_memory_descriptor d;

        memcpy(&d, map + off, sizeof(d));
        u32 type = e820_type_of(d.type);
        u64 base = d.physical_start, len = d.number_of_pages * PAGE;

        if (len == 0)
            continue;
        if (n > 0 && bi->mmap[n - 1].type == type &&
            bi->mmap[n - 1].base + bi->mmap[n - 1].length == base) {
            bi->mmap[n - 1].length += len;
            continue;
        }
        if (n == BOOT_MMAP_MAX) {
            efi_log("memory map truncated at %u entries\n", n); /* loses memory, never invents it */
            break;
        }
        bi->mmap[n++] =
            (struct e820_entry){.base = base, .length = len, .type = type, .acpi_attrs = 1};
    }
    bi->mmap_count = n;
}

static __noreturn void jump_to_kernel(u64 pml4, u64 entry, struct boot_info *bi)
{
    __asm__ volatile("cli\n\t"
                     "mov $0xFF, %%al\n\t"
                     "out %%al, $0xA1\n\t" /* mask both 8259s, as stage 2 does */
                     "out %%al, $0x21\n\t"
                     "in $0x70, %%al\n\t" /* and NMI: until the kernel's IDT is in, */
                     "or $0x80, %%al\n\t" /* one would vector through the firmware's */
                     "out %%al, $0x70\n\t"
                     "mov %0, %%cr3\n\t"
                     "mov %2, %%rdi\n\t"
                     "jmp *%1"
                     :
                     : "r"(pml4), "r"(entry), "r"((u64)(uptr)bi)
                     : "rax", "rdi", "memory");
    __builtin_unreachable();
}

efi_status efi_main(efi_handle image, struct efi_system_table *system_table);

efi_status efi_main(efi_handle image, struct efi_system_table *system_table)
{
    u64 rsp, cr4;

    st = system_table;
    bs = st->boot_services;
    efi_log("starting\n");

    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & CR4_LA57)
        fail("firmware runs 5-level paging; this kernel uses 4-level\n");

    /* Below 1 GiB: the kernel reads it through its window onto that GiB. */
    struct boot_info *bi = alloc_pages_below(1, BOOT_WINDOW);

    struct efi_loaded_image *li = loaded_image(image);
    struct efi_file *root = open_boot_volume(li);
    u64 kernel_size, cmdline_size;
    const u8 *kernel = read_file(root, u"\\minios\\kernel.elf", "kernel.elf", &kernel_size, true);
    const u8 *cmdline = read_file(root, u"\\minios\\cmdline", "cmdline", &cmdline_size, false);

    if (cmdline) {
        usize n = 0;

        while (n < BOOT_CMDLINE_MAX - 1 && n < cmdline_size && cmdline[n] != '\n' &&
               cmdline[n] != '\r')
            n++;
        memcpy(bi->cmdline, cmdline, n);
    }

    u64 pml4 = build_page_tables();
    u64 entry = load_kernel(kernel, kernel_size, bi);

    load_initrd(root, bi);
    u64 image_base = (uptr)li->image_base;

    efi_log("loader image at %#llx, stack near %#llx\n", (unsigned long long)image_base,
            (unsigned long long)rsp);

    /* The code and stack in use across the CR3 switch, wherever they are. */
    identity_map((u64 *)(uptr)pml4, image_base, image_base + li->image_size);
    identity_map((u64 *)(uptr)pml4, rsp - 2 * PAGE, rsp + PAGE);

    bi->acpi_rsdp = find_acpi_rsdp();
    if (!bi->acpi_rsdp)
        efi_log("no ACPI RSDP in the configuration table\n");
    find_framebuffer(&bi->framebuffer);

    efi_log("kernel %#llx-%#llx, entry %#llx, boot_info at %#llx, cmdline \"%s\"\n",
            (unsigned long long)bi->kernel_phys_start, (unsigned long long)bi->kernel_phys_end,
            (unsigned long long)entry, (unsigned long long)(uptr)bi, bi->cmdline);
    efi_log("initrd %#llx, %llu bytes\n", (unsigned long long)bi->initrd_phys,
            (unsigned long long)bi->initrd_size);

    /* The final memory map. Nothing may allocate (or print) between getting it and
     * ExitBootServices, and the map may still change once: retry on a stale key. */
    u64 capacity = 0, key = 0, desc_size = 0;
    u32 desc_version;
    u8 *map = NULL;

    bs->get_memory_map(&capacity, NULL, &key, &desc_size, &desc_version);
    capacity += 16 * desc_size; /* room for the pool allocation below, and drift */
    if (bs->allocate_pool(EFI_LOADER_DATA, capacity, (void **)&map) != EFI_SUCCESS)
        fail("out of memory for the memory map\n");

    u64 map_size = 0;
    efi_status status = EFI_INVALID_PARAMETER;

    for (int attempt = 0; attempt < 4 && status != EFI_SUCCESS; attempt++) {
        map_size = capacity;
        if (bs->get_memory_map(&map_size, (struct efi_memory_descriptor *)map, &key, &desc_size,
                               &desc_version) != EFI_SUCCESS)
            fail("GetMemoryMap failed\n");
        status = bs->exit_boot_services(image, key);
    }
    if (status != EFI_SUCCESS)
        fail("ExitBootServices failed\n");
    boot_services_active = false;

    convert_memory_map(map, map_size, desc_size, bi);
    bi->boot_drive = 0;
    bi->loader = BOOT_LOADER_UEFI;
    bi->version = BOOT_INFO_VERSION;
    __atomic_store_n(&bi->magic, BOOT_INFO_MAGIC, __ATOMIC_RELEASE); /* written last */

    efi_log("boot services exited, %u memory regions; jumping to the kernel\n", bi->mmap_count);
    jump_to_kernel(pml4, entry, bi);
}
