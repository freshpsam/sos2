PYTHON ?= python3
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

# make help lists the targets and variables (tools/project.py).

# Device targets build for their device's architecture, so they set ARCH.
TARGETS_MK := build/targets.mk
$(TARGETS_MK): tools/targets.py
	$(PYTHON) $< $@
include $(TARGETS_MK)
GOAL_ARCH_x64-run := x64
GOAL_ARCH_x86-run := x86
GOAL_ARCH_mac := arm64

DEVICE_ARCH := $(sort $(foreach goal,$(MAKECMDGOALS),$(GOAL_ARCH_$(goal))))
ifneq ($(word 2,$(DEVICE_ARCH)),)
$(error these targets build for $(DEVICE_ARCH): run them separately)
endif
ifneq ($(DEVICE_ARCH),)
ifeq ($(origin ARCH),command line)
ifneq ($(ARCH),$(DEVICE_ARCH))
$(error $(MAKECMDGOALS) builds for $(DEVICE_ARCH): leave out ARCH=$(ARCH))
endif
endif
ARCH := $(DEVICE_ARCH)
endif

# By default the host's own system, which QEMU runs natively (KVM, or HVF
# on Apple silicon); tools/host_tools.py's host_arch picks the same.
HOST_MACHINE := $(shell uname -m)
HOST_ARCH := $(if $(filter x86_64 amd64,$(HOST_MACHINE)),x64,$(if $(filter aarch64 arm64,$(HOST_MACHINE)),arm64,arm32))
ARCH ?= $(HOST_ARCH)
ifeq ($(filter $(ARCH),arm32 arm64 x64 x86),)
$(error ARCH must be arm32, arm64, x64 or x86)
endif
ENGINE ?= build/native-webkit-$(ARCH)/native-web.bundle
STORAGE ?= ram
JOBS ?= 8
RUN_ARGS ?=
WPT_ARCH ?= x64

# Device firmware. Without the Adreno firmware from make fetch, the phones
# draw WebGL on the CPU.
REDMI2_WIFI_FIRMWARE ?= third_party/redmi2-firmware
REDMI2_ADRENO_FIRMWARE ?= $(if $(wildcard build/redmi2-adreno/a300_pm4.fw),build/redmi2-adreno)
NEXUS5_WIFI_FIRMWARE ?= third_party/nexus5-firmware
NEXUS5_ADRENO_FIRMWARE ?= $(if $(wildcard build/nexus5-adreno/a330_pm4.fw),build/nexus5-adreno)
GTA7LITE_STOCK ?= third_party/gta7lite-firmware
GTA7LITE_TOUCH_FIRMWARE ?= $(if $(GTA7LITE_STOCK),$(GTA7LITE_STOCK)/touch-firmware)
GTA7LITE_WIFI_FIRMWARE ?= $(if $(GTA7LITE_STOCK),$(GTA7LITE_STOCK)/wifi-firmware)

include tools/build.mk

# The tools read these from the environment. Variables given on the command
# line, such as REDMI2_WIFI_PROFILE or PUBLISH, reach them anyway.
export SOS2_ARCH := $(ARCH)
export ARM32_PREFIX ARM64_PREFIX X64_PREFIX X86_PREFIX
export REDMI2_WIFI_FIRMWARE REDMI2_ADRENO_FIRMWARE NEXUS5_WIFI_FIRMWARE NEXUS5_ADRENO_FIRMWARE
export GTA7LITE_STOCK GTA7LITE_TOUCH_FIRMWARE GTA7LITE_WIFI_FIRMWARE

# QEMU starts the x64 kernel's ELF itself; the ARM ones are images. x86 has
# no QEMU machine of its own: its kernel is v86's (make x86).
KERNEL = $(if $(filter x86,$(1)),build/pc-x86/kernel.elf,build/resources-$(1)/kernel.$(if $(filter x64,$(1)),elf,img))
PROJECT = $(PYTHON) tools/project.py

.PHONY: all help fetch sdk-fetch sdk engine run redmi2 nexus5 gta7lite x64 x86 mac x64-run x86-run publish wpt-fetch wpt clean

all: $(call KERNEL,$(ARCH)) build/host/mkfs build/host/fs-image

help:
	@$(PROJECT) help

sdk-fetch:
	$(PYTHON) tools/build_native_runtime.py sdk-fetch

fetch:
	$(PYTHON) tools/build_native_runtime.py fetch
	$(PYTHON) tools/build_native_render.py fetch
	$(PYTHON) tools/build_native_webkit.py fetch
	$(PYTHON) tools/build_native_mesa.py fetch
	$(PYTHON) tools/adreno_firmware.py fetch build/redmi2-adreno
	$(PYTHON) tools/adreno_firmware.py fetch --gpu a330 build/nexus5-adreno

sdk:
	$(PYTHON) tools/build_native_runtime.py c-sdk -j $(JOBS)

engine: sdk
	$(PYTHON) tools/build_native_runtime.py libstdcxx -j $(JOBS)
	$(PYTHON) tools/build_native_runtime.py icu -j $(JOBS)
	$(PYTHON) tools/build_native_render.py build -j $(JOBS)
	$(PYTHON) tools/build_native_webkit.py build -j $(JOBS)

# When requested together, finish the bundle before any consumer checks it.
DEVICES := redmi2 nexus5 gta7lite x64 x86
run mac $(DEVICES): $(filter engine,$(MAKECMDGOALS))

run: all
	$(PROJECT) run --engine "$(ENGINE)" --storage "$(STORAGE)" -- $(RUN_ARGS)

redmi2: build/redmi2-protected-arm32/kernel.img build/redmi2/boot.dtb build/host/mkfs
	$(PROJECT) redmi2 --engine "$(ENGINE)" --storage "$(STORAGE)"

nexus5: build/nexus5-arm32/kernel.img build/nexus5/boot.dtb build/host/mkfs
	$(PROJECT) nexus5 --engine "$(ENGINE)"

gta7lite: build/gta7lite-arm64/kernel.img build/host/mkfs
	$(PROJECT) gta7lite --engine "$(ENGINE)"

# The installed SATA system, its UEFI loader and matching release.
x64: build/pc-x64/kernel.elf build/pc-x64/SOS2X64.EFI build/host/mkfs
	$(PROJECT) $@ --engine "$(ENGINE)"

# The 32-bit system for the v86 emulator: a bzImage, an initrd and an empty
# data disk.
x86: build/pc-x86/kernel.elf build/pc-x86/linux-boot.bin build/host/mkfs
	$(PROJECT) $@ --engine "$(ENGINE)"

# QEMU's AArch64 system for a Mac with Apple silicon, which runs it natively:
# the kernel, the engine and sos2.command to start them, in build/mac.
mac: $(call KERNEL,arm64)
	$(PROJECT) $@ --engine "$(ENGINE)"

# When building and launching together, wait for the new release.
x64-run: $(filter x64,$(MAKECMDGOALS))
	$(PROJECT) $@ -- $(RUN_ARGS)

x86-run: $(filter x86,$(MAKECMDGOALS))
	$(PROJECT) $@ --storage "$(STORAGE)" -- $(RUN_ARGS)

publish: $(filter $(DEVICES),$(MAKECMDGOALS))
	$(PROJECT) publish

wpt-fetch:
	$(PYTHON) tools/wpt.py fetch

wpt:
	$(MAKE) ARCH=$(WPT_ARCH) $(call KERNEL,$(WPT_ARCH))
	$(PYTHON) tools/wpt.py run --arch $(WPT_ARCH) $(if $(WPT_PATHS),--paths $(WPT_PATHS)) \
		$(if $(WPT_JOBS),--jobs $(WPT_JOBS)) $(if $(filter 1,$(WPT_UPDATE)),--update)

clean:
	$(PROJECT) clean
