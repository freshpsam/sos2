"""Shared SORZ ramdisks, system update envelopes and provisioned release files."""
import array
import hashlib
import json
import lzma
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import zlib

import runtime_bundle
from runtime_bundle import ELF, PackagingError, SHARED_CODE, bundle_files, static_executable


# SORZ v3 resources: a 128-byte header and one raw LZMA stream with an end
# marker, which the kernel decodes with third_party/lzma
# (kernel/protection/boot_bundle.c). The header carries the LZMA properties
# byte; the kernel accepts lc+lp <= 3 and sizes the dictionary to the whole
# output. lp=1 suits the engine's 2- and 4-byte instructions: LZMA's default
# lc=3, lp=0 makes the resources about 0.5% larger.
# The shared code of the engine and the GL library goes through branch filters
# first, which make each call's target absolute, so that calls to one function
# repeat: xz's ARM64 filter for AArch64 code, about 7% smaller compressed, and
# for ARM32 code, mostly Thumb-2 with ARM libraries, an ARM and a Thumb-2
# filter over each instruction set's ranges, about 9%. The header names up to
# SORZ_RANGES filters with their ranges of the expanded data, which the
# kernel converts back.
LZMA_FILTERS = [{'id': lzma.FILTER_LZMA1, 'preset': 9 | lzma.PRESET_EXTREME,
                 'dict_size': 64 * 1024 * 1024, 'lc': 2, 'lp': 1, 'pb': 2}]
LZMA_PROPERTIES = (LZMA_FILTERS[0]['pb'] * 5 + LZMA_FILTERS[0]['lp']) * 9 + LZMA_FILTERS[0]['lc']
SORZ_MAGIC = 0x5a524f53
SORZ_VERSION = 3
SORZ_HEADER = 128
SORZ_RANGES = 8
SORZ_FILTER_NONE = 0
SORZ_FILTER_ARM64 = 1
SORZ_FILTER_ARM = 2
SORZ_FILTER_THUMB = 3

UPDATE_HEADER = 4096
UPDATE_VERSION = 2
RELEASE_MAX = 47


def arm64_branches(data,position,encode):
    """xz's ARM64 branch filter (liblzma/simple/arm64.c) over whole words:
    BL's and ADRP's relative targets become absolute from each word's
    position in the expanded data when encoding, and relative again when
    decoding."""
    words=array.array('I');words.frombytes(data[:len(data)//4*4])
    if sys.byteorder!='little':words.byteswap()
    sign=1 if encode else -1
    for i,word in enumerate(words):
        if word>>26==0x25:
            words[i]=0x94000000|((word+sign*((position+4*i)>>2))&0x03ffffff)
        elif word&0x9f000000==0x90000000:
            source=(word>>29)&3|(word>>3)&0x001ffffc
            if (source+0x00020000)&0x001c0000:continue
            target=(source+sign*((position+4*i)>>12))&0xffffffff
            words[i]=word&0x9000001f|(target&3)<<29|(target&0x0003fffc)<<3|(-(target&0x00020000))&0x00e00000
    if sys.byteorder!='little':words.byteswap()
    return words.tobytes()+data[len(data)//4*4:]


def arm_branches(data,position,encode):
    """ARM's B and BL with the always condition, and BLX, over whole words, as
    arm64_branches does AArch64's: B's and BL's targets count words, BLX's, a
    Thumb function's, halfwords, with its H bit the lowest."""
    out=bytearray(data);sign=1 if encode else -1
    for match in re.finditer(rb'[\xea\xeb\xfa\xfb]',data[3:len(data)//4*4:4]):
        i=match.start()*4;word,=struct.unpack_from('<I',out,i);top=word>>24;pc=position+i+8
        if top<0xfa:word=top<<24|(word+sign*(pc>>2))&0xffffff
        else:
            target=((word&0xffffff)<<1|top&1)+sign*(pc>>1)
            word=(0xfa|target&1)<<24|target>>1&0xffffff
        struct.pack_into('<I',out,i,word)
    return bytes(out)


# A walk over Thumb-2 instructions up to the next BL, BLX or B.W: a halfword
# from 0xe800 up starts a 32-bit instruction, one from 0xf000 to 0xf7ff a
# branch if its second halfword says so (BLX with its H bit clear).
_EVEN=b'['+b''.join(re.escape(bytes([byte])) for byte in range(0,256,2))+b']'
_ODD=b'['+b''.join(re.escape(bytes([byte])) for byte in range(1,256,2))+b']'
THUMB_BRANCH=re.compile(
    rb'(?:.[\x00-\xe7]|.[\xe8-\xef\xf8-\xff]..|.[\xf0-\xf7](?:.[\x00-\x8f\xa0-\xaf]|'+_ODD+rb'[\xc0-\xcf\xe0-\xef]))*+'
    rb'.[\xf0-\xf7](?:.[\x90-\x9f\xb0-\xbf\xd0-\xdf\xf0-\xff]|'+_EVEN+rb'[\xc0-\xcf\xe0-\xef])',re.DOTALL)


def thumb_branches(data,position,encode):
    """Thumb-2's BL, BLX and B.W, as arm_branches does ARM's: their 24-bit
    fields hold the target in halfwords, with S, J1 and J2 as its top bits.
    BLX's target counts from the word-aligned PC, as the instruction does. The
    walk sees the same instructions both ways: filtering keeps the bits it
    reads."""
    out=bytearray(data);i=0
    while match:=THUMB_BRANCH.match(data,i):
        i=match.end();first,second=struct.unpack_from('<2H',data,i-4)
        pc=position+i if second&0xd000!=0xc000 else position+i&~3
        if encode:
            s=first>>10&1
            offset=s<<23|(~(second>>13^s)&1)<<22|(~(second>>11^s)&1)<<21|(first&0x3ff)<<11|second&0x7ff
            target=offset+(pc>>1)&0xffffff
            first=first&0xf800|target>>13
            second=second&0xd000|(target>>12&1)<<13|(target>>11&1)<<11|target&0x7ff
        else:
            target=(first&0x7ff)<<13|(second>>13&1)<<12|second&0xfff
            offset=target-(pc>>1)&0xffffff;s=offset>>23
            first=first&0xf800|s<<10|offset>>11&0x3ff
            second=second&0xd000|(~(offset>>22^s)&1)<<13|(~(offset>>21^s)&1)<<11|offset&0x7ff
        struct.pack_into('<2H',out,i-4,first,second)
    return bytes(out)


BRANCH_FILTERS={SORZ_FILTER_ARM64:arm64_branches,SORZ_FILTER_ARM:arm_branches,SORZ_FILTER_THUMB:thumb_branches}


def arm32_runs(program,offset):
    """An ARM32 program's code by instruction set, as runs [filter, start,
    end] of the expanded data, where the program starts at offset: its
    executable segment in 4 KiB blocks, ARM where at least 40% of the words
    carry ARM's always condition, Thumb-2 elsewhere."""
    phoff,=struct.unpack_from('<I',program,28);size,count=struct.unpack_from('<2H',program,42)
    if size!=32 or phoff+32*count>len(program):return []
    code=[(start,start+length) for kind,start,_,_,length,_,flags,_ in
          (struct.unpack_from('<8I',program,phoff+32*i) for i in range(count))
          if kind==1 and flags&1 and length and start+length<=len(program)]
    if len(code)!=1 or code[0][0]%4:return []
    start,end=code[0][0],code[0][1]//4*4
    condition=program[start+3:end:4].translate(bytes(0xe0<=byte<=0xef for byte in range(256)))
    runs=[]
    for block in range(start,end,4096):
        words=condition[(block-start)//4:(block-start)//4+1024]
        kind=SORZ_FILTER_ARM if 10*sum(words)>=4*len(words) else SORZ_FILTER_THUMB
        if runs and runs[-1][0]==kind:runs[-1][2]=offset+min(end,block+4096)
        else:runs.append([kind,offset+block,offset+min(end,block+4096)])
    return runs


def branch_filters(data):
    """The branch filters for a SORB, as (filter, start, length): the shared
    code (SHARED_CODE) by instruction set, AArch64's whole,
    ARM32's in runs, the shortest of which go to their neighbours in the same
    program until SORZ_RANGES remain. Every choice decodes; a poor one only
    compresses worse."""
    programs=[]
    for i in range(struct.unpack_from('<I',data,12)[0]):
        name,offset,size=struct.unpack_from('<128sII',data,16+i*136)
        program=data[offset:offset+size]
        if name.split(b'\0',1)[0] not in SHARED_CODE or size<52:continue
        machine,=struct.unpack_from('<H',program,18)
        if program[:7]==b'\x7fELF\x02\x01\x01' and machine==183:programs.append([[SORZ_FILTER_ARM64,offset,offset+size//4*4]])
        if program[:7]==b'\x7fELF\x01\x01\x01' and machine==40:programs.append(arm32_runs(program,offset))
    while sum(map(len,programs))>SORZ_RANGES:
        shortest=min(((runs,i) for runs in programs if len(runs)>1 for i in range(len(runs))),
                     key=lambda c:c[0][c[1]][2]-c[0][c[1]][1],default=None)
        if not shortest:break
        runs,i=shortest
        if i==0:runs[1][1]=runs[0][1];del runs[0]
        elif i==len(runs)-1:runs[i-1][2]=runs[i][2];del runs[i]
        else:runs[i-1][2]=runs[i+1][2];del runs[i:i+2]
    return sorted(((kind,first,last-first) for runs in programs for kind,first,last in runs),key=lambda f:f[1])


def filters_valid(filters,expanded):
    """Branch filters as the kernel accepts them: known ones over aligned,
    ordered, separate ranges of the expanded data, then unused ones, zero."""
    end=0;unused=False
    for kind,start,length in filters:
        if not kind:
            if start or length:return False
            unused=True;continue
        align=2 if kind==SORZ_FILTER_THUMB else 4
        if (unused or kind not in BRANCH_FILTERS or not length or start%align or length%align or
                start<end or start+length>expanded):return False
        end=start+length
    return True


def apply_filters(data,filters,encode):
    """data with each branch filter applied to its range."""
    out=bytearray(data)
    for kind,start,length in filters:
        if kind:out[start:start+length]=BRANCH_FILTERS[kind](bytes(out[start:start+length]),start,encode)
    return bytes(out)


def unpack_resources(packed):
    """The expanded SORB of a SORZ v3 ramdisk, decoded as the kernel does: with
    the header's properties byte, sizes and branch filter, checked against its
    CRC-32s."""
    if len(packed)<=SORZ_HEADER:raise PackagingError('truncated SORZ ramdisk')
    magic,version,header,size,expanded,crc,expanded_crc,properties=struct.unpack_from('<8I',packed)
    ranges=struct.unpack_from(f'<{3*SORZ_RANGES}I',packed,32)
    filters=[ranges[i:i+3] for i in range(0,len(ranges),3)]
    lc,lp,pb=properties%9,properties//9%5,properties//45
    if ((magic,version,header,size)!=(SORZ_MAGIC,SORZ_VERSION,SORZ_HEADER,len(packed)-SORZ_HEADER) or
            not 16<=expanded<=256*1024*1024 or pb>4 or lc+lp>3 or not filters_valid(filters,expanded) or
            zlib.crc32(packed[SORZ_HEADER:])!=crc):
        raise PackagingError('invalid SORZ v3 ramdisk header')
    try:
        data=lzma.decompress(packed[SORZ_HEADER:],format=lzma.FORMAT_RAW,
                             filters=[{'id':lzma.FILTER_LZMA1,'dict_size':expanded,'lc':lc,'lp':lp,'pb':pb}])
    except lzma.LZMAError as error:
        raise PackagingError('SORZ ramdisk does not decode: '+str(error)) from error
    if len(data)==expanded:data=apply_filters(data,filters,False)
    if len(data)!=expanded or zlib.crc32(data)!=expanded_crc:
        raise PackagingError('SORZ ramdisk does not decode to its recorded size and CRC-32')
    return data


def validate_release(release):
    """The build's name, shown in Update: 1-47 printable ASCII characters."""
    if (not isinstance(release, str) or not 1 <= len(release) <= RELEASE_MAX
            or not all(" " <= c <= "~" for c in release)):
        raise PackagingError(f"release must be 1-{RELEASE_MAX} printable ASCII characters")
    return release.encode("ascii")


# Verify both prelinked SDK runtimes and the headers used by Shell.
APP_RUNTIMES = (b'/lib/tcc/c.runtime', b'/lib/tcc/rabbit2.runtime')
SHELL_RESOURCES = (
    'COPYING', 'include/sos2/features.h', 'include/sos2/abi.h',
    'include/sos2.h', 'include/sos2/terminal.h', 'include/sos2/graphics.h',
    'include/sos2/gles.h', 'include/pthread.h', 'include/sys/mman.h',
    'include/arpa/inet.h', 'include/netinet/in.h', 'include/sys/stat.h', 'include/sys/statvfs.h',
    'newlib/EGL/egl.h', 'newlib/EGL/eglext.h', 'newlib/EGL/eglplatform.h',
    'newlib/GLES3/gl32.h', 'newlib/GLES3/gl3platform.h', 'newlib/KHR/khrplatform.h',
    'include/user_abi.h', 'include/stddef.h', 'newlib/inttypes.h', 'newlib/stdio.h',
)


def device_files(bundle, arch):
    """Check system executables and keep the local app namespace out of boot."""
    files = bundle_files(bundle)
    hint = f'run make ARCH={arch} engine'
    if any(name.startswith(b'/apps/') for name in files):
        raise PackagingError(f'apps belong on userdata, not in a system bundle; {hint}')
    for name in (b'/bin/update', b'/bin/shell', *APP_RUNTIMES, *SHARED_CODE):
        static_executable(files.get(name, b''), ELF[arch], name.decode(), hint)
    for resource in SHELL_RESOURCES:
        if not files.get(f'/lib/tcc/{resource}'.encode()):
            raise PackagingError(f'missing /lib/tcc/{resource}; {hint}')
    return files


def sorb(files):
    """A SORB of these files in their order (runtime_bundle.sorb)."""
    try:
        return runtime_bundle.sorb(files)
    except ValueError as error:
        raise PackagingError(str(error)) from error


def sorz(data):
    """The SORZ v3 ramdisk for an expanded SORB, checked by decoding it again;
    the shared code goes through the branch filters."""
    filters=branch_filters(data)
    if not filters_valid(filters,len(data)) or len(filters)>SORZ_RANGES:
        raise PackagingError('invalid branch filter ranges for the shared code')
    compressed=lzma.compress(apply_filters(data,filters,True),format=lzma.FORMAT_RAW,filters=LZMA_FILTERS)
    ranges=[value for branch_filter in filters for value in branch_filter]
    header=struct.pack(f'<8I{3*SORZ_RANGES}I',SORZ_MAGIC,SORZ_VERSION,SORZ_HEADER,len(compressed),len(data),
                       zlib.crc32(compressed),zlib.crc32(data),LZMA_PROPERTIES,
                       *ranges,*[0]*(3*SORZ_RANGES-len(ranges)))
    packed=header+compressed
    if unpack_resources(packed)!=data:
        raise PackagingError('compressed resources do not decode to the bundle')
    return packed


def update_header(release, boot, board):
    """A system update's first 4 KiB (struct system_update_header in
    include/system_store.h): the release and board, where the boot image
    follows with its size and SHA-256, the file's size and a CRC-32 of the 124
    bytes before it."""
    fields = struct.pack("<8sII16s48sII32sI", b"SOS2UPDT", UPDATE_VERSION, UPDATE_HEADER, board,
                         validate_release(release), UPDATE_HEADER, len(boot),
                         hashlib.sha256(boot).digest(), UPDATE_HEADER + len(boot))
    return (fields + struct.pack("<I", zlib.crc32(fields))).ljust(UPDATE_HEADER, b"\0")


def fresh_userdata():
    """A marked littlefs seed that the kernel grows to its partition or disk."""
    mkfs = Path(__file__).resolve().parents[1] / 'build/host/mkfs'
    with tempfile.TemporaryDirectory() as directory:
        image = Path(directory) / 'userdata.img'
        subprocess.run([mkfs, '--userdata', image, '2'], check=True)
        return image.read_bytes()


def install_outputs(release, board, names, boot, profile, cmdline=None, update_image=None, *, wifi_firmware, flash=None, vbmeta=None):
    """What tools/publish_pages.py publishes of a device's installed system:
    names' boot image, the update package (update_header, then update_image,
    the boot image unless given) and install.json, which lists both with
    their sizes and SHA-256s, the boot command line when given, whether the
    Wi-Fi firmware and a Wi-Fi profile are inside, and the commands of a
    first install from the loader's fastboot."""
    image = boot if update_image is None else update_image
    outputs = dict(zip(names, (boot, update_header(release, image, board) + image)))
    manifest = {"release": release, "board": board.decode("ascii")}
    if cmdline is not None:
        manifest["boot_cmdline"] = cmdline.decode("ascii")
    manifest["wifi_firmware"] = wifi_firmware
    manifest["wifi_profile"] = profile
    outputs["userdata.img"] = fresh_userdata()
    if vbmeta is not None:
        outputs["vbmeta-disabled.img"] = vbmeta
    manifest["first_install"] = ("a fresh installation replaces all existing userdata. "
                                 "Back up your files and verify the image hashes before flashing.")
    manifest["flash"] = flash if flash is not None else [
        "fastboot erase userdata", "fastboot flash userdata userdata.img",
        "fastboot flash boot flash-boot.img", "fastboot reboot"]
    manifest["files"] = {name: {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                         for name, data in outputs.items()}
    outputs["install.json"] = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")
    return outputs


def installed_files(bundle, release, arch):
    """System executables and metadata for an installed image with a RAM boot option."""
    files = device_files(bundle, arch)
    if b'/system/wifi-profile' in files:
        raise PackagingError('the input bundle already contains a Wi-Fi profile')
    if b'/system/release' in files or b'/system/storage-mode' in files:
        raise PackagingError('the input bundle already names a release or a storage policy')
    files[b'/system/release'] = validate_release(release)
    files[b'/system/storage-mode'] = b'RAM1'
    return files


def compressed_files(files):
    data = sorb(files)
    if len(data) > 256 * 1024 * 1024:
        raise PackagingError('expanded native resources exceed the kernel limit')
    return sorz(data)
