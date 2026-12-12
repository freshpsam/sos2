"""Build /bin/shell and its read-only app runtimes and C headers for the current target."""
from pathlib import Path
import re
import subprocess

import arch
import build_native_runtime as runtime
from native_sources import apply_patch


ROOT = runtime.ROOT
PROGRAM = ROOT / 'programs/shell'
TCC = runtime.BASE / 'src/tinycc'
OUT = runtime.BASE / 'shell'
PATCH = ROOT / 'tools/browser/patches/tinycc-0.9.27-sos2.patch'
ARM_CMP = ROOT / 'tools/browser/patches/tinycc-0.9.27-arm-cmp.patch'


def sources():
    # The lock covers TinyCC and Newlib. Checking a prebuilt engine does
    # not need their source trees.
    return [Path(__file__).resolve(), runtime.LOCK, PATCH, ARM_CMP, *PROGRAM.glob('*.[ch]'),
            ROOT / 'include/user_abi.h', ROOT / 'include/boot/elf.h',
            ROOT / 'include/gfx.h', ROOT / 'include/apps.h', ROOT / 'include/runtime_files.h']


def headers():
    """Use the SDK's include graph, substituting TinyCC's compiler headers
    for GCC's. SORB has 128 entries including the board's firmware and fonts."""
    names = ('sos2.h', 'sos2/graphics.h', 'sos2/terminal.h', 'assert.h', 'ctype.h',
             'dirent.h', 'errno.h', 'fcntl.h', 'limits.h', 'math.h', 'stdint.h',
             'stdio.h', 'stdlib.h', 'string.h', 'sys/stat.h', 'time.h', 'unistd.h')
    stub = ''.join(f'#include <{name}>\n' for name in names)
    deps = subprocess.run([arch.tool('gcc'), *runtime.sdk_flags(), '-M', '-x', 'c', '-'],
                          input=stub, text=True, cwd=ROOT, check=True, capture_output=True)
    # SDK wrappers (time.h, limits.h) use #include_next to reach Newlib.
    paths = {f'/lib/tcc/include/{p.name}': p for p in (TCC / 'include').glob('*.h')}
    folders = (('include', ROOT / 'sdk/include'), ('include', ROOT / 'include'),
               ('newlib', runtime.SYSROOT / 'include'))
    for filename in deps.stdout.replace('\\\n', ' ').split()[1:]:
        path = Path(filename).resolve()
        for prefix, folder in folders:
            if path.is_relative_to(folder):
                paths[f'/lib/tcc/{prefix}/{path.relative_to(folder)}'] = path
                break
    return paths


def app_runtime(rabbit):
    """Prelink SDK startup, TLS and libraries with GCC. TinyCC only needs to
    link the app's own code against the exported addresses in this image."""
    name = 'rabbit' if rabbit else 'c'
    linked, stripped = OUT/(name+'.elf'), OUT/(name+'.runtime')
    inputs = ['-I'+str(PROGRAM), ROOT/'sdk/runtime/app.c']
    if rabbit:
        inputs += ['-DRABBIT_RUNTIME', PROGRAM/'rabbit.c', PROGRAM/'files.c']
    else:
        # Retain the public surface, terminal and graphics interfaces and a
        # small Newlib subset. GCC's linker discards everything else.
        exports = set("""
            malloc free calloc realloc memcpy memmove memset memcmp memchr strlen
            strcpy strncpy strcmp strncmp strchr strrchr strstr strcat strncat strdup
            atoi strtol strtoul strtod abs qsort rand srand
            open read write close lseek stat fstat mkdir rmdir unlink rename remove
            dup dup2 isatty fileno fopen freopen fclose fread fwrite fseek ftell fflush
            fgets fputs fgetc fputc getchar putchar getc putc puts ungetc
            printf fprintf sprintf snprintf vprintf vfprintf vsprintf vsnprintf
            scanf fscanf sscanf vscanf vfscanf vsscanf
            feof ferror clearerr perror strerror setbuf setvbuf
            opendir readdir closedir getcwd chdir time clock usleep sleep gettimeofday
            sqrt sqrtf sin sinf cos cosf tan atan2 pow log exp floor ceil round fabs fmod
            exit abort __errno __getreent __assert_func __srget_r __swbuf_r
        """.split())
        for header in ('sdk/include/sos2.h', 'sdk/include/sos2/terminal.h', 'include/gfx.h'):
            exports.update(re.findall(r'^\w+ ((?:term|gfx|sos2)_\w+)\(', (ROOT/header).read_text(), re.M))
        if arch.ARCH == 'arm32':
            exports.update('__aeabi_idiv __aeabi_uidiv __aeabi_idivmod __aeabi_uidivmod __aeabi_ldivmod __aeabi_uldivmod'.split())
        elif arch.X86:
            exports.update('__divdi3 __moddi3 __udivdi3 __umoddi3'.split())
        inputs += ['-Wl,-u,'+symbol for symbol in sorted(exports)]
    subprocess.run([arch.tool('gcc'), *runtime.sdk_flags(), '-Os', *inputs, '-o', linked,
                    *runtime.link_flags(), '-lterminal', '-lgraphics', *runtime.link_libraries()],
                   cwd=ROOT, check=True)
    if not rabbit:
        # readelf preserves the Thumb low bit of ARM function pointers.
        table = subprocess.check_output([arch.tool('readelf'), '-Ws', linked], text=True)
        symbols = {}
        for line in table.splitlines():
            fields = line.split()
            if len(fields) == 8 and fields[4] in ('GLOBAL', 'WEAK') and fields[6].isdigit():
                if fields[7] in exports or fields[7] == 'term_stop':
                    symbols[fields[7]] = int(fields[1], 16)
        missing = exports - symbols.keys()
        if missing:
            raise RuntimeError(f'SDK symbols missing from {linked}: {sorted(missing)}')
        (OUT/'exports.inc').write_text(''.join(
            f'    {{"{symbol}", {address:#x}}},\n' for symbol, address in sorted(symbols.items())))
    subprocess.run([arch.tool('strip'), '--strip-all', '-o', stripped, linked], check=True)
    return stripped


def files():
    runtime.sources('tinycc')
    apply_patch(TCC, PATCH, '.sos2-port', 'TinyCC')
    if arch.ARCH == 'arm32':
        apply_patch(TCC, ARM_CMP, '.sos2-arm-cmp', 'TinyCC ARM')
    OUT.mkdir(parents=True, exist_ok=True)
    runtimes = {'/lib/tcc/c.runtime': app_runtime(False), '/lib/tcc/rabbit.runtime': app_runtime(True)}
    obj = OUT / 'libtcc.o'
    subprocess.run([arch.tool('gcc'), *runtime.sdk_flags(), '-Os', '-fno-strict-aliasing',
                    f'-I{PROGRAM}', '-c', TCC / 'libtcc.c', '-o', obj], cwd=ROOT, check=True)
    program = runtime.build_program(PROGRAM, OUT, ['terminal', 'mbedcrypto'], includes=(TCC, OUT),
                                   extra_inputs=(obj,))
    return {'/bin/shell': program, '/lib/tcc/COPYING': TCC / 'COPYING', **runtimes, **headers()}
