#!/usr/bin/env python3
"""Build lk2nd boot images and the installed system; never access a device.

The source-backed contract and device prerequisites are in docs/redmi2.md.
Only a verified Redmi 2 ELF/raw pair and a minimal wt88047 DTB are accepted.
With --install-dir, the same image, its data kept on the eMMC, also becomes
the installed system: flash-boot.img for lk2nd's boot partition, and
sos2-redmi2.update, which the system's updater, /bin/sos2-updater, downloads
(docs/redmi2.md#installing). Updater installs native apps from the separate
ARM32 catalog built by make apps (docs/redmi2.md#apps).
"""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

import android_boot
import system_image
from android_boot import PAGE_SIZE, align, android_ramdisk, parse_dtb, with_jsc_options
from android_boot import qcom_resource_bundle as resource_bundle
from host_tools import write_outputs
from runtime_bundle import PackagingError, bundle_files
from system_image import app_ids, install_outputs, sorz, unpack_resources, validate_release
# These helpers were first exposed by the lk2nd packager. Keep existing host scripts working.
from system_image import (apply_filters, arm32_runs, arm64_branches, arm_branches, branch_filters,
                          filters_valid, fresh_userdata, sorb, thumb_branches)
from targets import TARGETS


LK2ND_REVISION ="3e86db90765468c55e1be507cb897efd20876b71"
ARM32_KERNEL_ADDRESS = 0x80008000
TAGS_ADDRESS = 0x81E00000
RAMDISK_ADDRESS = 0x82000000
# lk2nd copies the ramdisk before answering `fastboot boot`, and on MSM8916 it
# maps only the first 90 MiB of RAM for kernel and ramdisk
# (platform/msm8916/platform.c, platform_init_mmu_mappings). A ramdisk past
# 0x85A00000 faults there: fastboot reports usb_read failed and the phone
# restarts.
RAMDISK_LIMIT = 0x85A00000

# What lk2nd leaves of the 32 MiB boot partition after its own 512 KiB: a
# boot image with everything, the engine included, must fit there too.
BOOT_PARTITION_SPACE = TARGETS['redmi2'].boot_limit
# lk2nd passes its framebuffer as it is, in the panel's native format.
CMDLINE = b"lk2nd.pass-simplefb=autorefresh"
# The installed system (include/system_store.h, kernel/protection/system_update.c):
# lk2nd keeps its first 512 KiB of the 32 MiB boot partition and boots the
# image after it, which holds everything, as the RAM image does; the cache
# partition stages updates and the marked userdata partition holds apps and data. An
# update is that boot image after a 4 KiB header.
BOARD = TARGETS['redmi2'].board.encode('ascii')
INSTALL_FILES = ('flash-boot.img', TARGETS['redmi2'].update_file)


def validate_arm32_kernel(kernel, elf, base=ARM32_KERNEL_ADDRESS, limit=TAGS_ADDRESS, device="Redmi 2"):
    return android_boot.validate_arm32_kernel(kernel, elf, base, limit, device)


def validate_dtb(data):
    nodes = parse_dtb(data)
    root = nodes["/"]
    if root.get("compatible") != b"wingtech,wt88047\0qcom,msm8916\0":
        raise PackagingError("DTB must target wingtech,wt88047 and qcom,msm8916")
    model = root.get("model", b"")
    if not model.endswith(b"\0") or b"Redmi 2" not in model:
        raise PackagingError("DTB must identify the Redmi 2 model")
    for path in ("/", "/chosen", "/reserved-memory"):
        props = nodes.get(path, {})
        if any(props.get(prop) != struct.pack(">I", 2)
               for prop in ("#address-cells", "#size-cells")):
            raise PackagingError(f"{path} must use two address and size cells")
        if path != "/" and props.get("ranges") != b"":
            raise PackagingError(f"{path} needs explicit empty ranges")
    memory = [props for path, props in nodes.items()
              if path in ("/memory", "/memory@80000000")]
    if (len(memory) != 1 or memory[0].get("device_type") != b"memory\0"
            or memory[0].get("reg") != struct.pack(">4I", 0, 0x80000000, 0, 0)):
        raise PackagingError("DTB needs the SMEM-patched memory placeholder from boards/redmi2/boot.dts")
    if "/lk2nd" in nodes or "/soc/qcom,ion" in nodes:
        raise PackagingError("downstream or lk2nd device trees disable the intended handoff")
    if any(prop in root for prop in ("qcom,msm-id", "qcom,board-id", "qcom,pmic-id")):
        raise PackagingError("DTB must use lk2nd's single non-skales DTB fallback")
    if "bootargs" in nodes["/chosen"]:
        raise PackagingError("DTB bootargs must be absent; the packager sets the boot mode")
    for props in nodes.values():
        if b"simple-framebuffer" in props.get("compatible", b"").split(b"\0"):
            raise PackagingError("framebuffer address must be supplied by lk2nd at runtime")


def compress_resources(data):
    """sorz(data), within lk2nd's ramdisk window."""
    packed=sorz(data)
    if align(len(packed),PAGE_SIZE)>RAMDISK_LIMIT-RAMDISK_ADDRESS:
        raise PackagingError(f'compressed resources need {align(len(packed),PAGE_SIZE)} bytes; lk2nd can load '
                             f'{RAMDISK_LIMIT-RAMDISK_ADDRESS} bytes of ramdisk at 0x{RAMDISK_ADDRESS:08x}')
    return packed


def boot_payload(kernel, elf, dtb):
    """The checked kernel with its DTB appended, and the kernel's allocation."""
    image_size = validate_arm32_kernel(kernel, elf)
    validate_dtb(dtb)
    payload = kernel + dtb
    # lk2nd copies the appended DTB and page padding as part of the raw payload.
    if align(len(payload), PAGE_SIZE) > image_size:
        raise PackagingError("ARM32 allocation must include lk2nd's rounded kernel and DTB copy size")
    return payload, image_size


def android_image(payload, cmdline, ramdisk, kernel_address=ARM32_KERNEL_ADDRESS,
                  ramdisk_address=RAMDISK_ADDRESS, second_address=0x80F00000,
                  tags_address=TAGS_ADDRESS, name=b"sos2-redmi2"):
    return android_boot.android_image(payload, cmdline, ramdisk, kernel_address, ramdisk_address,
                                     second_address, tags_address, name)


def make_boot_image(kernel, elf, dtb, resources=None,extra_files=None,ram_only=False,release=None,strip_apps=False,jsc=None):
    cmdline = CMDLINE
    if resources is not None:
        # MSM8916 forces ramdisks to 0x82000000; the full browser crosses
        # MIPI_FB_ADDR (0x83200000). Ask lk2nd to move scanout before handing
        # control to us. Its simplefb hook relocates to scratch + 256 - 10 MiB,
        # publishes/reserves the new address, and leaves the ramdisk intact.
        # Merely changing the Android header's ramdisk address cannot fix this:
        # lk2nd overwrites that address. SOS2 still validates the actual DTB.
        cmdline += b",relocate"
    if ram_only:
        if resources is None:
            raise PackagingError('RAM-only mode requires the protected ARM32 browser bundle')
        cmdline+=b' sos2.storage=ram'
    cmdline = with_jsc_options(cmdline, jsc)
    payload, image_size = boot_payload(kernel, elf, dtb)
    if extra_files and resources is None:raise PackagingError('Wi-Fi provisioning requires native browser resources')
    if release is not None and resources is None:raise PackagingError('a release name requires a resource bundle')
    expanded=resource_bundle(resources,extra_files,ram_only,release,strip_apps) if resources is not None else None
    ramdisk=compress_resources(expanded) if expanded is not None else b''
    kernel_address = ARM32_KERNEL_ADDRESS
    image_format = "Android boot v0; uncompressed ARM32 zImage-shaped image followed by one DTB"
    entry_requirement = "32-bit ARM-state entry with device tree in r2"
    image = android_image(payload, cmdline, ramdisk)
    if len(image) > BOOT_PARTITION_SPACE:
        raise PackagingError(f'boot.img needs {len(image)} bytes; the boot partition holds '
                             f'{BOOT_PARTITION_SPACE} after lk2nd')
    manifest = {
        "status": "built",
        "target": "Redmi 2 wt88047 / lk2nd-msm8916",
        "lk2nd_source_revision": LK2ND_REVISION,
        "architecture": "arm32",
        "format": image_format,
        "kernel_address": f"0x{kernel_address:08x}",
        "dtb_address": f"0x{TAGS_ADDRESS:08x}",
        "kernel_allocation_bytes": image_size,
        "kernel_file_bytes": len(kernel),
        "dtb_bytes": len(dtb),
        "boot_image_bytes": len(image),
        "page_size": PAGE_SIZE,
        "cmdline": cmdline.decode("ascii"),
        "framebuffer_relocation": resources is not None,
        "storage_mode": "ram" if ram_only else "disk",
        "sha256": {name: hashlib.sha256(value).hexdigest()
                   for name, value in (("kernel", kernel), ("elf", elf), ("dtb", dtb), ("boot_image", image))},
        "requirements": ["matching device and working lk2nd-msm8916 verified separately",
                         entry_requirement,
                         "working bootloader display and compatible panel",
                         "stock recovery materials verified before any device writes"],
    }
    if resources is not None:
        manifest['resources']={'format':'SORZ v3 / raw LZMA / CRC32',
            'compressed_bytes':len(ramdisk),'expanded_bytes':len(expanded),
            'ramdisk_address':f'0x{RAMDISK_ADDRESS:08x}',
            'ramdisk_end':f'0x{RAMDISK_ADDRESS+len(ramdisk):08x}',
            'expanded_address':'selected from validated free RAM at or above 0x90000000',
            'source_sha256':hashlib.sha256(resources).hexdigest(),
            'sha256':hashlib.sha256(expanded).hexdigest(),
            'transport_sha256':hashlib.sha256(ramdisk).hexdigest()}
        if extra_files:
            for kind,prefix in (('wifi_resources',b'/firmware/wcnss/'),('adreno_resources',b'/firmware/adreno/')):
                # The Wi-Fi profile holds the SSID, station MAC and SAE password
                # or PMK. An unsalted digest would let anyone holding this
                # manifest test password guesses offline, so record its size only.
                entries={name.decode('ascii'):{'bytes':len(content)}|({} if name==b'/system/wifi-profile' else
                                                                    {'sha256':hashlib.sha256(content).hexdigest()})
                         for name,content in extra_files.items() if name.startswith(prefix) or (kind=='wifi_resources' and name==b'/system/wifi-profile')}
                if entries:manifest['resources'][kind]=entries
        manifest['requirements']+=['protected kernel with SORZ decoding',
            'lk2nd continuous-splash framebuffer relocation support',
            'reported RAM and live framebuffer must not overlap the ramdisk or expanded resources']
    if release is not None:manifest['release']=release
    if resources is not None:
        manifest['resources']['apps']=app_ids(bundle_files(expanded))
        if strip_apps:manifest['resources']['apps_left_out']=app_ids(bundle_files(resources))
    return image, manifest


def update_header(release, boot, board=BOARD):
    return system_image.update_header(release, boot, board)


def make_install_files(kernel, elf, dtb, ramdisk, release, jsc=None):
    """The installed system from a RAM image's compressed resources: lk2nd's
    boot partition gets the same boot image with sos2.storage=installed, which
    keeps apps and data on userdata. The update package carries it for the
    updater."""
    expanded = unpack_resources(ramdisk)
    files = {}
    for i in range(struct.unpack_from("<I", expanded, 12)[0]):
        name, offset, length = struct.unpack_from("<128sII", expanded, 16 + i * 136)
        files[name.split(b"\0", 1)[0]] = expanded[offset:offset + length]
    # The RAM image's resources, which keep it RAM-only; the installed boot
    # image's sos2.storage=installed gives the installed system its data
    # volume on userdata (fs.c, include/system_store.h).
    if files.get(b"/system/storage-mode") != b"RAM1":
        raise PackagingError("the installed system needs RAM-only resources")
    if files.get(b"/system/release") != validate_release(release):
        raise PackagingError("the resources must name the same release")
    payload, _ = boot_payload(kernel, elf, dtb)
    # relocate as for the RAM image: lk2nd loads the ramdisk to 0x82000000.
    cmdline = CMDLINE + b",relocate sos2.storage=installed"
    cmdline = with_jsc_options(cmdline, jsc)
    boot = android_image(payload, cmdline, ramdisk)
    if len(boot) > BOOT_PARTITION_SPACE:
        raise PackagingError(f"flash-boot.img needs {len(boot)} bytes; the boot partition holds "
                             f"{BOOT_PARTITION_SPACE} after lk2nd")
    return install_outputs(release, BOARD, INSTALL_FILES, boot, b"/system/wifi-profile" in files, cmdline,
                           wifi_firmware=any(name.startswith(b"/firmware/wcnss/") for name in files))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", required=True, type=Path, help="Redmi 2 ARM32 kernel image")
    parser.add_argument("--elf", required=True, type=Path, help="matching Redmi 2 ELF (rejects QEMU images)")
    parser.add_argument("--dtb", required=True, type=Path, help="compiled boards/redmi2/boot.dts")
    parser.add_argument("--output", required=True, type=Path, help="output boot image; also writes .json manifest")
    parser.add_argument('--resources',type=Path,help='native WebKit SORB bundle; delivered as a compressed ramdisk')
    parser.add_argument('--ram-only',action='store_true',help='temporary browser session; never initialize or access a disk')
    parser.add_argument('--wifi-firmware-dir',type=Path,help='local matching wcnss.mdt, split segments and board NV')
    parser.add_argument('--wifi-profile',type=Path,help='explicit Wi-Fi profile created by tools/redmi2_wifi.py')
    parser.add_argument('--adreno-firmware-dir',type=Path,help='pinned A306 firmware pair and redistribution notices')
    parser.add_argument('--release',help='the build\'s name for the updater, 1-47 printable ASCII characters')
    parser.add_argument('--jsc',help='JavaScriptCore options for pages, comma-separated (the sos2.jsc= boot argument)')
    parser.add_argument('--install-dir',type=Path,help='also write the installed system and update package here (RAM-only images)')
    args = parser.parse_args(argv)
    manifest_path = args.output.with_suffix(args.output.suffix + ".json")
    install = [args.install_dir/name for name in (*INSTALL_FILES, 'userdata.img', 'install.json')] if args.install_dir else []
    try:
        if args.install_dir and not (args.ram_only and args.resources and args.release):
            raise PackagingError('the installed system needs --ram-only, --resources and --release')
        extra_files=None
        if args.wifi_profile and not args.wifi_firmware_dir:raise PackagingError('a bootstrap Wi-Fi profile requires matching firmware')
        if args.wifi_firmware_dir:
            from redmi2_wifi import resources
            try:extra_files=resources(args.wifi_firmware_dir,args.wifi_profile)
            except (ValueError,OSError) as error:raise PackagingError(str(error)) from error
        if args.adreno_firmware_dir:
            if not args.resources:raise PackagingError('Adreno firmware requires a resource bundle')
            from adreno_firmware import resources as adreno_resources
            try:extra_files={**(extra_files or {}),**adreno_resources(args.adreno_firmware_dir)}
            except (ValueError,OSError) as error:raise PackagingError(str(error)) from error
        outputs_paths = (args.output, manifest_path, *install)
        if args.wifi_firmware_dir and any(out.resolve().is_relative_to(args.wifi_firmware_dir.resolve()) for out in outputs_paths):
            raise PackagingError('output must not overwrite the firmware backup')
        if args.adreno_firmware_dir and any(out.resolve().is_relative_to(args.adreno_firmware_dir.resolve()) for out in outputs_paths):
            raise PackagingError('output must not overwrite the Adreno firmware backup')
        inputs = (args.kernel, args.elf, args.dtb)
        all_inputs=inputs+((args.resources,) if args.resources else ())+((args.wifi_profile,) if args.wifi_profile else ())
        if any(out.resolve() == src.resolve() for out in outputs_paths for src in all_inputs):
            raise PackagingError("output must not overwrite an input file")
        kernel, elf, dtb = (path.read_bytes() for path in inputs)
        resources = args.resources.read_bytes() if args.resources else None
        # The phone's images build in no apps: the updater is part of the system.
        image, manifest = make_boot_image(kernel, elf, dtb,
                                          resources=resources,extra_files=extra_files,ram_only=args.ram_only,
                                          release=args.release,strip_apps=resources is not None,jsc=args.jsc)
        outputs = [(args.output, image),
                   (manifest_path, (json.dumps(manifest, indent=2) + "\n").encode("utf-8"))]
        if args.install_dir:
            files = make_install_files(kernel, elf, dtb, android_ramdisk(image), args.release, args.jsc)
            args.install_dir.mkdir(parents=True, exist_ok=True)
            outputs += [(args.install_dir/name, data) for name, data in files.items()]
        args.output.parent.mkdir(parents=True, exist_ok=True)
        write_outputs(outputs)
    except (OSError, PackagingError) as exc:
        print(f"Cannot package Redmi 2 image: {exc}", file=sys.stderr)
        return 1
    print(f"Created boot image: {args.output} ({len(image)} bytes)")
    print(f"Manifest: {manifest_path}; no device was accessed.")
    if args.install_dir:
        print(f"Installed system and update: {args.install_dir} ({', '.join(INSTALL_FILES)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
