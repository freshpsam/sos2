# One browser kernel per board and architecture; no embedded experiments or
# sample apps. ARM32 serves QEMU, the Redmi 2 and the Nexus 5; arm64 serves
# QEMU and the Galaxy Tab A7 Lite; x64 serves QEMU's microvm and PCs; x86
# serves the v86 emulator.
# The distro's tools: ARM32's arm-none-eabi toolchain, and for the others its
# GCC and binutils through tools/system_tools.py's shims, which a kernel
# object waits for when its prefix is theirs.
SYSTEM_TOOLS := $(CURDIR)/build/system-tools
ARM32_PREFIX ?= arm-none-eabi-
ARM32_CC := $(ARM32_PREFIX)gcc
ARM32_OBJCOPY := $(ARM32_PREFIX)objcopy
ARM64_PREFIX ?= $(SYSTEM_TOOLS)/aarch64-none-elf/bin/aarch64-none-elf-
ARM64_CC := $(ARM64_PREFIX)gcc
ARM64_OBJCOPY := $(ARM64_PREFIX)objcopy
X64_PREFIX ?= $(SYSTEM_TOOLS)/x86_64-elf/bin/x86_64-elf-
X64_CC := $(X64_PREFIX)gcc
X86_PREFIX ?= $(SYSTEM_TOOLS)/i686-elf/bin/i686-elf-
X86_CC := $(X86_PREFIX)gcc
# Written again by every make (unchanged shims keep their times): they name
# the distro GCC's own header directory, which its upgrades move.
$(SYSTEM_TOOLS)/%-gcc: tools/system_tools.py FORCE
	$(PYTHON) tools/system_tools.py $(notdir $*)
.PHONY: FORCE
FORCE:
ARM64_TOOLS := $(filter $(SYSTEM_TOOLS)/%,$(ARM64_CC))
X64_TOOLS := $(filter $(SYSTEM_TOOLS)/%,$(X64_CC))
X86_TOOLS := $(filter $(SYSTEM_TOOLS)/%,$(X86_CC))
HOST_CC ?= cc
HOST_CFLAGS ?= -std=c11 -O1 -g -Wall -Wextra -Werror
COMMON_FLAGS := -marm -mfloat-abi=soft -mgeneral-regs-only -mno-unaligned-access \
    -std=c11 -O2 -g -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-pic -fno-pie -fno-unwind-tables -fno-asynchronous-unwind-tables \
    -Wall -Wextra -Werror -MMD -MP -Iinclude -Isdk/include -Iinclude/boot -Iarch/arm32/include -Ithird_party/lzma \
    -Ithird_party/littlefs -DLFS_CONFIG=sos2_lfs_config.h \
    -Iinclude/lwip -Ithird_party/lwip/src/include
QEMU_FLAGS := $(COMMON_FLAGS) -mcpu=cortex-a15
# What sets the devices apart, for the code they share (QEMU's machines have
# none of these):
#   SOS2_DEVICE              a device, not a QEMU machine
#   SOS2_PHONE               the ARM32 Qualcomm phones: an LK bootloader starts an
#                            Android boot image whose ramdisk holds the resources,
#                            expanded under the boot cache's MMU into the browser's
#                            arena, beside a framebuffer the kernel maps; the PMIC
#                            keeps the time
#   SOS2_CPU_SLEEP           idle secondary CPUs support board-specific sleep
REDMI2_FAMILY := -DSOS2_DEVICE=1 -DSOS2_PHONE=1 -DSOS2_CPU_SLEEP=1 $(TARGET_FLAGS_redmi2)
GTA7LITE_FAMILY := -DSOS2_DEVICE=1 -DSOS2_CPU_SLEEP=1 $(TARGET_FLAGS_gta7lite)
NEXUS5_FAMILY := -DSOS2_DEVICE=1 -DSOS2_PHONE=1 -DSOS2_CPU_SLEEP=1 $(TARGET_FLAGS_nexus5)
REDMI2_PROTECTED_CFLAGS := $(COMMON_FLAGS) -mcpu=cortex-a53 -DSOS2_BOARD_REDMI2=1 -DSOS2_GPU_ADRENO=1 -DSOS2_GPU_ADRENO_LPAE=1 $(REDMI2_FAMILY) -Iboards/redmi2 -Iboards/qcom -Ithird_party/jitterentropy
include tools/wifi.mk
REDMI2_PROTECTED_CFLAGS += $(WIFI_CRYPTO_FLAGS)

# USB as a host (kernel/usb): keyboards and mice on any controller, the
# enumeration the phones' EHCI and the tablet's MUSB share, and the devices'
# keyboard and mouse on their screens.
USB_HOST_SOURCES := kernel/usb/hid.c kernel/usb/host.c kernel/usb/desktop.c

LIBRARIES := third_party/littlefs/lfs.c third_party/lzma/LzmaDec.c \
    $(wildcard third_party/lwip/src/core/*.c third_party/lwip/src/core/ipv4/*.c) third_party/lwip/src/netif/ethernet.c
ARM32_SOURCES := arch/arm32/mmu.c arch/arm32/machine.c arch/arm32/virt_machine.c arch/arm32/timer.c arch/arm32/boot_cache.c arch/arm32/smp.c
# QEMU's randomness is virtio's (entropy.c), its disk virtio's (block.c) and
# its sound virtio's (virtio_snd.c); the devices measure CPU jitter, keep
# their data on the eMMC (emmc_store.c) and play sound through their boards'
# drivers.
QEMU_SOURCES := $(wildcard kernel/*.c) \
    $(filter-out kernel/protection/jitter_entropy.c kernel/protection/emmc_store.c,$(wildcard kernel/protection/*.c kernel/net/*.c)) \
    kernel/audio/audio.c kernel/audio/virtio_snd.c $(ARM32_SOURCES) $(LIBRARIES)
# What only QEMU's machines have, which the devices' kernels leave out:
# virtio's devices and QEMU's board glue.
QEMU_ONLY := arch/arm32/virt_machine.c kernel/input.c kernel/virtio_gpu.c kernel/qemu_board.c \
    kernel/protection/block.c kernel/protection/entropy.c kernel/net/virtio_net.c kernel/audio/virtio_snd.c
# An ARM32 phone's kernel ($(call PHONE_KERNEL,board)): the shared kernel
# without QEMU's virtio devices, the board's drivers, the Qualcomm ones the
# phones share (boards/qcom), Wi-Fi on the shared station and CPU-jitter
# randomness.
PHONE_KERNEL = $(filter-out $(QEMU_ONLY),$(wildcard kernel/*.c kernel/protection/*.c kernel/net/*.c)) \
    $(wildcard boards/$(1)/*.c) boards/qcom/qup_i2c.c boards/qcom/scm.c boards/qcom/sdhci.c boards/qcom/smd.c kernel/audio/audio.c \
    $(USB_HOST_SOURCES) kernel/usb/ehci.c \
    $(filter-out $(QEMU_ONLY),$(ARM32_SOURCES)) $(LIBRARIES) $(wildcard third_party/jitterentropy/src/*.c) $(WIFI_SOURCES) \
    $(HOSTAP_SOURCES) $(WIFI_MBEDTLS_SOURCES)
PHONE_SOURCES := $(call PHONE_KERNEL,redmi2)
QEMU_OBJECTS := $(patsubst %.c,build/resources-arm32/%.o,$(QEMU_SOURCES)) \
    build/resources-arm32/arch/arm32/boot.o build/resources-arm32/arch/arm32/process.o build/resources-arm32/arch/arm32/cache_ops.o build/resources-arm32/arch/arm32/psci.o
PHONE_OBJECTS := $(patsubst %.c,build/redmi2-protected-arm32/%.o,$(PHONE_SOURCES)) \
    build/redmi2-protected-arm32/arch/arm32/boot.o build/redmi2-protected-arm32/arch/arm32/process.o build/redmi2-protected-arm32/arch/arm32/scm.o build/redmi2-protected-arm32/arch/arm32/cache_ops.o build/redmi2-protected-arm32/arch/arm32/psci.o

build/resources-arm32/%.o: %.c Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(QEMU_FLAGS) -c $< -o $@
build/resources-arm32/%.o: %.S Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(QEMU_FLAGS) -c $< -o $@
build/redmi2-protected-arm32/third_party/jitterentropy/%.o: third_party/jitterentropy/%.c Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(REDMI2_PROTECTED_CFLAGS) -O0 -fwrapv -c $< -o $@
build/redmi2-protected-arm32/%.o: %.c Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(REDMI2_PROTECTED_CFLAGS) -c $< -o $@
build/redmi2-protected-arm32/%.o: %.S Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(REDMI2_PROTECTED_CFLAGS) -c $< -o $@

build/resources-arm32/kernel.elf: $(QEMU_OBJECTS) arch/arm32/resources.ld
	$(ARM32_CC) $(QEMU_FLAGS) -nostdlib -Wl,-T,arch/arm32/resources.ld,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack $(QEMU_OBJECTS) -lgcc -o $@
build/redmi2-protected-arm32/kernel.elf: $(PHONE_OBJECTS) boards/redmi2/kernel.ld
	$(ARM32_CC) $(REDMI2_PROTECTED_CFLAGS) -nostdlib -Wl,-T,boards/redmi2/kernel.ld,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,--gc-sections $(PHONE_OBJECTS) -lgcc -o $@
build/%/kernel.img: build/%/kernel.elf
	$(ARM32_OBJCOPY) -O binary $< $@

# ARM64 shares machine.c, timer.c and smp.c with arch/arm32 and supplies
# its own entry, exceptions, MMU and cache code.
# Translation is off until vm_init, so data accesses are Device memory: never
# unaligned, and no exclusive or outline atomics (kernel data stays uncached).
ARM64_FLAGS := $(subst -Iarch/arm32/include,-Iarch/arm64/include,$(filter-out -marm -mfloat-abi=soft -mno-unaligned-access,$(COMMON_FLAGS))) \
    -mcpu=cortex-a53 -mstrict-align -mno-outline-atomics -mfix-cortex-a53-835769 -mfix-cortex-a53-843419
ARM64_SOURCES := $(filter-out arch/arm32/mmu.c arch/arm32/boot_cache.c,$(QEMU_SOURCES)) arch/arm64/mmu.c arch/arm64/boot_cache.c
ARM64_OBJECTS := $(patsubst %.c,build/resources-arm64/%.o,$(ARM64_SOURCES)) \
    $(patsubst %,build/resources-arm64/arch/arm64/%.o,boot entry cache_ops psci)
build/resources-arm64/%.o: %.c Makefile tools/build.mk | $(ARM64_TOOLS)
	@mkdir -p $(@D)
	$(ARM64_CC) $(ARM64_FLAGS) -c $< -o $@
build/resources-arm64/%.o: %.S Makefile tools/build.mk | $(ARM64_TOOLS)
	@mkdir -p $(@D)
	$(ARM64_CC) $(ARM64_FLAGS) -c $< -o $@
build/resources-arm64/kernel.elf: $(ARM64_OBJECTS) arch/arm64/resources.ld
	$(ARM64_CC) $(ARM64_FLAGS) -nostdlib -Wl,-T,arch/arm64/resources.ld,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,--fix-cortex-a53-843419 $(ARM64_OBJECTS) -lgcc -o $@
build/resources-arm64/kernel.img: build/resources-arm64/kernel.elf
	$(ARM64_OBJCOPY) -O binary $< $@

# x64: the shared kernel with x64's entry, exceptions, MMU, local APIC
# and SMP code (arch/x64), for QEMU's microvm, which keeps the ARM machines'
# virtio-mmio devices. Kernel code runs with interrupts masked and general
# registers only; -mno-red-zone keeps the convention all the same. QEMU loads
# the ELF itself through its PVH note, so there is no binary image.
X64_FLAGS := $(subst -Iarch/arm32/include,-Iarch/x64/include,$(filter-out -marm -mfloat-abi=soft -mno-unaligned-access,$(COMMON_FLAGS))) \
    -m64 -march=x86-64-v2 -mtune=generic -mno-red-zone -mcmodel=small
X64_SOURCES := $(filter-out $(ARM32_SOURCES),$(QEMU_SOURCES)) $(wildcard arch/x64/*.c)
X64_OBJECTS := $(patsubst %.c,build/resources-x64/%.o,$(X64_SOURCES)) \
    $(patsubst %,build/resources-x64/arch/x64/%.o,boot entry)
build/resources-x64/%.o: %.c Makefile tools/build.mk | $(X64_TOOLS)
	@mkdir -p $(@D)
	$(X64_CC) $(X64_FLAGS) -c $< -o $@
build/resources-x64/%.o: %.S Makefile tools/build.mk | $(X64_TOOLS)
	@mkdir -p $(@D)
	$(X64_CC) $(X64_FLAGS) -c $< -o $@
build/resources-x64/kernel.elf: $(X64_OBJECTS) arch/x64/kernel.ld
	$(X64_CC) $(X64_FLAGS) -nostdlib -Wl,-T,arch/x64/kernel.ld,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,-z,max-page-size=4096 $(X64_OBJECTS) -lgcc -o $@

# x86: the shared kernel in 32-bit protected mode, with its entry,
# exceptions and CPU setup (arch/x86) and x64's local APIC, ACPI, MMU (PAE
# paging there), SMP code and boot CPU start (arch/x64's apic.c, machine.c,
# mmu.c, smp.c and x86.c) and linker script, built only as the v86 PC below.
# As on x64, interrupts masked and general registers only; 4-byte stack
# alignment, which GCC then realigns for whatever needs more, so that the
# assembly's frames need not keep 16.
X86_FLAGS := $(subst -Iarch/arm32/include,-Iarch/x86/include,$(filter-out -marm -mfloat-abi=soft -mno-unaligned-access,$(COMMON_FLAGS))) \
    -m32 -march=i686 -mtune=generic -mpreferred-stack-boundary=2
X86_SOURCES := $(filter-out $(ARM32_SOURCES),$(QEMU_SOURCES)) $(addprefix arch/x64/,apic.c machine.c mmu.c smp.c x86.c) \
    $(wildcard arch/x86/*.c)

# A PC (SOS2_BOARD_PC), with the PC's drivers (boards/pc) in place of
# microvm's virtio display, input, disk, network and sound: on x64 a real
# PC, entered at uefi_start by SOS2's UEFI loader from SATA, with the
# loader's GOP framebuffer as the screen, USB, Intel Ethernet, Wi-Fi and HD
# Audio (pc_devices.c); on x86 the v86 emulator, entered at x86_start by the
# Linux boot protocol front arch/x86/linux_boot.S, which tools/package_v86.py
# puts before the kernel's bytes in a bzImage, with the Bochs display, PS/2,
# an NE2000 and an IDE disk (v86_devices.c).
PC_FAMILY := -DSOS2_DEVICE=1
PC_X64_DEVICES := $(addprefix boards/pc/,ahci.c e1000e.c gpu_intel.c hda.c igc.c pc_devices.c \
    boot_control.c esp_loader.c pc_log.c rtl8821au.c tco.c xhci.c) \
    kernel/usb/host.c kernel/wifi/wifi_ccmp.c
PC_X86_DEVICES := $(addprefix boards/pc/,ata.c ne2k.c ps2.c v86_devices.c)
PC_ONLY := kernel/protection/emmc_store.c kernel/usb/hid.c \
    $(addprefix boards/pc/,acpi_power.c entropy.c kernel_board.c pci.c)
PC_FLAGS := $(X64_FLAGS) -DSOS2_BOARD_PC=1 -DSOS2_GPU_INTEL=1 $(PC_FAMILY) -Iboards/pc $(TARGET_FLAGS_x64)
PC_SOURCES := $(filter-out $(QEMU_ONLY),$(X64_SOURCES)) $(PC_ONLY) $(PC_X64_DEVICES) \
    $(WIFI_SOURCES) $(HOSTAP_SOURCES) $(WIFI_MBEDTLS_SOURCES)
PC_OBJECTS := $(patsubst %.c,build/pc-x64/%.o,$(PC_SOURCES)) \
    $(patsubst %,build/pc-x64/arch/x64/%.o,boot entry)
build/pc-x64/%.o: %.c Makefile tools/build.mk | $(X64_TOOLS)
	@mkdir -p $(@D)
	$(X64_CC) $(PC_FLAGS) -c $< -o $@
build/pc-x64/%.o: %.S Makefile tools/build.mk | $(X64_TOOLS)
	@mkdir -p $(@D)
	$(X64_CC) $(PC_FLAGS) -c $< -o $@
build/pc-x64/kernel.elf: $(PC_OBJECTS) arch/x64/kernel.ld
	$(X64_CC) $(PC_FLAGS) -nostdlib -Wl,-T,arch/x64/kernel.ld,-e,uefi_start,--gc-sections,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,-z,max-page-size=4096 $(PC_OBJECTS) -lgcc -o $@
PC_X86_FLAGS := $(X86_FLAGS) -DSOS2_BOARD_PC=1 $(PC_FAMILY) -Iboards/pc $(TARGET_FLAGS_x86)
PC_X86_SOURCES := $(filter-out $(QEMU_ONLY),$(X86_SOURCES)) $(PC_ONLY) $(PC_X86_DEVICES)
PC_X86_OBJECTS := $(patsubst %.c,build/pc-x86/%.o,$(PC_X86_SOURCES)) \
    $(patsubst %,build/pc-x86/arch/x86/%.o,boot entry)
build/pc-x86/%.o: %.c Makefile tools/build.mk | $(X86_TOOLS)
	@mkdir -p $(@D)
	$(X86_CC) $(PC_X86_FLAGS) -c $< -o $@
build/pc-x86/%.o: %.S Makefile tools/build.mk | $(X86_TOOLS)
	@mkdir -p $(@D)
	$(X86_CC) $(PC_X86_FLAGS) -c $< -o $@
build/pc-x86/kernel.elf: $(PC_X86_OBJECTS) arch/x64/kernel.ld
	$(X86_CC) $(PC_X86_FLAGS) -nostdlib -Wl,-T,arch/x64/kernel.ld,-e,x86_start,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,-z,max-page-size=4096 $(PC_X86_OBJECTS) -lgcc -o $@
# A flat 16- and 32-bit image.
build/pc-x86/linux-boot.bin: arch/x86/linux_boot.S include/boot/sos2_boot_info.h Makefile tools/build.mk | $(X86_TOOLS)
	@mkdir -p $(@D)
	$(X86_CC) -m32 -Iinclude/boot -nostdlib -Wl,-Ttext=0,--oformat=binary,--build-id=none,-z,noexecstack $< -o $@

# SOS2's UEFI loader (boot/uefi): a position-independent ELF that
# tools/elf2efi.py turns into the PE32+ EFI application on the ESP. Calls
# into the firmware use Microsoft's convention (boot/uefi/efi.h).
UEFI_FLAGS := -std=c11 -O2 -g -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
    -fpie -mno-red-zone -mgeneral-regs-only -m64 -march=x86-64-v2 -fno-unwind-tables \
    -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -MMD -MP -Iinclude/boot -Iboot/uefi
UEFI_OBJECTS := build/pc-x64/boot/uefi/loader.o
build/pc-x64/boot/uefi/%.o: boot/uefi/%.c Makefile tools/build.mk | $(X64_TOOLS)
	@mkdir -p $(@D)
	$(X64_CC) $(UEFI_FLAGS) -c $< -o $@
build/pc-x64/loader.elf: $(UEFI_OBJECTS) boot/uefi/loader.ld
	$(X64_PREFIX)ld -pie --no-dynamic-linker -z text -z noexecstack -z max-page-size=4096 \
	    -T boot/uefi/loader.ld -Map $(@:.elf=.map) -o $@ $(UEFI_OBJECTS)
build/pc-x64/SOS2X64.EFI: build/pc-x64/loader.elf tools/elf2efi.py
	$(PYTHON) tools/elf2efi.py $< $@

# The Galaxy Tab A7 Lite (SM-T220): the arm64 kernel with the tablet's
# interrupt controller, LK's framebuffer and its watchdog, its eMMC in place
# of virtio's disk (boards/gta7lite), and the phone's CPU-jitter randomness.
GTA7LITE_FLAGS := $(ARM64_FLAGS) -DSOS2_BOARD_GTA7LITE=1 $(GTA7LITE_FAMILY) -Iboards/gta7lite -Ithird_party/jitterentropy \
    $(WIFI_CRYPTO_FLAGS)
GTA7LITE_SOURCES := $(filter-out $(QEMU_ONLY),$(ARM64_SOURCES)) \
    kernel/protection/jitter_entropy.c kernel/protection/emmc_store.c \
    $(wildcard boards/gta7lite/*.c third_party/jitterentropy/src/*.c) kernel/usb/fastboot.c $(WIFI_SOURCES) \
    $(USB_HOST_SOURCES) \
    $(HOSTAP_SOURCES) $(WIFI_MBEDTLS_SOURCES)
GTA7LITE_OBJECTS := $(patsubst %.c,build/gta7lite-arm64/%.o,$(GTA7LITE_SOURCES)) \
    $(patsubst %,build/gta7lite-arm64/arch/arm64/%.o,boot entry cache_ops psci)
build/gta7lite-arm64/third_party/jitterentropy/%.o: third_party/jitterentropy/%.c Makefile tools/build.mk | $(ARM64_TOOLS)
	@mkdir -p $(@D)
	$(ARM64_CC) $(GTA7LITE_FLAGS) -O0 -fwrapv -c $< -o $@
build/gta7lite-arm64/%.o: %.c Makefile tools/build.mk | $(ARM64_TOOLS)
	@mkdir -p $(@D)
	$(ARM64_CC) $(GTA7LITE_FLAGS) -c $< -o $@
build/gta7lite-arm64/%.o: %.S Makefile tools/build.mk | $(ARM64_TOOLS)
	@mkdir -p $(@D)
	$(ARM64_CC) $(GTA7LITE_FLAGS) -c $< -o $@
build/gta7lite-arm64/kernel.elf: $(GTA7LITE_OBJECTS) arch/arm64/resources.ld
	$(ARM64_CC) $(GTA7LITE_FLAGS) -nostdlib -Wl,-T,arch/arm64/resources.ld,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,--fix-cortex-a53-843419,--gc-sections $(GTA7LITE_OBJECTS) -lgcc -o $@
build/gta7lite-arm64/kernel.img: build/gta7lite-arm64/kernel.elf
	$(ARM64_OBJCOPY) -O binary $< $@

build/redmi2/boot.dtb: boards/redmi2/boot.dts tools/dtc.py
	@mkdir -p $(@D)
	$(PYTHON) tools/dtc.py -I dts -O dtb -o $@ $<

# The Nexus 5 (LG hammerhead, MSM8974): the ARM32 kernel for its Krait cores,
# ARMv7 like QEMU's Cortex-A15, with the stock bootloader's splash as its
# screen (boards/nexus5), the QUP I2C and secure-call drivers it shares with
# the Redmi 2 (boards/qcom), Wi-Fi on the shared station (kernel/wifi), the
# phone's CPU-jitter randomness and its eMMC.
NEXUS5_CFLAGS := $(COMMON_FLAGS) -mcpu=cortex-a15 -DSOS2_BOARD_NEXUS5=1 -DSOS2_GPU_ADRENO=1 $(NEXUS5_FAMILY) -Iboards/nexus5 -Iboards/qcom -Ithird_party/jitterentropy \
    $(WIFI_CRYPTO_FLAGS)
NEXUS5_SOURCES := $(call PHONE_KERNEL,nexus5) kernel/usb/fastboot.c
NEXUS5_OBJECTS := $(patsubst %.c,build/nexus5-arm32/%.o,$(NEXUS5_SOURCES)) \
    $(patsubst %,build/nexus5-arm32/arch/arm32/%.o,boot process scm cache_ops psci)
build/nexus5-arm32/third_party/jitterentropy/%.o: third_party/jitterentropy/%.c Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(NEXUS5_CFLAGS) -O0 -fwrapv -c $< -o $@
build/nexus5-arm32/%.o: %.c Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(NEXUS5_CFLAGS) -c $< -o $@
build/nexus5-arm32/%.o: %.S Makefile tools/build.mk
	@mkdir -p $(@D)
	$(ARM32_CC) $(NEXUS5_CFLAGS) -c $< -o $@
build/nexus5-arm32/kernel.elf: $(NEXUS5_OBJECTS) boards/nexus5/kernel.ld
	$(ARM32_CC) $(NEXUS5_CFLAGS) -nostdlib -Wl,-T,boards/nexus5/kernel.ld,-Map,$(@:.elf=.map),--build-id=none,-z,noexecstack,--gc-sections $(NEXUS5_OBJECTS) -lgcc -o $@
build/nexus5/boot.dtb: boards/nexus5/boot.dts tools/dtc.py
	@mkdir -p $(@D)
	$(PYTHON) tools/dtc.py -I dts -O dtb -o $@ $<

# Each tool is compiled in one step. Generate dependencies separately since
# -MMD would keep only the last source's. Don't compile from $^ because
# old dependency files can still name sources removed from a tool.
HOST_FS_FLAGS := -Iinclude -Ithird_party/littlefs -DLFS_CONFIG=sos2_lfs_config.h -DSOS2_LFS_HOST
HOST_TOOLS := build/host/mkfs build/host/fs-image build/host/install-pc
.SECONDEXPANSION:
build/host/mkfs: HOST_TOOL_FLAGS := $(HOST_FS_FLAGS)
build/host/mkfs: HOST_TOOL_SOURCES := tools/mkfs.c third_party/littlefs/lfs.c
build/host/fs-image: HOST_TOOL_FLAGS := $(HOST_FS_FLAGS) -Iarch/x64/include
build/host/fs-image: HOST_TOOL_SOURCES := tools/fs_image.c third_party/littlefs/lfs.c
build/host/install-pc: HOST_TOOL_FLAGS := -Iinclude -Isdk/include -Iarch/x64/include
build/host/install-pc: HOST_TOOL_LIBS := -lblkid
build/host/install-pc: HOST_TOOL_SOURCES := tools/install_pc.c kernel/protection/disk_partition.c kernel/protection/sha256.c
$(HOST_TOOLS): tools/build.mk $$(HOST_TOOL_SOURCES)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_TOOL_FLAGS) -MM -MP -MT $@ $(HOST_TOOL_SOURCES) > $@.d
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_TOOL_FLAGS) $(HOST_TOOL_SOURCES) $(HOST_TOOL_LIBS) -o $@

# Update identifies the board. The store and AHCI also use its boot limit.
$(filter %/kernel/protection/system_update.o %/kernel/protection/emmc_store.o %/boards/pc/ahci.o,$(PHONE_OBJECTS) $(GTA7LITE_OBJECTS) $(NEXUS5_OBJECTS) $(PC_OBJECTS) $(PC_X86_OBJECTS)): $(TARGETS_MK)

-include $(QEMU_OBJECTS:.o=.d) $(PHONE_OBJECTS:.o=.d) $(ARM64_OBJECTS:.o=.d) $(X64_OBJECTS:.o=.d) \
    $(GTA7LITE_OBJECTS:.o=.d) $(NEXUS5_OBJECTS:.o=.d) $(PC_OBJECTS:.o=.d) $(PC_X86_OBJECTS:.o=.d) \
    $(UEFI_OBJECTS:.o=.d) $(addsuffix .d,$(HOST_TOOLS))
