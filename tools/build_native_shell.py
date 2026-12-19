"""Build /bin/shell and its read-only app runtimes and C headers for the current target."""
from pathlib import Path
import json
import re
import subprocess

import arch
import build_native_gles as gles
import build_native_runtime as runtime
from native_sources import apply_patch


ROOT = runtime.ROOT
PROGRAM = ROOT / 'programs/shell'
AGENT = PROGRAM / 'agent'
BROWSER = ROOT / 'programs/browser'
RABBIT2 = ROOT / 'sdk/rabbit2'
STB = ROOT / 'third_party/stb'
TCC = runtime.BASE / 'src/tinycc'
OUT = runtime.BASE / 'shell'
PATCH = ROOT / 'tools/browser/patches/tinycc-0.9.27-sos2.patch'
ARM_CMP = ROOT / 'tools/browser/patches/tinycc-0.9.27-arm-cmp.patch'
ARM_BLX = ROOT / 'tools/browser/patches/tinycc-0.9.27-arm-blx.patch'
ARM64_ADDRESS = ROOT / 'tools/browser/patches/tinycc-0.9.27-arm64-address.patch'
LINES = ROOT / 'tools/browser/patches/tinycc-0.9.27-lines.patch'


def sources():
    # The lock covers TinyCC and Newlib. Checking a prebuilt engine does
    # not need their source trees.
    return [Path(__file__).resolve(), runtime.LOCK, PATCH, ARM_CMP, ARM_BLX, ARM64_ADDRESS, LINES,
            *PROGRAM.rglob('*.[ch]'), *AGENT.glob('*.cpp'), *RABBIT2.glob('*.[ch]'), STB / 'stb_image.h',
            ROOT / 'docs/manual.md', ROOT / 'docs/rabbit2.md',
            ROOT / 'sdk/runtime/app.ld', ROOT / 'sdk/include/sos2/gles.h',
            ROOT / 'sdk/include/sos2/graphics.h', ROOT / 'include/user_abi.h',
            ROOT / 'include/boot/elf.h', ROOT / 'include/apps.h', ROOT / 'include/runtime_files.h']


def headers():
    """Use the SDK's include graph, substituting TinyCC's compiler headers
    for GCC's. SORB has 128 entries including the board's firmware and fonts."""
    names = ('sos2.h', 'sos2/graphics.h', 'sos2/gles.h', 'sos2/terminal.h', 'arpa/inet.h',
             'assert.h', 'ctype.h', 'dirent.h', 'errno.h', 'fcntl.h', 'inttypes.h', 'limits.h',
             'math.h', 'pthread.h', 'stdint.h', 'stdio.h', 'stdlib.h', 'string.h', 'sys/mman.h',
             'sys/stat.h', 'sys/statvfs.h', 'time.h', 'unistd.h')
    stub = ''.join(f'#include <{name}>\n' for name in names)
    deps = subprocess.run([arch.tool('gcc'), *runtime.sdk_flags(), '-M', '-x', 'c', '-'],
                          input=stub, text=True, cwd=ROOT, check=True, capture_output=True)
    # SDK wrappers (time.h, limits.h) use #include_next to reach Newlib.
    paths = {f'/lib/tcc/include/{p.name}': p for p in (TCC / 'include').glob('*.h')}
    folders = (('include', ROOT / 'sdk/include'), ('include', ROOT / 'sdk/libc'),
               ('include', ROOT / 'include'), ('newlib', runtime.SYSROOT / 'include'))
    for filename in deps.stdout.replace('\\\n', ' ').split()[1:]:
        path = Path(filename).resolve()
        for prefix, folder in folders:
            if path.is_relative_to(folder):
                paths[f'/lib/tcc/{prefix}/{path.relative_to(folder)}'] = path
                break
    return paths


def app_runtime(rabbit2):
    """Prelink SDK startup, TLS and libraries with GCC. TinyCC only needs to
    link the app's own code against the exported addresses in this image."""
    name = 'rabbit2' if rabbit2 else 'c'
    linked, stripped = OUT/(name+'.elf'), OUT/(name+'.runtime')
    inputs = ['-I'+str(PROGRAM), '-I'+str(RABBIT2), ROOT/'sdk/runtime/app.c', '-T', ROOT/'sdk/runtime/app.ld']
    libraries = ['-lterminal', '-lgraphics', '-lgles']
    if rabbit2:
        inputs += ['-DRABBIT2_RUNTIME', '-I'+str(STB), '-Wall', '-Wextra', '-Werror',
                   RABBIT2/'r2_vm.c', RABBIT2/'r2_compile.c', RABBIT2/'r2_core.c',
                   RABBIT2/'r2_assets.c', RABBIT2/'r2_platform.c', RABBIT2/'r2_gfx3d.c']
    else:
        # Newlib's assertions can reuse fprintf instead of pulling in a
        # second, integer-only formatter. Only the C runtime exports fprintf.
        inputs.append('-Wl,--defsym,fiprintf=fprintf')
        # Retain the SDK interfaces and the on-device Newlib / POSIX subset.
        exports = set("""
            malloc free calloc realloc posix_memalign
            memcpy memmove memset memcmp memchr memrchr strlen strnlen
            strcpy strncpy strcmp strncmp strcasecmp strncasecmp
            strchr strrchr strstr strcat strncat strdup strndup
            atoi strtol strtoul strtoll strtoull strtod strtof strtoimax strtoumax
            abs imaxabs imaxdiv qsort bsearch rand srand
            open read write pread pwrite close lseek stat fstat lstat access
            mkdir rmdir unlink rename remove fsync ftruncate fcntl realpath statvfs
            dup dup2 isatty fileno fopen freopen fclose fread fwrite fseek ftell fflush
            fgets fputs fgetc fputc getchar putchar getc putc puts ungetc
            printf fprintf sprintf snprintf vprintf vfprintf vsprintf vsnprintf
            scanf fscanf sscanf vscanf vfscanf vsscanf
            feof ferror clearerr perror strerror setbuf setvbuf
            opendir readdir closedir getcwd chdir
            time clock clock_gettime clock_getres nanosleep usleep sleep gettimeofday
            gmtime localtime mktime strftime difftime
            getentropy getpid sysconf mmap munmap mprotect madvise
            inet_pton htonl ntohl htons ntohs
            pthread_create pthread_join pthread_detach pthread_exit pthread_self pthread_equal pthread_once
            pthread_attr_init pthread_attr_destroy pthread_attr_setstacksize pthread_attr_getstacksize
            pthread_attr_setdetachstate pthread_attr_getdetachstate
            pthread_mutex_init pthread_mutex_destroy pthread_mutex_lock pthread_mutex_trylock
            pthread_mutex_timedlock pthread_mutex_unlock
            pthread_mutexattr_init pthread_mutexattr_destroy pthread_mutexattr_settype pthread_mutexattr_gettype
            pthread_cond_init pthread_cond_destroy pthread_cond_wait pthread_cond_timedwait
            pthread_cond_signal pthread_cond_broadcast
            pthread_condattr_init pthread_condattr_destroy pthread_condattr_setclock pthread_condattr_getclock
            pthread_rwlock_init pthread_rwlock_destroy pthread_rwlock_rdlock pthread_rwlock_tryrdlock
            pthread_rwlock_wrlock pthread_rwlock_trywrlock pthread_rwlock_unlock
            pthread_key_create pthread_key_delete pthread_getspecific pthread_setspecific
            sched_yield
            sqrt sqrtf sin sinf cos cosf tan tanf asin asinf acos acosf atan2 atan2f
            pow powf log logf exp expf floor floorf ceil ceilf round roundf fabs fabsf fmod fmodf hypot hypotf
            _ctype_ isalnum isalpha isblank iscntrl isdigit isgraph islower isprint ispunct isspace isupper isxdigit tolower toupper
            exit atexit abort __errno __getreent __assert_func __srget_r __swbuf_r
        """.split())
        # Use the same EGL and GLES stubs as the host SDK. Mesa stays in /lib/gles.
        exports.update(gles.functions())
        for header in ('sdk/include/sos2.h', 'sdk/include/sos2/terminal.h',
                       'sdk/include/sos2/gles.h', 'sdk/include/sos2/graphics.h'):
            exports.update(re.findall(r'^\w+ ((?:term|gfx|sos2)_\w+)\(', (ROOT/header).read_text(), re.M))
        if arch.ARCH == 'arm32':
            exports.update('__aeabi_idiv __aeabi_uidiv __aeabi_idivmod __aeabi_uidivmod __aeabi_ldivmod __aeabi_uldivmod'.split())
            exports.update('__aeabi_llsl __aeabi_llsr __aeabi_lasr __aeabi_f2lz __aeabi_d2lz __aeabi_f2ulz __aeabi_d2ulz __aeabi_l2f __aeabi_l2d __aeabi_ul2f __aeabi_ul2d'.split())
            # TinyCC uses these for local array initializers and structure copies.
            exports.update('__aeabi_memset __aeabi_memcpy __aeabi_memmove __aeabi_memmove4 __aeabi_memmove8'.split())
        elif arch.X86:
            exports.update('__divdi3 __moddi3 __udivdi3 __umoddi3 __ashldi3 __lshrdi3 __ashrdi3'.split())
            exports.update('__fixdfdi __fixsfdi __fixxfdi __fixunsdfdi __fixunssfdi __fixunsxfdi'.split())
            exports.update('__floatundidf __floatundisf __floatundixf'.split())
        elif arch.X64:
            exports.update('__fixunsdfdi __fixunssfdi __fixunsxfdi __floatundidf __floatundisf __floatundixf'.split())
        inputs += ['-Wl,-u,'+symbol for symbol in sorted(exports)]
    subprocess.run([arch.tool('gcc'), *runtime.sdk_flags(), '-Os', *inputs, '-o', linked,
                    *runtime.link_flags(), *libraries, *runtime.link_libraries()],
                   cwd=ROOT, check=True)
    if not rabbit2:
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
    # Shell and the loader only use program headers. Dropping the section
    # table can save a whole page when Shell appends the payload.
    strip = arch.tool('strip')
    option = '--strip-section-headers'
    if option not in subprocess.check_output([strip, '--help'], text=True):
        option = '--strip-all'
    subprocess.run([strip, option, '-o', stripped, linked], check=True)
    return stripped


def agent_objects():
    # Keep the model's optional reference in step with the on-device API.
    manual = (ROOT/'docs/manual.md').read_text()
    c = manual[manual.index('## Building and installing'):manual.index('## `<sos2/system.h>`')]
    rabbit = (ROOT/'docs/rabbit2.md').read_text()
    (OUT/'reference.inc').write_text(
        'static const char c_reference[] = ' + json.dumps(c, ensure_ascii=False) + ';\n'
        'static const char rabbit_reference[] = ' + json.dumps(rabbit, ensure_ascii=False) + ';\n')
    # The browser's HTTP transport has no WebKit dependencies.
    for source in [*sorted(AGENT.glob('*.cpp')), BROWSER/'http_client.cpp',
                   BROWSER/'http_parser.cpp', BROWSER/'http2_session.cpp']:
        obj = OUT/(source.stem+'.o')
        subprocess.run([arch.tool('g++'), *runtime.FLAGS.split(), *runtime.sdk_includes(True),
                        '-Os', '-std=c++23', '-Wall', '-Wextra', '-Werror',
                        f'-I{PROGRAM}', f'-I{OUT}', f'-I{RABBIT2}', f'-I{BROWSER}', '-c', source, '-o', obj],
                       cwd=ROOT, check=True)
        yield obj


def files():
    runtime.sources('tinycc')
    apply_patch(TCC, PATCH, '.sos2-port', 'TinyCC')
    apply_patch(TCC, LINES, '.sos2-lines', 'TinyCC source locations')
    if arch.ARCH == 'arm32':
        apply_patch(TCC, ARM_CMP, '.sos2-arm-cmp', 'TinyCC ARM')
        apply_patch(TCC, ARM_BLX, '.sos2-arm-blx', 'TinyCC ARM')
    elif arch.ARCH == 'arm64':
        apply_patch(TCC, ARM64_ADDRESS, '.sos2-arm64-address', 'TinyCC ARM64')
    OUT.mkdir(parents=True, exist_ok=True)
    runtimes = {'/lib/tcc/c.runtime': app_runtime(False), '/lib/tcc/rabbit2.runtime': app_runtime(True)}
    obj = OUT / 'libtcc.o'
    subprocess.run([arch.tool('gcc'), *runtime.sdk_flags(), '-Os', '-fno-strict-aliasing',
                    f'-I{PROGRAM}', '-Dopen=shell_tcc_open', '-c', TCC / 'libtcc.c', '-o', obj], cwd=ROOT, check=True)
    rabbit2_shell = (RABBIT2 / 'r2_vm.c', RABBIT2 / 'r2_compile.c', RABBIT2 / 'r2_core.c')
    program = runtime.build_program(PROGRAM, OUT,
                                   ['terminal', 'mbedtls', 'mbedx509', 'mbedcrypto', 'nghttp2',
                                    'brotlidec', 'brotlicommon', 'png', 'z'], includes=(TCC, OUT, RABBIT2),
                                   extra_inputs=(obj, *rabbit2_shell, *agent_objects()), cxx=True)
    return {'/bin/shell': program, '/lib/tcc/COPYING': TCC / 'COPYING', **runtimes, **headers()}
