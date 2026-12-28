# One kernel for each machine: the shared kernel, its processor's code (arch/)
# and its own drivers (boards/), in build/kernel/<machine>. ARM32 serves
# QEMU, the Redmi 2 and the Nexus 5; arm64 QEMU and the Galaxy Tab A7 Lite;
# x64 QEMU's microvm and PCs; x86 the v86 emulator's PC.

# The distro's tools: ARM32's arm-none-eabi toolchain, and for the others its
# GCC and binutils through tools/toolchain.py's shims, which a kernel
# object waits for when its prefix is theirs.
SYSTEM_TOOLS := $(CURDIR)/build/system-tools
ARM32_PREFIX ?= arm-none-eabi-
ARM64_PREFIX ?= $(SYSTEM_TOOLS)/aarch64-none-elf/bin/aarch64-none-elf-
X64_PREFIX ?= $(SYSTEM_TOOLS)/x86_64-elf/bin/x86_64-elf-
X86_PREFIX ?= $(SYSTEM_TOOLS)/i686-elf/bin/i686-elf-
# Written again by every make (unchanged shims keep their times): they name
# the distro GCC's own header directory, which its upgrades move.
$(SYSTEM_TOOLS)/%-gcc: FORCE
	$(PYTHON) -m tools.toolchain $(notdir $*)
.PHONY: FORCE
FORCE:

KERNEL_FLAGS := -std=c11 -O2 -g -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
    -fno-unwind-tables -fno-asynchronous-unwind-tables -mgeneral-regs-only -ffunction-sections -fdata-sections \
    -Wall -Wextra -Werror -MMD -MP -iquote kernel -iquote arch -iquote boards -iquote sdk -Isdk/include -Ikernel/libc \
    -Ikernel/net/lwip -Ithird_party/lwip/src/include -Ithird_party/lzma \
    -Ithird_party/littlefs -DLFS_CONFIG=storage/lfs_config.h
ARM32_FLAGS := -marm -mfloat-abi=soft -mno-unaligned-access -Iarch/arm32/include
# Translation is off until vm_init, so data accesses are Device memory: never
# unaligned, and no exclusive or outline atomics (kernel data stays uncached).
ARM64_FLAGS := -mcpu=cortex-a53 -mstrict-align -mno-outline-atomics -mfix-cortex-a53-835769 \
    -mfix-cortex-a53-843419 -Iarch/arm64/include
ARM64_LINK := -Wl,--fix-cortex-a53-843419
# Kernel code runs with interrupts masked and general registers only;
# -mno-red-zone keeps the convention all the same.
X64_FLAGS := -m64 -march=x86-64-v2 -mtune=generic -mno-red-zone -mcmodel=small -Iarch/x64/include
X64_LINK := -Wl,-z,max-page-size=4096
# As on x64; 4-byte stack alignment, which GCC then realigns for whatever
# needs more, so that the assembly's frames need not keep 16.
X86_FLAGS := -m32 -march=i686 -mtune=generic -mpreferred-stack-boundary=2 -Iarch/x86/include
X86_LINK := $(X64_LINK)

# What every kernel holds, and each processor's code.
FOLDERS := audio boot desktop libc memory net process remote storage system
SHARED := $(filter-out kernel/system/jitter_entropy.c,$(wildcard kernel/*.c $(FOLDERS:%=kernel/%/*.c))) \
    kernel/wifi/setup.c sdk/graphics/graphics.c \
    third_party/littlefs/lfs.c third_party/lzma/LzmaDec.c \
    $(wildcard third_party/lwip/src/core/*.c third_party/lwip/src/core/ipv4/*.c) third_party/lwip/src/netif/ethernet.c
# ARM's interrupt controller: GICv3 on the tablet, GICv2 elsewhere.
ARM_SOURCES := $(filter-out arch/arm/gicv%.c,$(wildcard arch/arm/*.c))
ARM32_SOURCES := $(ARM_SOURCES) arch/arm/gicv2.c $(wildcard arch/arm32/*.[cS])
ARM64_SOURCES := $(ARM_SOURCES) $(wildcard arch/arm64/*.[cS])
X64_SOURCES := $(wildcard arch/x64/*.[cS])
X86_SOURCES := $(addprefix arch/x64/,apic.c machine.c mmu.c smp.c x86.c) $(wildcard arch/x86/*.[cS])

# What devices have and QEMU's machines do not: a disk with partitions,
# CPU-jitter randomness (PCs have an instruction for it), USB as a host for
# keyboards and mice, and Wi-Fi, whose station and WPA2/WPA3 authentication
# they share.
JITTER := kernel/system/jitter_entropy.c $(wildcard third_party/jitterentropy/src/*.c)
WIFI := $(filter-out kernel/wifi/setup.c,$(wildcard kernel/wifi/*.c)) \
    $(wildcard third_party/hostap/src/*/*.c third_party/mbedtls/library/*.c)
MBEDTLS_FLAGS := -Ithird_party/mbedtls/include -DMBEDTLS_CONFIG_FILE='"wifi/mbedtls_config.h"'
HOSTAP_FLAGS := -Ithird_party/hostap/src -Ithird_party/hostap/src/utils -include kernel/wifi/hostap_config.h \
    -Wno-unused-parameter
ARM_DEVICE := $(addprefix kernel/usb/,desktop.c hid.c host.c) $(JITTER) $(WIFI)
QCOM := $(ARM_DEVICE) kernel/usb/ehci.c $(addprefix kernel/gpu/,adreno.c adreno_check.c) \
    $(wildcard boards/qcom/*.[cS])

# What sets the devices apart, for the code they share (QEMU's machines have
# none of these):
#   SOS2_DEVICE              a device, not a QEMU machine
#   SOS2_PHONE               the ARM32 Qualcomm phones: an LK bootloader starts an
#                            Android boot image whose ramdisk holds the resources,
#                            expanded under the boot cache's MMU into the browser's
#                            arena, beside a framebuffer the kernel maps; the PMIC
#                            keeps the time
#   SOS2_CPU_SLEEP           idle secondary CPUs support board-specific sleep
DEVICE_FLAGS := -DSOS2_DEVICE=1
ARM_DEVICE_FLAGS := $(DEVICE_FLAGS) -DSOS2_CPU_SLEEP=1 -Ithird_party/jitterentropy $(MBEDTLS_FLAGS)
PHONE_FLAGS := $(ARM_DEVICE_FLAGS) -DSOS2_PHONE=1

# The machines: each one's processor, sources beside those (kernel/gpu's for
# the GPU that serves its pages, or for none) and flags. First QEMU's, with
# virtio's devices.
MACHINES := qemu-arm32 qemu-arm64 qemu-x64 redmi2 nexus5 gta7lite x64 x86
qemu-arm32_CPU := ARM32
qemu-arm32_SOURCES := kernel/gpu/none.c $(wildcard boards/qemu/*.c)
qemu-arm32_FLAGS := -mcpu=cortex-a15

qemu-arm64_CPU := ARM64
qemu-arm64_SOURCES := arch/arm/gicv2.c kernel/gpu/none.c $(wildcard boards/qemu/*.c)

# QEMU starts its ELF itself through its PVH note.
qemu-x64_CPU := X64
qemu-x64_SOURCES := kernel/gpu/none.c $(filter-out boards/qemu/arm_machine.c,$(wildcard boards/qemu/*.c))

redmi2_CPU := ARM32
redmi2_SOURCES := $(QCOM) $(wildcard boards/redmi2/*.[cS])
redmi2_FLAGS := -mcpu=cortex-a53 -DSOS2_BOARD_REDMI2=1 -DSOS2_GPU_ADRENO_LPAE=1 $(PHONE_FLAGS)

# Its Krait cores run ARMv7 as QEMU's Cortex-A15 does.
nexus5_CPU := ARM32
nexus5_SOURCES := $(QCOM) kernel/usb/fastboot.c $(wildcard boards/nexus5/*.c)
nexus5_FLAGS := -mcpu=cortex-a15 -DSOS2_BOARD_NEXUS5=1 $(PHONE_FLAGS)

gta7lite_CPU := ARM64
gta7lite_SOURCES := $(ARM_DEVICE) arch/arm/gicv3.c kernel/gpu/none.c kernel/usb/fastboot.c \
    $(wildcard boards/gta7lite/*.c)
gta7lite_FLAGS := -DSOS2_BOARD_GTA7LITE=1 $(ARM_DEVICE_FLAGS)

# PCs, started by SOS2's UEFI loader from SATA.
x64_CPU := X64
x64_SOURCES := kernel/gpu/intel.c kernel/usb/hid.c kernel/usb/host.c $(WIFI) $(wildcard boards/pc/*.c)
x64_FLAGS := -DSOS2_BOARD_PC=1 $(DEVICE_FLAGS) $(MBEDTLS_FLAGS)

# The v86 emulator, entered by the Linux boot protocol front
# boards/v86/linux_boot.S, which tools/package/x86.py puts before the kernel's
# bytes in a bzImage.
x86_CPU := X86
x86_SOURCES := kernel/gpu/none.c kernel/usb/hid.c $(wildcard boards/v86/*.c) \
    $(addprefix boards/pc/,acpi_power.c entropy.c kernel_board.c pci.c)
x86_FLAGS := -DSOS2_BOARD_PC=1 $(DEVICE_FLAGS)

# Each processor's compiler, when it is a shim that tools/toolchain.py makes.
$(foreach cpu,ARM32 ARM64 X64 X86,$(eval $(cpu)_SHIM := $(filter $(SYSTEM_TOOLS)/%,$($(cpu)_PREFIX)gcc)))

# $(call KERNEL,machine,processor)
define KERNEL
$(1)_OBJECTS := $(patsubst %,build/kernel/$(1)/%.o,$(basename $(SHARED) $($(2)_SOURCES) $($(1)_SOURCES)))
$(1)_CC := $($(2)_PREFIX)gcc $$(KERNEL_FLAGS) $($(2)_FLAGS) $($(1)_FLAGS) $$(TARGET_FLAGS_$(1))
build/kernel/$(1)/third_party/jitterentropy/%.o: LIBRARY_FLAGS := -O0 -fwrapv
build/kernel/$(1)/third_party/hostap/%.o: LIBRARY_FLAGS := $$(HOSTAP_FLAGS) -w
$(patsubst %,build/kernel/$(1)/%.o,kernel/wifi/auth kernel/wifi/ec kernel/wifi/port boards/pc/ccmp): \
    LIBRARY_FLAGS := $$(HOSTAP_FLAGS)
build/kernel/$(1)/%.o: %.c kernel/build.mk $$(TARGETS_MK) | $($(2)_SHIM)
	@mkdir -p $$(@D)
	$$($(1)_CC) $$(LIBRARY_FLAGS) -c $$< -o $$@
build/kernel/$(1)/%.o: %.S kernel/build.mk | $($(2)_SHIM)
	@mkdir -p $$(@D)
	$$($(1)_CC) -c $$< -o $$@
build/kernel/$(1)/kernel.ld: arch/kernel.ld kernel/build.mk | $($(2)_SHIM)
	@mkdir -p $$(@D)
	$$($(1)_CC) -E -P -x c -MF $$(@:.ld=.d) -MT $$@ $$< -o $$@
-include build/kernel/$(1)/kernel.d
build/kernel/$(1)/kernel.elf: $$($(1)_OBJECTS) build/kernel/$(1)/kernel.ld
	$$($(1)_CC) -nostdlib -Wl,-T,build/kernel/$(1)/kernel.ld,-Map,$$(@:.elf=.map),--build-id=none,--gc-sections \
	    -Wl,-z,noexecstack $($(2)_LINK) $$($(1)_OBJECTS) -lgcc -o $$@
build/kernel/$(1)/kernel.img: build/kernel/$(1)/kernel.elf
	$($(2)_PREFIX)objcopy -O binary $$< $$@
-include $$($(1)_OBJECTS:.o=.d)
endef
$(foreach machine,$(MACHINES),$(eval $(call KERNEL,$(machine),$($(machine)_CPU))))

# The front of x86's bzImage: a flat 16- and 32-bit image.
build/kernel/x86/linux-boot.bin: boards/v86/linux_boot.S boards/pc/boot_info.h kernel/build.mk | $(X86_SHIM)
	@mkdir -p $(@D)
	$(X86_PREFIX)gcc -m32 -iquote boards -nostdlib -Wl,-Ttext=0,--oformat=binary,--build-id=none,-z,noexecstack $< -o $@

# SOS2's UEFI loader (boards/pc/loader): a position-independent ELF that
# tools/package/efi.py turns into the PE32+ EFI application on the ESP. Calls
# into the firmware use Microsoft's convention (boards/pc/loader/efi.h).
UEFI_FLAGS := -std=c11 -O2 -g -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
    -fpie -mno-red-zone -mgeneral-regs-only -m64 -march=x86-64-v2 -fno-unwind-tables \
    -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -MMD -MP -iquote boards -Isdk/include
build/kernel/x64/loader.o: boards/pc/loader/loader.c kernel/build.mk | $(X64_SHIM)
	@mkdir -p $(@D)
	$(X64_PREFIX)gcc $(UEFI_FLAGS) -c $< -o $@
build/kernel/x64/loader.elf: build/kernel/x64/loader.o boards/pc/loader/loader.ld
	$(X64_PREFIX)ld -pie --no-dynamic-linker -z text -z noexecstack -z max-page-size=4096 \
	    -T boards/pc/loader/loader.ld -Map $(@:.elf=.map) -o $@ $<
build/kernel/x64/SOS2X64.EFI: build/kernel/x64/loader.elf tools/package/efi.py
	$(PYTHON) -m tools.package.efi $< $@
-include build/kernel/x64/loader.d

# The device trees the phones' bootloaders look for beside the kernel.
DTC ?= dtc
build/kernel/%/boot.dtb: boards/%/boot.dts
	@mkdir -p $(@D)
	$(DTC) -I dts -O dtb -o $@ $<
