/* SOS2's UEFI loader (EFI/SOS2/SOS2X64.EFI on the shared SATA disk).
 * It finds the GPT disk it was started from, reads the system image
 * at the start of that disk's sos2 partition
 * (include/boot/pc_image.h), loads the kernel's ELF where it is linked and
 * the resources below 2 GiB, keeps a GOP mode with at least the desktop's
 * 480 lines where the monitor has one, and starts the kernel at its entry,
 * in long mode, with the memory map, the resources, the command line, ACPI's root pointer, the
 * framebuffer and the disk's GUID (include/boot/sos2_boot_info.h), after
 * leaving the firmware's boot services.
 *
 * A trial the boot control block asks for starts the staged image instead,
 * once: the request is cleared on the disk first. An image that cannot
 * start, such as the cleared one an interrupted update leaves, gives way to
 * the other slot's. With neither, the loader names the problem on the
 * screen and returns to the firmware (or GRUB) after a key or a minute. */
#include "efi.h"
#include "pc_image.h"
#include "pc_elf.h"
#include "sos2_boot_info.h"

#define SECTOR        512u
#define PAGE          4096u
/* What the loader hands over lies below 2 GiB, well inside the kernel's boot
 * map (4 GiB). */
#define BELOW_2G      0x7fffffffull
#define SCRATCH_PAGES 16u /* a GPT entry array of at most 64 KiB */
#define READ_CHUNK    (8u << 20)
#define MIN_LINES     480u

static EFI_SYSTEM_TABLE *system_table;
static EFI_BOOT_SERVICES *services;
static const char *problem;
static EFI_STATUS problem_status;
static bool exit_attempted;

static const EFI_GUID loaded_image_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static const EFI_GUID device_path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static const EFI_GUID block_io_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
static const EFI_GUID graphics_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static const EFI_GUID acpi20_guid = EFI_ACPI_20_TABLE_GUID;
static const EFI_GUID acpi10_guid = EFI_ACPI_10_TABLE_GUID;
static const EFI_GUID memory_attribute_guid = EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID;

/* GCC may call these for copies and clears even when freestanding. */
void *memcpy(void *destination, const void *source, size_t size) {
    unsigned char *d = destination;
    const unsigned char *s = source;
    while (size--) *d++ = *s++;
    return destination;
}

void *memset(void *destination, int value, size_t size) {
    unsigned char *d = destination;
    while (size--) *d++ = (unsigned char)value;
    return destination;
}

int memcmp(const void *a, const void *b, size_t size) {
    const unsigned char *x = a, *y = b;
    for (; size; --size, ++x, ++y)
        if (*x != *y) return *x - *y;
    return 0;
}

static void print(const char *text) {
    CHAR16 line[130];
    unsigned n = 0;
    for (;; ++text) {
        if (*text == '\n') line[n++] = '\r';
        if (*text) line[n++] = (unsigned char)*text;
        if (!*text || n >= 126) {
            line[n] = 0;
            system_table->con_out->output_string(system_table->con_out, line);
            n = 0;
        }
        if (!*text) return;
    }
}

static char *append(char *at, char *end, const char *text) {
    while (*text && at < end) *at++ = *text++;
    return at;
}

/* value in base, at least width digits. */
static char *append_number(char *at, char *end, uint64_t value, unsigned base, unsigned width) {
    char digits[20];
    unsigned n = 0;
    do {
        digits[n++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value || n < width);
    while (n && at < end) *at++ = digits[--n];
    return at;
}

static void print_hex(uint64_t value) {
    char text[19];
    *append_number(append(text, text + 18, "0x"), text + 18, value, 16, 1) = 0;
    print(text);
}

static bool fail(const char *why, EFI_STATUS status) {
    problem = why;
    problem_status = status;
    return false;
}

static bool same_guid(const EFI_GUID *a, const EFI_GUID *b) { return !memcmp(a, b, sizeof(*a)); }

static bool crc_matches(const void *data, uint64_t size, uint32_t expected) {
    uint32_t crc;
    return !EFI_ERROR(services->calculate_crc32(data, size, &crc)) && crc == expected;
}

static uint64_t pages_for(uint64_t bytes) { return (bytes + PAGE - 1) / PAGE; }

enum page_use { GPT_BUFFER, IMAGE_HEADER, BOOT_INFO, KERNEL_FILE, KERNEL_IMAGE, RAMDISK, MEMORY_MAP,
                PAGE_USES };
static struct {
    EFI_PHYSICAL_ADDRESS address;
    uint64_t pages;
} allocations[PAGE_USES];

static bool allocate(enum page_use use, uint32_t type, uint64_t pages, EFI_PHYSICAL_ADDRESS *address,
                     const char *why) {
    EFI_STATUS status = services->allocate_pages(
        type, use == KERNEL_IMAGE ? EFI_LOADER_CODE : EFI_LOADER_DATA, pages, address);
    if (EFI_ERROR(status)) return fail(why, status);
    allocations[use].address = *address;
    allocations[use].pages = pages;
    return true;
}

static void release(enum page_use use) {
    if (allocations[use].pages) {
        services->free_pages(allocations[use].address, allocations[use].pages);
        allocations[use].pages = 0;
    }
}

static bool read_sectors(EFI_BLOCK_IO_PROTOCOL *io, uint64_t lba, uint64_t count, void *buffer) {
    EFI_STATUS status = io->read_blocks(io, io->media->media_id, lba, count * SECTOR, buffer);
    return !EFI_ERROR(status) || fail("the boot disk could not be read", status);
}

/* The unique GUID of the GPT partition the loader came from: its device
 * path's hard drive node. */
static bool boot_partition(EFI_HANDLE device, uint8_t guid[16]) {
    const unsigned char *node;
    EFI_STATUS status = services->handle_protocol(device, &device_path_guid, (void **)&node);
    if (EFI_ERROR(status)) return fail("the loader's device has no path", status);
    for (unsigned length; node[0] != DEVICE_PATH_END; node += length) {
        length = node[2] | node[3] << 8;
        if (length < 4) break;
        if (node[0] == DEVICE_PATH_MEDIA && node[1] == MEDIA_HARD_DRIVE && length >= 42 &&
            node[41] == 2) {
            memcpy(guid, node + 24, 16);
            return true;
        }
    }
    return fail("the loader was not started from a GPT partition", 0);
}

struct gpt {
    uint8_t disk_guid[16];
    uint64_t entries_lba;
    uint32_t count, size;
};

/* A whole disk's primary GPT, its header and entries checked by their
 * CRC-32s. Reuse the page-aligned buffer for both block reads. */
static bool read_gpt(EFI_BLOCK_IO_PROTOCOL *io, unsigned char *scratch, struct gpt *gpt) {
    if (!read_sectors(io, 1, 1, scratch)) return false;
    uint32_t header_size, header_crc, entries_crc;
    memcpy(&header_size, scratch + 12, 4);
    memcpy(&header_crc, scratch + 16, 4);
    if (memcmp(scratch, "EFI PART", 8) || header_size < 92 || header_size > SECTOR) return false;
    memset(scratch + 16, 0, 4);
    if (!crc_matches(scratch, header_size, header_crc)) return false;
    memcpy(gpt->disk_guid, scratch + 56, 16);
    memcpy(&gpt->entries_lba, scratch + 72, 8);
    memcpy(&gpt->count, scratch + 80, 4);
    memcpy(&gpt->size, scratch + 84, 4);
    memcpy(&entries_crc, scratch + 88, 4);
    uint64_t bytes = (uint64_t)gpt->count * gpt->size;
    if (gpt->size < 128 || gpt->size % 8 || !gpt->count || bytes > SCRATCH_PAGES * PAGE)
        return false;
    if (!read_sectors(io, gpt->entries_lba, (bytes + SECTOR - 1) / SECTOR, scratch))
        return false;
    return crc_matches(scratch, bytes, entries_crc);
}

/* A GPT entry's name, UTF-16 at byte 56, is exactly name (ASCII). */
static bool partition_named(const unsigned char *entry, const char *name) {
    for (unsigned i = 0; i < 36; ++i) {
        if (entry[56 + 2 * i] != (unsigned char)*name || entry[57 + 2 * i]) return false;
        if (*name) ++name;
    }
    return !*name;
}

struct system_disk {
    EFI_BLOCK_IO_PROTOCOL *io;
    uint8_t guid[16];
    uint64_t first;
};

/* Require exactly one disk containing the loader's partition GUID and
 * exactly one SOS2 installation on it. Cloned disks can share GUIDs. */
static bool find_system(EFI_HANDLE image, unsigned char *scratch, struct system_disk *out) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded;
    EFI_STATUS status = services->handle_protocol(image, &loaded_image_guid, (void **)&loaded);
    if (EFI_ERROR(status)) return fail("the loader cannot see itself", status);
    uint8_t partition[16];
    if (!boot_partition(loaded->device_handle, partition)) return false;
    EFI_HANDLE *handles;
    uint64_t count;
    status = services->locate_handle_buffer(BY_PROTOCOL, &block_io_guid, 0, &count, &handles);
    if (EFI_ERROR(status)) return fail("the firmware lists no disks", status);
    unsigned found = 0;
    for (uint64_t i = 0; i < count && found < 2; ++i) {
        EFI_BLOCK_IO_PROTOCOL *io;
        struct gpt gpt;
        if (EFI_ERROR(services->handle_protocol(handles[i], &block_io_guid, (void **)&io)) ||
            io->media->logical_partition || !io->media->media_present ||
            io->media->block_size != SECTOR || !read_gpt(io, scratch, &gpt))
            continue;
        const unsigned char *system = 0;
        bool mine = false, ambiguous = false;
        static const uint8_t install_type[16] = PC_INSTALL_GUID_BYTES;
        for (uint32_t n = 0; n < gpt.count; ++n) {
            const unsigned char *entry = scratch + (uint64_t)n * gpt.size;
            static const uint8_t unused[16];
            if (!memcmp(entry, unused, sizeof(unused))) continue;
            if (!memcmp(entry + 16, partition, 16)) {
                if (mine) ambiguous = true;
                mine = true;
            }
            bool typed = !memcmp(entry, install_type, 16);
            bool named = partition_named(entry, PC_INSTALL_NAME);
            if (typed != named) ambiguous = true;
            if (typed) {
                if (system) ambiguous = true;
                system = entry;
            }
        }
        if (!mine || ++found > 1) continue;
        if (!system || ambiguous) {
            fail("the boot disk needs one unambiguous SOS2 partition", 0);
            break;
        }
        uint64_t first, last, attributes;
        memcpy(&first, system + 32, 8);
        memcpy(&last, system + 40, 8);
        memcpy(&attributes, system + 48, 8);
        if (!first || first % 8 || attributes || io->media->last_block >= UINT32_MAX ||
            last < first || last > io->media->last_block || last - first + 1 < PC_INSTALL_MIN) {
            fail("the SOS2 partition is invalid", 0);
            break;
        }
        out->io = io;
        memcpy(out->guid, gpt.disk_guid, 16);
        out->first = first;
    }
    services->free_pool(handles);
    if (!found) return fail("the loader's own disk was not found", 0);
    if (found > 1) return fail("two disks hold the same loader partition", 0);
    return out->io != 0;
}

/* The 4 KiB image header of the slot at base (sectors into the partition),
 * checked: magic, version, CRC-32, and every part inside PC_IMAGE_MAX at a
 * 4 KiB boundary, in order. */
static bool read_header(const struct system_disk *disk, uint64_t base,
                        struct pc_image_header *header) {
    if (!read_sectors(disk->io, disk->first + base, PC_IMAGE_HEADER / SECTOR, header)) return false;
    if (memcmp(header->magic, PC_IMAGE_MAGIC, 8))
        return fail("no system image in the slot (possibly an interrupted update)", 0);
    uint32_t expected = header->header_crc;
    header->header_crc = 0;
    bool intact = header->version == PC_IMAGE_VERSION && header->header_size == PC_IMAGE_HEADER &&
                  crc_matches(header, PC_IMAGE_HEADER, expected);
    header->header_crc = expected;
    if (!intact) return fail("the system image's header is damaged", 0);
    if (header->image_size > PC_IMAGE_MAX || header->kernel_offset % PAGE ||
        header->ramdisk_offset % PAGE || header->kernel_offset < PC_IMAGE_HEADER ||
        header->kernel_size < 64 || header->kernel_offset > header->image_size ||
        header->kernel_size > header->image_size - header->kernel_offset ||
        header->ramdisk_offset < header->kernel_offset + header->kernel_size ||
        !header->ramdisk_size || header->ramdisk_offset > header->image_size ||
        header->ramdisk_size > header->image_size - header->ramdisk_offset ||
        memcmp(header->command_line, PC_INSTALL_COMMAND, sizeof(PC_INSTALL_COMMAND)))
        return fail("the system image's layout is invalid", 0);
    return true;
}

/* bytes of the slot at base from offset into memory, in chunks, with a dot each. */
static bool read_part(const struct system_disk *disk, uint64_t base, uint64_t offset,
                      uint64_t bytes, void *buffer) {
    unsigned char *to = buffer;
    uint64_t sectors = (bytes + SECTOR - 1) / SECTOR;
    uint64_t lba = disk->first + base + offset / SECTOR;
    for (uint64_t done = 0; done < sectors;) {
        uint64_t n = sectors - done < READ_CHUNK / SECTOR ? sectors - done : READ_CHUNK / SECTOR;
        if (!read_sectors(disk->io, lba + done, n, to + done * SECTOR)) return false;
        done += n;
        print(".");
    }
    return true;
}

static bool read_elf(const void *file, uint64_t offset, void *out, size_t bytes) {
    memcpy(out, (const unsigned char *)file + offset, bytes);
    return true;
}

/* The kernel's ELF, its loadable segments copied where they are linked
 * (one allocation from the lowest to the highest), the rest zeroed. */
static bool load_kernel(const unsigned char *file, uint64_t size, uint64_t *entry) {
    struct pc_elf_layout layout;
    const char *error = pc_elf_check(file, size, read_elf, &layout);
    if (error) return fail(error, 0);
    EFI_PHYSICAL_ADDRESS base = layout.low & ~(uint64_t)(PAGE - 1);
    uint64_t pages = pages_for(layout.high - base);
    /* Code, which runs (from uefi_start) on the firmware's tables: firmware
     * that marks new pages no-execute or read-only, as it may for a loader
     * declaring NX_COMPAT, has them cleared through its memory attribute
     * protocol. */
    if (!allocate(KERNEL_IMAGE, ALLOCATE_ADDRESS, pages, &base, "no room where the kernel runs")) {
        print("\nThe kernel runs at ");
        print_hex(layout.low);
        print(" to ");
        print_hex(layout.high);
        print(", where the firmware's memory is in use.\n");
        return false;
    }
    EFI_MEMORY_ATTRIBUTE_PROTOCOL *attributes;
    if (!EFI_ERROR(services->locate_protocol(&memory_attribute_guid, 0, (void **)&attributes))) {
        const uint64_t locked = EFI_MEMORY_XP | EFI_MEMORY_RO;
        uint64_t left = 0;
        EFI_STATUS status = attributes->clear_memory_attributes(attributes, base, pages * PAGE, locked);
        if (EFI_ERROR(status) &&
            (EFI_ERROR(attributes->get_memory_attributes(attributes, base, pages * PAGE, &left)) ||
             (left & locked)))
            return fail("the firmware would not let the kernel run", status);
    }
    memset((void *)(uintptr_t)base, 0, pages * PAGE);
    for (unsigned i = 0; i < layout.header.phnum; ++i) {
        struct elf64_program_header p;
        read_elf(file, layout.header.phoff + i * sizeof(p), &p, sizeof(p));
        if (p.type == 1 && p.filesz)
            memcpy((void *)(uintptr_t)p.paddr, file + p.offset, p.filesz);
    }
    *entry = layout.header.entry;
    return true;
}

static bool crc32(const void *data, uint32_t size, uint32_t *crc) {
    return !EFI_ERROR(services->calculate_crc32(data, size, crc));
}

static uint64_t control_lba(const struct system_disk *disk) {
    return disk->first + PC_SLOT_SECTORS + PC_CONTROL_OFFSET / SECTOR;
}

/* The boot control block, in block (a page-aligned sector), checked. */
static bool read_control(const struct system_disk *disk, unsigned char *block,
                         struct pc_boot_control *control) {
    if (!read_sectors(disk->io, control_lba(disk), 1, block)) return false;
    memcpy(control, block, sizeof(*control));
    return pc_control_valid(control, crc32);
}

static bool write_control(const struct system_disk *disk, unsigned char *block,
                          struct pc_boot_control *control) {
    if (!pc_control_seal(control, crc32)) return false;
    memset(block, 0, SECTOR);
    memcpy(block, control, sizeof(*control));
    EFI_BLOCK_IO_PROTOCOL *io = disk->io;
    EFI_LBA lba = control_lba(disk);
    return !EFI_ERROR(io->write_blocks(io, io->media->media_id, lba, SECTOR, block)) &&
           !EFI_ERROR(io->flush_blocks(io));
}

/* The image of the slot at base: its kernel loaded where it runs and its
 * resources below 2 GiB, both checked. */
static bool load_slot(const struct system_disk *disk, uint64_t base,
                      struct pc_image_header *header, uint64_t *entry,
                      EFI_PHYSICAL_ADDRESS *ramdisk) {
    if (!read_header(disk, base, header)) return false;
    EFI_PHYSICAL_ADDRESS file;
    if (!allocate(KERNEL_FILE, ALLOCATE_ANY_PAGES, pages_for(header->kernel_size), &file,
                  "no memory for the kernel") ||
        !read_part(disk, base, header->kernel_offset, header->kernel_size, (void *)(uintptr_t)file))
        return false;
    if (!crc_matches((void *)(uintptr_t)file, header->kernel_size, header->kernel_crc))
        return fail("the kernel is damaged", 0);
    if (!load_kernel((const unsigned char *)(uintptr_t)file, header->kernel_size, entry))
        return false;
    release(KERNEL_FILE);
    *ramdisk = BELOW_2G;
    if (!allocate(RAMDISK, ALLOCATE_MAX_ADDRESS, pages_for(header->ramdisk_size), ramdisk,
                  "no memory below 2 GiB for the system's resources") ||
        !read_part(disk, base, header->ramdisk_offset, header->ramdisk_size,
                   (void *)(uintptr_t)*ramdisk))
        return false;
    if (!crc_matches((void *)(uintptr_t)*ramdisk, header->ramdisk_size, header->ramdisk_crc))
        return fail("the system's resources are damaged", 0);
    return true;
}

static void unload(void) {
    release(KERNEL_FILE);
    release(KERNEL_IMAGE);
    release(RAMDISK);
}


/* Keep a usable firmware mode. Prefer the smallest BGR mode with at least
 * MIN_LINES lines. If all are shorter, keep a current BGR mode or choose
 * the largest BGR mode available. */
static bool choose_screen(struct sos2_boot_info *info) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    EFI_STATUS status = services->locate_protocol(&graphics_guid, 0, (void **)&gop);
    if (EFI_ERROR(status)) return fail("the firmware has no graphics output", status);
    bool supported = gop->mode->info->pixel_format == PIXEL_BLUE_GREEN_RED_RESERVED;
    if (!supported || gop->mode->info->vertical_resolution < MIN_LINES) {
        uint64_t best = 0;
        uint32_t best_mode = 0;
        bool tall = false;
        for (uint32_t mode = 0; mode < gop->mode->max_mode; ++mode) {
            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *m;
            uint64_t size;
            if (EFI_ERROR(gop->query_mode(gop, mode, &size, &m))) continue;
            uint64_t area = (uint64_t)m->horizontal_resolution * m->vertical_resolution;
            bool enough = m->vertical_resolution >= MIN_LINES;
            if (m->pixel_format == PIXEL_BLUE_GREEN_RED_RESERVED && area &&
                (enough ? !tall || area < best : !supported && !tall && area > best)) {
                best = area;
                best_mode = mode;
                tall = enough;
            }
            services->free_pool(m);
        }
        if (best) gop->set_mode(gop, best_mode);
    }
    const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *m = gop->mode->info;
    if (m->pixel_format != PIXEL_BLUE_GREEN_RED_RESERVED)
        return fail("the screen is not 32-bit blue-green-red, which SOS2 draws", 0);
    info->framebuffer = gop->mode->frame_buffer_base;
    info->framebuffer_size = gop->mode->frame_buffer_size;
    info->width = m->horizontal_resolution;
    info->height = m->vertical_resolution;
    if (m->pixels_per_scan_line > UINT32_MAX / 4)
        return fail("the screen's framebuffer is invalid", 0);
    info->stride = m->pixels_per_scan_line * 4;
    info->format = SOS2_PIXEL_XRGB8888;
    if (!info->width || !info->height || m->pixels_per_scan_line < m->horizontal_resolution ||
        (uint64_t)info->stride * info->height > info->framebuffer_size)
        return fail("the screen's framebuffer is invalid", 0);
    return true;
}

static uint64_t acpi_root(void) {
    const EFI_CONFIGURATION_TABLE *tables = system_table->configuration_table;
    for (uint64_t i = 0; i < system_table->table_count; ++i)
        if (same_guid(&tables[i].vendor_guid, &acpi20_guid))
            return (uintptr_t)tables[i].vendor_table;
    for (uint64_t i = 0; i < system_table->table_count; ++i)
        if (same_guid(&tables[i].vendor_guid, &acpi10_guid))
            return (uintptr_t)tables[i].vendor_table;
    return 0;
}

/* The firmware's memory map as the kernel's RAM, sorted and merged: what
 * the firmware's boot services used, the loader's allocations (the kernel
 * and its resources keep out of the page pool themselves) and free memory.
 * Everything else stays out of it. No boot service may be called here: it
 * runs between reading the map and leaving boot services. */
static bool kernel_memory_map(const unsigned char *map, uint64_t size, uint64_t descriptor_size,
                              struct sos2_boot_info *info) {
    if (descriptor_size < sizeof(EFI_MEMORY_DESCRIPTOR) || size % descriptor_size) return false;
    uint32_t n = 0;
    struct sos2_memmap_entry *entries = info->memmap;
    for (uint64_t offset = 0; offset + descriptor_size <= size; offset += descriptor_size) {
        const EFI_MEMORY_DESCRIPTOR *d = (const void *)(map + offset);
        if (d->type != EFI_LOADER_CODE && d->type != EFI_LOADER_DATA &&
            d->type != EFI_BOOT_SERVICES_CODE && d->type != EFI_BOOT_SERVICES_DATA &&
            d->type != EFI_CONVENTIONAL_MEMORY)
            continue;
        uint64_t start = d->physical_start;
        if (d->pages > (UINT64_MAX - start) / PAGE) return false;
        uint64_t end = start + d->pages * PAGE;
        if (end == start) continue;
        uint32_t at = 0;
        while (at < n && entries[at].address < start) ++at;
        if (at && entries[at - 1].address + entries[at - 1].size == start) {
            entries[at - 1].size += end - start;
            if (at < n && entries[at].address == end) {
                entries[at - 1].size += entries[at].size;
                for (uint32_t i = at; i + 1 < n; ++i) entries[i] = entries[i + 1];
                --n;
            }
            continue;
        }
        if (at < n && entries[at].address == end) {
            entries[at].address = start;
            entries[at].size += end - start;
            continue;
        }
        if (n == SOS2_BOOT_MEMMAP_MAX) return false;
        for (uint32_t i = n; i > at; --i) entries[i] = entries[i - 1];
        entries[at] = (struct sos2_memmap_entry){start, end - start, SOS2_MEMMAP_RAM, 0};
        ++n;
    }
    info->memmap_entries = n;
    return n != 0;
}

/* Everything up to leaving boot services; false with problem set when the
 * system cannot start. */
static bool start(EFI_HANDLE image) {
    EFI_PHYSICAL_ADDRESS scratch_address, header_address, info_address = BELOW_2G;
    if (!allocate(GPT_BUFFER, ALLOCATE_ANY_PAGES, SCRATCH_PAGES, &scratch_address,
                  "no memory for the loader") ||
        !allocate(IMAGE_HEADER, ALLOCATE_ANY_PAGES, 1, &header_address, "no memory for the loader") ||
        !allocate(BOOT_INFO, ALLOCATE_MAX_ADDRESS, pages_for(sizeof(struct sos2_boot_info)), &info_address,
                  "no memory below 2 GiB for the boot information"))
        return false;
    struct system_disk disk = {0};
    struct pc_image_header *header = (void *)(uintptr_t)header_address;
    unsigned char *scratch = (unsigned char *)(uintptr_t)scratch_address;
    if (!find_system(image, scratch, &disk)) return false;

    /* A trial runs once: its request goes before it starts, and one that
     * cannot be cleared is not tried. */
    struct pc_boot_control control;
    bool trial = read_control(&disk, scratch, &control) && control.trial == 1 &&
                 control.trial_minutes >= 1 && control.trial_minutes <= PC_TRIAL_MINUTES_MAX;
    if (trial) {
        control.trial = 0;
        trial = write_control(&disk, scratch, &control);
    }
    uint64_t base = trial ? PC_SLOT_SECTORS : 0, entry;
    EFI_PHYSICAL_ADDRESS ramdisk;
    print(trial ? "Trying the staged SOS2" : "Loading SOS2");
    bool loaded = load_slot(&disk, base, header, &entry, &ramdisk);
    if (loaded && trial && header->header_crc != control.trial_header_crc)
        loaded = fail("the staged image is not the one the trial asked for", 0);
    if (!loaded) {
        print("\n");
        print(base ? "The staged image cannot start: " : "The installed image cannot start: ");
        print(problem);
        print(".\n");
        unload();
        trial = false;
        base = base ? 0 : PC_SLOT_SECTORS;
        print(base ? "Loading the staged SOS2" : "Loading SOS2");
        if (!load_slot(&disk, base, header, &entry, &ramdisk)) return false;
    }
    print("\n");

    struct sos2_boot_info *info = (void *)(uintptr_t)info_address;
    memset(info, 0, sizeof(*info));
    info->magic = SOS2_BOOT_INFO_MAGIC;
    info->version = SOS2_BOOT_INFO_VERSION;
    info->size = sizeof(*info);
    info->rsdp = acpi_root();
    if (!info->rsdp) return fail("the firmware gives no ACPI tables", 0);
    info->module = ramdisk;
    info->module_size = header->ramdisk_size;
    memcpy(info->disk_guid, disk.guid, 16);
    info->install_lba = (uint32_t)disk.first;
    memcpy(info->command_line, header->command_line, sizeof(info->command_line));
    info->command_line[sizeof(info->command_line) - 1] = 0;
    if (trial) {
        char *end = info->command_line + sizeof(info->command_line) - 1;
        char *at = info->command_line;
        while (*at) ++at;
        at = append(at, end, " sos2.trial=");
        at = append_number(at, end, control.trial_minutes, 10, 1);
        at = append(at, end, ",");
        at = append_number(at, end, control.trial_header_crc, 16, 8);
        *at = 0;
    }
    if (!choose_screen(info)) return false;

    /* The map, then leaving boot services with its key; a map that changed
     * meanwhile is read again (nothing may be allocated in between). */
    uint64_t capacity = 0, key, descriptor_size = sizeof(EFI_MEMORY_DESCRIPTOR);
    uint32_t version;
    unsigned char *map = 0;
    EFI_STATUS status;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint64_t size = capacity;
        status = services->get_memory_map(&size, (EFI_MEMORY_DESCRIPTOR *)map, &key,
                                          &descriptor_size, &version);
        if (status == EFI_BUFFER_TOO_SMALL) {
            /* UEFI 2.10 §7.4.6 forbids memory allocation/deallocation once
             * ExitBootServices has been attempted. */
            if (exit_attempted)
                return fail("the firmware's memory map grew after ExitBootServices", status);
            EFI_PHYSICAL_ADDRESS address;
            if (descriptor_size < sizeof(EFI_MEMORY_DESCRIPTOR) || size > UINT64_MAX - (PAGE - 1) ||
                descriptor_size > (UINT64_MAX - (PAGE - 1) - size) / 64)
                return fail("the firmware's memory map size is invalid", 0);
            capacity = size + 64 * descriptor_size;
            release(MEMORY_MAP);
            if (!allocate(MEMORY_MAP, ALLOCATE_ANY_PAGES, pages_for(capacity), &address,
                          "no memory for the memory map")) return false;
            map = (void *)(uintptr_t)address;
            continue;
        }
        if (EFI_ERROR(status)) return fail("the firmware's memory map cannot be read", status);
        if (!kernel_memory_map(map, size, descriptor_size, info))
            return fail("the firmware's memory map is too fragmented", 0);
        exit_attempted = true;
        status = services->exit_boot_services(image, key);
        if (!EFI_ERROR(status)) {
            __asm__ volatile("cli\n\t"
                             "jmp *%0" ::"r"(entry),
                             "D"(info)
                             : "memory");
            __builtin_unreachable();
        }
    }
    return fail("the firmware would not hand over the machine", status);
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *table) {
    system_table = table;
    services = table->boot_services;
    services->set_watchdog_timer(0, 0, 0, 0);
    print("SOS2\n");
    if (!start(image)) {
        /* A failed ExitBootServices may already have stopped memory, console
         * and event services (UEFI 2.10, 7.4.6). */
        if (exit_attempted) return problem_status ? problem_status : EFI_LOAD_ERROR;
        for (enum page_use use = GPT_BUFFER; use < PAGE_USES; ++use) release(use);
        print("\nSOS2 cannot start: ");
        print(problem);
        if (problem_status) {
            print(" (status ");
            print_hex(problem_status);
            print(")");
        }
        print(".\nReturning to the firmware after a key or a minute.\n");
        table->con_in->reset(table->con_in, 0);
        for (unsigned tenths = 0; tenths < 600; ++tenths) {
            if (!EFI_ERROR(services->check_event(table->con_in->wait_for_key))) break;
            services->stall(100000);
        }
    }
    return problem_status ? problem_status : EFI_LOAD_ERROR;
}
