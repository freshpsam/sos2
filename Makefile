## SOS2 (README.md)
##   make            the QEMU kernel for ARCH
##   make fetch      download the engine's pinned sources
##   make sdk-fetch  download the C SDK's alone
##   make sdk        build the C SDK for ARCH
##   make engine     build the system: the SDK, the browser, Update and Shell
##   make run        start SOS2 in QEMU
##   make redmi2     the Redmi 2's boot image and installed system
##   make nexus5     the Nexus 5's
##   make gta7lite   the Galaxy Tab A7 Lite's
##   make x64        the PC's SATA partition, UEFI loader and update
##   make x86        the 32-bit system for v86 (copy.sh/v86)
##   make mac        QEMU's arm64 system for a Mac with Apple silicon
##   make x64-run    start make x64's files on a disposable QEMU disk
##   make x86-run    start make x86's on QEMU's BIOS PC
##   make publish    push the releases that are built to GitHub Pages
##   make wpt-fetch  download the pinned Web Platform Tests (about 130 MB)
##   make wpt        run them in QEMU against the baseline (docs/wpt.md)
##   make clean      delete build/, with its downloads and disks
##   make build/host/install-pc   what installs make x64's files (docs/x64.md)
##
## Each writes to build/; none touches a device. The devices' targets set ARCH.
##
##   ARCH=<host>     arm32, arm64 or x64; by default this computer's own
##   ENGINE=path     another system.bundle; make run takes none, for an empty
##                   desktop
##   STORAGE=persistent  run and x86-run keep data in build/disks; redmi2 makes
##                   a RAM image that keeps it on a partition of its own
##   DISK_MIB=4096   a new QEMU disk's size (194 for x86)
##   JOBS=8          how many compilers make engine runs at a time
##   RUN_ARGS='...'  for run, x64-run and x86-run: see python3 -m tools.qemu -h,
##                   such as --cpus 1, --screen 1920x1200, --jsc useJIT=false
##   PUBLISH='x64 nexus5'  publish only these
##   WPT_ARCH, WPT_PATHS, WPT_JOBS, WPT_UPDATE=1: docs/wpt.md
##
## The devices' own, for DEVICE one of REDMI2, NEXUS5 and GTA7LITE:
##   DEVICE_WIFI_PROFILE=file  a network to join at boot, made by
##                   python3 -m tools.package.wifi; make publish refuses it
##   DEVICE_JSC=...  JavaScriptCore options for every page
##   DEVICE_SCALE=1.25  sos2.scale=: pages draw fewer pixels, the screen
##                   enlarges them (docs/manual.md)
##   DEVICE_WIFI_FIRMWARE, REDMI2_ADRENO_FIRMWARE, NEXUS5_ADRENO_FIRMWARE,
##   GTA7LITE_TOUCH_FIRMWARE, GTA7LITE_STOCK=folder  other firmware than
##                   third_party/firmware's; empty leaves it out
##   NEXUS5_WIFI_COUNTRY=US  empty for the firmware's own

PYTHON ?= python3
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

# The devices' architectures, boards and limits.
TARGETS_MK := build/targets.mk
$(TARGETS_MK): tools/targets.py
	@mkdir -p $(@D)
	$(PYTHON) -m tools.targets > $@
include $(TARGETS_MK)
GOAL_ARCH_x64-run := x64
GOAL_ARCH_x86-run := x86
GOAL_ARCH_mac := arm64

GOAL_ARCH := $(sort $(foreach goal,$(MAKECMDGOALS),$(GOAL_ARCH_$(goal))))
ifneq ($(word 2,$(GOAL_ARCH)),)
$(error these targets build for $(GOAL_ARCH): run them separately)
endif
ifneq ($(GOAL_ARCH),)
ARCH := $(GOAL_ARCH)
# ARCH=... on the command line keeps its value.
ifneq ($(ARCH),$(GOAL_ARCH))
$(error $(MAKECMDGOALS) builds for $(GOAL_ARCH): leave out ARCH=$(ARCH))
endif
endif

# As host_arch in tools/host.py: what QEMU runs natively here.
HOST_MACHINE := $(shell uname -m)
ARCH ?= $(if $(filter x86_64 amd64,$(HOST_MACHINE)),x64,$(if $(filter aarch64 arm64,$(HOST_MACHINE)),arm64,arm32))
ifeq ($(filter $(ARCH),arm32 arm64 x64 x86),)
$(error ARCH must be arm32, arm64, x64 or x86)
endif
ENGINE ?= build/engine/$(ARCH)/system.bundle
WPT_ARCH ?= x64

include kernel/build.mk

# For the Python tools, which the variables given to make reach anyway.
export SOS2_ARCH := $(ARCH)

# x86 has no QEMU machine of its own: its kernel is v86's.
QEMU_KERNEL = build/kernel/$(if $(filter x86,$(1)),x86,qemu-$(1))/kernel.$(if $(filter x64 x86,$(1)),elf,img)
QEMU = $(PYTHON) -m tools.qemu
DEVICES := redmi2 nexus5 gta7lite x64 x86

.PHONY: all help fetch sdk-fetch sdk engine run mac x64-run x86-run publish wpt-fetch wpt clean $(DEVICES)

all: $(call QEMU_KERNEL,$(ARCH))

help:
	@sed -n 's/^## \{0,1\}//p' Makefile

fetch sdk-fetch sdk:
	$(PYTHON) -m engine $@

engine:
	$(PYTHON) -m engine build

# When requested together, what is used is made first.
run mac $(DEVICES): $(filter engine,$(MAKECMDGOALS))
x64-run: $(filter x64,$(MAKECMDGOALS))
x86-run build/disks/x86.img: | $(filter x86,$(MAKECMDGOALS))
publish: $(filter $(DEVICES),$(MAKECMDGOALS))

redmi2 nexus5 gta7lite x64 x86 mac: build/host/mkfs
	$(PYTHON) -m tools.package $@ --engine "$(ENGINE)"
redmi2: $(addprefix build/kernel/redmi2/,kernel.img boot.dtb)
nexus5: $(addprefix build/kernel/nexus5/,kernel.img boot.dtb)
gta7lite: build/kernel/gta7lite/kernel.img
x64: $(addprefix build/kernel/x64/,kernel.elf SOS2X64.EFI)
x86: $(addprefix build/kernel/x86/,kernel.elf linux-boot.bin)
mac: $(call QEMU_KERNEL,arm64)

# Disks that keep their data between runs.
DISK := $(if $(filter persistent,$(STORAGE)),build/disks/$(ARCH).img)
build/disks/%.img: | build/host/mkfs
	@mkdir -p $(@D)
	build/host/mkfs --userdata $@ $(or $(DISK_MIB),4096)
build/disks/x86.img:
	@mkdir -p $(@D)
	@test -f build/x86/sos2-x86-data.img || { echo "make x86 first"; false; }
	cp build/x86/sos2-x86-data.img $@

ifeq ($(ARCH),x86)
run: x86-run
else
run: all | $(DISK)
	$(QEMU) $(if $(filter none,$(ENGINE)),,--bundle "$(ENGINE)") $(addprefix --disk ,$(DISK)) $(RUN_ARGS)
endif

x64-run:
	$(QEMU) --pc $(RUN_ARGS)

x86-run: | $(DISK)
	$(QEMU) $(addprefix --disk ,$(DISK)) $(RUN_ARGS)

publish:
	$(PYTHON) -m tools.package.publish $(PUBLISH)

wpt-fetch:
	$(PYTHON) -m tests.wpt.run fetch

wpt:
	$(MAKE) ARCH=$(WPT_ARCH) $(call QEMU_KERNEL,$(WPT_ARCH))
	$(PYTHON) -m tests.wpt.run run --arch $(WPT_ARCH) $(if $(WPT_PATHS),--paths $(WPT_PATHS)) \
		$(if $(WPT_JOBS),--jobs $(WPT_JOBS)) $(if $(filter 1,$(WPT_UPDATE)),--update)

clean:
	rm -rf build

# Programs for this computer: mkfs makes data volumes, install-pc puts make
# x64's files on a PC (docs/x64.md).
HOST_CC ?= cc
HOST_CFLAGS ?= -std=c11 -O1 -g -Wall -Wextra -Werror
build/host/mkfs: tools/disk/mkfs.c third_party/littlefs/lfs.c kernel/system/sha256.c
build/host/mkfs: HOST_FLAGS := -Ithird_party/littlefs -DLFS_CONFIG=storage/lfs_config.h -DSOS2_LFS_HOST
build/host/install-pc: tools/disk/install_pc.c kernel/storage/disk_partition.c kernel/system/sha256.c
build/host/install-pc: HOST_FLAGS := -iquote boards
build/host/install-pc: HOST_LIBS := -lblkid
build/host/mkfs build/host/install-pc: Makefile
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -iquote kernel -iquote sdk -Isdk/include -Iarch/x64/include $(HOST_FLAGS) \
	    -MMD -MP -MF $@.d $(filter %.c,$^) $(HOST_LIBS) -o $@
-include build/host/mkfs.d build/host/install-pc.d
