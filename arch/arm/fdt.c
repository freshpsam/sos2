#include "arm.h"
#include "boot/arguments.h"
#include "boot/layout.h"
#include "platform.h"
#include "wire.h"

/* Root-bus devices, RAM, reserved memory and a firmware-owned simplefb only.
 * No general bus address translation is attempted. The chosen/reserved-memory
 * containers must explicitly declare an identity mapping with empty ranges.
 * lk2nd's handoff does this: lk2nd/display/simplefb.c in msm8916-mainline/lk2nd.
 */
static bool single_string(const unsigned char *p, size_t n) {
    return n && memchr(p, 0, n) == p + n - 1;
}

static bool string_list(const unsigned char *p, size_t n) {
    if (!n || p[n - 1]) return false;
    for (size_t at = 0; at < n; at += strlen((const char *)p + at) + 1)
        if (!p[at]) return false;
    return true;
}

/* The value's text up to its first NUL, or all of it, equals s: how Linux
 * reads a status (strcmp in of_device_is_available). */
static bool text_is(const unsigned char *p, size_t n, const char *s) {
    size_t length = strlen(s);
    return n >= length && !memcmp(p, s, length) && (n == length || !p[length]);
}

/* Whether a string_list has s. */
static bool compatible(const unsigned char *p, size_t n, const char *s) {
    for (size_t at = 0; at < n; at += strlen((const char *)p + at) + 1)
        if (!strcmp((const char *)p + at, s)) return true;
    return false;
}

static uint64_t cells(const unsigned char *p, unsigned count) {
    uint64_t v = 0;
    while (count--) {
        v = (v << 32) | be32(p);
        p += 4;
    }
    return v;
}

/* A property of one cell; 0 for one of another length. */
static uint32_t cell(const unsigned char *p, uint32_t length) { return length == 4 ? be32(p) : 0; }

static bool add_region(struct memory_region *regions, size_t *count, size_t max, uint64_t address,
                       uint64_t size) {
    if (!size || size > UINT64_MAX - address || *count == max) return false;
    regions[(*count)++] = (struct memory_region){address, size};
    return true;
}

struct node {
    unsigned ac, sc, parent_ac, parent_sc;
    const unsigned char *reg, *format;
    uint32_t reg_length, format_length, width, height, stride;
    uint32_t phandle, memory_region;
    bool virtio, memory, disabled, simplefb, pl061, gpio_keys;
    uint32_t key_code, key_gpio[2];
    bool chosen, reserved_container, ranges_empty, children_started;
    bool cpus, cpu, cpu_psci, psci, psci_standard;
#ifdef SOS2_BOARD_GTA7LITE
    bool gicv3;
#endif
    enum cpu_boot_method method;
    uint32_t cpu_on;
};

struct reservation_reference {
    uint32_t phandle;
    uint64_t address, size;
};

static bool reg_shape(const struct node *n, unsigned *bytes) {
    if (!n->reg || n->parent_ac < 1 || n->parent_ac > 2 || n->parent_sc < 1 || n->parent_sc > 2)
        return false;
    *bytes = 4 * (n->parent_ac + n->parent_sc);
    return n->reg_length && !(n->reg_length % *bytes);
}

static bool framebuffer(const struct node *n, struct platform_devices *d,
                        const struct reservation_reference *refs, size_t ref_count) {
    unsigned bytes;
    uint64_t address = 0, size = 0;
    if (!n->width || !n->height || n->width > 8192 || n->height > 8192 || !n->format ||
        !single_string(n->format, n->format_length))
        return false;
    if (n->reg) {
        if (!reg_shape(n, &bytes) || n->reg_length != bytes) return false;
        address = cells(n->reg, n->parent_ac);
        size = cells(n->reg + 4 * n->parent_ac, n->parent_sc);
    }
    /* memory-region is authoritative when present, per the simplefb binding. */
    if (n->memory_region) {
        bool found = false;
        for (size_t i = 0; i < ref_count; ++i)
            if (refs[i].phandle == n->memory_region) {
                if (found) return false;
                address = refs[i].address;
                size = refs[i].size;
                found = true;
            }
        if (!found) return false;
    }
    if (!address || !size || size > 64u * 1024u * 1024u || address > UINTPTR_MAX - (size - 1))
        return false;
    enum pixel_format format;
    unsigned bpp;
    if (!strcmp((const char *)n->format, "r5g6b5")) {
        format = PIXEL_RGB565;
        bpp = 2;
    } else if (!strcmp((const char *)n->format, "r8g8b8")) {
        format = PIXEL_RGB888;
        bpp = 3;
    } else if (!strcmp((const char *)n->format, "x8r8g8b8")) {
        format = PIXEL_XRGB8888;
        bpp = 4;
    } else if (!strcmp((const char *)n->format, "a8r8g8b8")) {
        format = PIXEL_ARGB8888;
        bpp = 4;
    } else return false;
    uint64_t needed = (uint64_t)n->stride * n->height;
    if (n->stride < (uint64_t)n->width * bpp || !needed || needed > size || needed > SIZE_MAX)
        return false;
    /* The 24-bit format uses byte stores; 16/32-bit surfaces need alignment. */
    if (bpp != 3 && ((address % bpp) || (n->stride % bpp))) return false;
    d->framebuffer = (struct framebuffer){.pixels = (void *)(uintptr_t)address,
                                          .width = n->width,
                                          .height = n->height,
                                          .stride = n->stride,
                                          .format = format};
    d->framebuffer_size = size;
    return true;
}

bool fdt_discover(const void *blob, struct platform_devices *d) {
    if (!d) return false;
    *d = (struct platform_devices){0};
    if (!blob) return false;
    const unsigned char *b = blob;
    if (be32(b) != 0xd00dfeed) return false;
    uint32_t total = be32(b + 4), off = be32(b + 8), strings_off = be32(b + 12),
             reserve_off = be32(b + 16);
    uint32_t strings_size = be32(b + 32), structure_size = be32(b + 36);
    if (be32(b + 20) < 17 || be32(b + 24) > 17 || total < 40 || total > 2 * 1024 * 1024 ||
        off < 40 || (off & 3) || off > total || (structure_size & 3) ||
        structure_size > total - off || strings_off < 40 || strings_off > total ||
        strings_size > total - strings_off || reserve_off < 40 || (reserve_off & 7) ||
        reserve_off > total)
        return false;
    const struct memory_region structure = {off, structure_size},
                               names = {strings_off, strings_size};
    if (regions_overlap(structure, names)) return false;
    size_t reserve = reserve_off;
    for (;;) {
        const struct memory_region entry = {reserve, 16};
        if (reserve > total || total - reserve < 16 || regions_overlap(entry, structure) ||
            regions_overlap(entry, names))
            return false;
        uint64_t address = be64(b + reserve), size = be64(b + reserve + 8);
        reserve += 16;
        /* Like Linux, a zero size ends the map (libfdt writes all zeros). */
        if (!size) break;
        if (!add_region(d->reserved_regions, &d->reserved_region_count, MAX_RESERVED_REGIONS,
                        address, size))
            return false;
    }
    const unsigned char *p = b + off, *end = p + structure_size, *strings = b + strings_off;
    struct node stack[16], candidate = {0};
    struct reservation_reference refs[MAX_RESERVED_REGIONS];
    size_t ref_count = 0;
    uint64_t initrd_end = 0;
    uintptr_t gpio = 0;
    uint32_t gpio_phandle = 0, power_key[2] = {0}; /* the key's controller and pin */
    int depth = -1;
    bool root_seen = false;
    while ((size_t)(end - p) >= 4) {
        uint32_t token = be32(p);
        p += 4;
        if (token == 1) {
            if (depth == 15 || (depth < 0 && root_seen)) return false;
            if (depth < 0) root_seen = true;
            struct node next = {.ac = 2, .sc = 1};
            if (depth >= 0) {
                next.parent_ac = stack[depth].ac;
                next.parent_sc = stack[depth].sc;
                next.disabled = stack[depth].disabled;
                stack[depth].children_started = true;
            }
            size_t n = 0;
            while (p + n < end && p[n]) ++n;
            if (p + n == end) return false;
            size_t padded = (n + 4) & ~(size_t)3;
            if (padded > (size_t)(end - p)) return false;
            if (depth == -1 && n) return false;
            if (depth == 0) {
                next.chosen = !strcmp((const char *)p, "chosen");
                next.reserved_container = !strcmp((const char *)p, "reserved-memory");
                next.cpus = !strcmp((const char *)p, "cpus");
            }
            stack[++depth] = next;
            p += padded;
        } else if (token == 3) {
            if (depth < 0 || stack[depth].children_started || (size_t)(end - p) < 8) return false;
            uint32_t len = be32(p), name_off = be32(p + 4);
            p += 8;
            /* Check before rounding: len+3 can wrap size_t on ARM32. */
            if (len > (size_t)(end - p)) return false;
            size_t padded = ((size_t)len + 3) & ~(size_t)3;
            if (padded > (size_t)(end - p) || name_off >= strings_size ||
                !memchr(strings + name_off, 0, strings_size - name_off))
                return false;
            const char *name = (const char *)strings + name_off;
            struct node *n = &stack[depth];
            if (!strcmp(name, "#address-cells")) {
                if (len != 4) return false;
                n->ac = be32(p);
            } else if (!strcmp(name, "#size-cells")) {
                if (len != 4) return false;
                n->sc = be32(p);
            } else if (!strcmp(name, "reg")) {
                n->reg = p;
                n->reg_length = len;
            } else if (!strcmp(name, "ranges")) {
                n->ranges_empty = !len;
            } else if (!strcmp(name, "compatible")) {
                if (!string_list(p, len)) return false;
                n->virtio = compatible(p, len, "virtio,mmio");
                n->simplefb = compatible(p, len, "simple-framebuffer");
                n->pl061 = compatible(p, len, "arm,pl061");
                n->gpio_keys = compatible(p, len, "gpio-keys");
                n->psci_standard =
                    compatible(p, len, "arm,psci-0.2") || compatible(p, len, "arm,psci-1.0");
                n->psci = n->psci_standard || compatible(p, len, "arm,psci");
#ifdef SOS2_BOARD_GTA7LITE
                n->gicv3 = compatible(p, len, "arm,gic-v3");
#endif
#ifdef SOS2_PHONE
                if (!depth) d->board_tree = compatible(p, len, SOS2_BOARD_COMPATIBLE);
#endif
            } else if (!strcmp(name, "bootargs") && depth == 1 && n->chosen) {
                if (!single_string(p, len)) return false;
                if (!boot_arguments_own(d->bootargs, sizeof(d->bootargs), (const char *)p))
                    panic("sos2.* boot arguments: too long");
            } else if (depth == 1 && n->chosen &&
                       (!strcmp(name, "linux,initrd-start") || !strcmp(name, "linux,initrd-end"))) {
                uint64_t *at = !strcmp(name, "linux,initrd-end") ? &initrd_end : &d->initrd.start;
                if ((len != 4 && len != 8) || *at) return false;
                *at = cells(p, len / 4);
#ifdef SOS2_BOARD_GTA7LITE
            } else if (depth == 1 && n->chosen && !strcmp(name, "atag,videolfb")) {
                /* LK's raw little-endian struct tag_videolfb: u64 fb_base,
                 * u32 islcmfound, fps and vram, then the LCM driver's name.
                 * Anything shorter or unterminated is not one. */
                if (len > 20 && memchr(p + 20, 0, len - 20)) {
                    d->videolfb_base = le64(p);
                    d->videolfb_vram = le32(p + 16);
                    size_t n = strlen((const char *)p + 20);
                    if (n >= sizeof(d->lcm_name)) n = sizeof(d->lcm_name) - 1;
                    memcpy(d->lcm_name, p + 20, n);
                    d->lcm_name[n] = 0;
                }
            } else if (depth == 1 && n->chosen && !strcmp(name, "ram_console")) {
                /* LK's raw little-endian struct mem_desc_t: start, size, type
                 * (1: SRAM) and the memory info's offset. Only a small SRAM
                 * buffer below DRAM is taken. */
                if (len == 16 && le32(p + 8) == 1 && le32(p) && le32(p + 4) >= 64 &&
                    le32(p + 4) <= 0x10000 && le32(p) < 0x40000000u - le32(p + 4)) {
                    d->ram_console_start = le32(p);
                    d->ram_console_size = le32(p + 4);
                }
#endif
            } else if (!strcmp(name, "device_type")) {
                n->memory = len == 7 && !memcmp(p, "memory", 7);
                n->cpu = len == 4 && !memcmp(p, "cpu", 4);
            } else if (!strcmp(name, "enable-method")) {
                if (!single_string(p, len)) return false;
                n->cpu_psci = !strcmp((const char *)p, "psci");
            } else if (!strcmp(name, "method")) {
                if (!single_string(p, len)) return false;
                n->method = !strcmp((const char *)p, "smc")   ? CPU_BOOT_SMC
                            : !strcmp((const char *)p, "hvc") ? CPU_BOOT_HVC
                                                             : CPU_BOOT_NONE;
            } else if (!strcmp(name, "cpu_on")) {
                if (len != 4) return false;
                n->cpu_on = be32(p);
            } else if (!strcmp(name, "status")) {
                /* MediaTek's LK writes "okay" without its NUL into nodes it enables
                 * (reserve-memory-sspm_share and scp@10500000 on the Galaxy Tab A7
                 * Lite); Linux reads status as a C string. */
                n->disabled = n->disabled || !(text_is(p, len, "okay") || text_is(p, len, "ok"));
            } else if (!strcmp(name, "width")) {
                n->width = cell(p, len);
            } else if (!strcmp(name, "height")) {
                n->height = cell(p, len);
            } else if (!strcmp(name, "stride")) {
                n->stride = cell(p, len);
            } else if (!strcmp(name, "format")) {
                n->format = p;
                n->format_length = len;
            } else if (!strcmp(name, "memory-region")) {
                /* No phandle is all ones: a bad reference finds none. */
                uint32_t reference = cell(p, len);
                n->memory_region = reference ? reference : UINT32_MAX;
            } else if (depth == 2 && stack[1].gpio_keys && !strcmp(name, "linux,code")) {
                if (len != 4) return false;
                n->key_code = be32(p);
            } else if (depth == 2 && stack[1].gpio_keys && !strcmp(name, "gpios")) {
                /* <controller pin flags>. Other layouts are not a key SOS2 reads. */
                if (len == 12) {
                    n->key_gpio[0] = be32(p);
                    n->key_gpio[1] = be32(p + 4);
                }
            } else if (!strcmp(name, "phandle") || !strcmp(name, "linux,phandle")) {
                if (len != 4 || !be32(p) || be32(p) == UINT32_MAX ||
                    (n->phandle && n->phandle != be32(p)))
                    return false;
                n->phandle = be32(p);
            }
            p += padded;
        } else if (token == 2) {
            if (depth < 0) return false;
            struct node *n = &stack[depth];
#ifdef SOS2_BOARD_GTA7LITE
            if (!n->disabled && n->gicv3) d->gicv3 = true;
#endif
            if (!n->disabled && depth == 2 && stack[1].cpus && n->cpu) {
                if (!n->reg || n->parent_ac < 1 || n->parent_ac > 2 || n->parent_sc ||
                    n->reg_length != n->parent_ac * 4)
                    return false;
                uint64_t id = cells(n->reg, n->parent_ac);
                if (id > 0xffffff) return false;
                for (unsigned i = 0; i < d->cpu_count; ++i)
                    if (d->cpu_mpidr[i] == id) return false;
                if (n->cpu_psci && d->cpu_count < MAX_BOOT_CPUS)
                    d->cpu_mpidr[d->cpu_count++] = (uint32_t)id;
            }
            if (!n->disabled && n->psci) {
                if (d->psci_method || !n->method) return false;
                d->psci_method = n->method;
                d->psci_cpu_on = n->psci_standard ? 0x84000003 : n->cpu_on;
                if (!d->psci_cpu_on || (d->psci_cpu_on & (1u << 30)))
                    return false; /* SMC32 only. */
            }
            if (!n->disabled && depth == 2 && stack[1].gpio_keys && n->key_code == 116 &&
                !power_key[0])
                memcpy(power_key, n->key_gpio, sizeof(power_key));
            bool reserved = depth == 2 && stack[1].reserved_container && !n->disabled;
            if (reserved && n->reg && !stack[1].ranges_empty) return false;
            if (!n->disabled &&
                ((depth == 1 && (n->virtio || n->memory || n->pl061)) || (reserved && n->reg))) {
                unsigned bytes;
                if (!reg_shape(n, &bytes)) return false;
                for (uint32_t offset = 0; offset < n->reg_length; offset += bytes) {
                    uint64_t address = cells(n->reg + offset, n->parent_ac);
                    uint64_t size = cells(n->reg + offset + 4 * n->parent_ac, n->parent_sc);
                    if (size > UINT64_MAX - address) return false;
                    if (!size) {
                        /* Like Linux, skip empty RAM and reservation tuples: CAF-LK-derived
                         * loaders such as lk2nd may append SMEM banks after the zero-size
                         * /memory placeholder instead of replacing it, and an empty
                         * reservation reserves nothing. */
                        if (reserved || n->memory) continue;
                        return false;
                    }
                    if (reserved) {
                        if (!add_region(d->reserved_regions, &d->reserved_region_count,
                                        MAX_RESERVED_REGIONS, address, size))
                            return false;
                        if (n->phandle) {
                            if (n->reg_length != bytes || ref_count == MAX_RESERVED_REGIONS)
                                return false;
                            for (size_t i = 0; i < ref_count; ++i)
                                if (refs[i].phandle == n->phandle) return false;
                            refs[ref_count++] =
                                (struct reservation_reference){n->phandle, address, size};
                        }
                    } else if (n->memory) {
                        if (!add_region(d->ram_regions, &d->ram_region_count, MAX_RAM_REGIONS,
                                        address, size))
                            return false;
                    } else if (!offset) {
                        if (address > UINTPTR_MAX) return false;
                        if (n->pl061 && !gpio) {
                            gpio = (uintptr_t)address;
                            gpio_phandle = n->phandle;
                        }
                        if (n->virtio) {
                            if (d->virtio_count == MAX_VIRTIO) return false;
                            d->virtio[d->virtio_count++] = (uintptr_t)address;
                        }
                    }
                }
            }
            if (!n->disabled && n->simplefb && (depth == 1 || (depth == 2 && stack[1].chosen))) {
                if (depth == 2 && !stack[1].ranges_empty) return false;
                if (candidate.simplefb) return false;
                candidate = *n;
            }
            --depth;
        } else if (token == 9) {
            if (depth != -1 || !root_seen) return false;
            if (candidate.simplefb && !framebuffer(&candidate, d, refs, ref_count)) return false;
            if (power_key[0] && power_key[0] == gpio_phandle && power_key[1] < 8) {
                d->power_key_gpio = gpio;
                d->power_key_pin = power_key[1];
            }
            d->dtb = (struct memory_region){(uintptr_t)blob, total};
            /* Half a ramdisk, or one that ends before it starts, is refused
             * by its size of 0 at another start (kernel/boot/memory.c). */
            if (initrd_end > d->initrd.start) d->initrd.size = initrd_end - d->initrd.start;
            return true;
        } else if (token != 4) return false;
    }
    return false;
}
