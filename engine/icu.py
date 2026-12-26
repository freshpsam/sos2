"""ICU, the browser's Unicode library, with its data for SOS2's language, English."""
import re
import shlex
import shutil
import subprocess

from engine import sdk, sources
from engine.arch import CPU, JOBS, LIB, SHARED, SYSROOT, TRIPLE
from engine.steps import compile_files, configure, install, locked, run, static_library
from tools.host import digest

OPTIONS = ['--disable-shared', '--enable-static', '--disable-tests', '--disable-samples', '--disable-extras',
           '--disable-dyload']

# Whole, ICU's data takes 33 MB, a quarter of the engine; trimmed, 4.7 MB. Kept:
# Unicode properties, normalization and IDNA, the break rules, time zones and the
# other supplemental data; the converters below; and in every locale tree, the
# break rules' included, the data of root and English, which its index then lists
# alone. Dropped: transliteration, spelled-out numbers, the word dictionaries
# (Chinese and Japanese, Southeast Asian), the line rules of Chinese and Japanese
# and the sentence rules of Greek, whose locales go, the other converters and
# locales; dates, numbers and collation in other languages fall back to the root
# locale's, and text in EUC-TW decodes to nothing. English alone keeps the Nexus
# 5's system within its 22 MiB boot partition (docs/nexus5.md).
LOCALES = {'root', 'en', 'en_001', 'en_US', 'en_US_POSIX'}
LOCALE_TREES = ('', 'brkitr/', 'coll/', 'curr/', 'lang/', 'region/', 'unit/', 'zone/')
DROPPED_TREES = ('rbnf/', 'translit/')
DROPPED = {f'brkitr/{name}' for name in (
    'burmesedict.dict cjdict.dict khmerdict.dict laodict.dict thaidict.dict line_cj.brk line_loose_cj.brk '
    'line_loose_phrase_cj.brk line_normal_cj.brk line_normal_phrase_cj.brk line_phrase_cj.brk sent_el.brk').split()}
CONVERTERS = set((
    # What WebKit's TextCodecICU decodes with, by the names ICU 78 gives them, but EUC-TW's.
    'ibm-912_P100-1995 ibm-914_P100-1995 ibm-915_P100-1995 iso-8859_10-1998 ibm-921_P100-1995 iso-8859_14-1998 '
    'ibm-923_P100-1998 ibm-878_P100-1996 macos-0_2-10.2 ibm-5346_P100-1998 ibm-5347_P100-1998 ibm-5350_P100-1998 '
    'ibm-9448_X100-2005 ibm-5354_P100-1998 macos-7_3-10.2 macos-6_2-10.4 macos-29-10.2 macos-35-10.2 '
    # What its CJK decoders build their tables from (WebCore's EncodingTables.cpp), 0.6 MB: EUC-JP,
    # Big-5 and windows-949, the last two with the IBM tables they extend, and gb18030.
    'euc-jp-2007 windows-950-2000 ibm-1373_P100-2002 windows-949-2000 ibm-1363_P11B-1998 gb18030-2022').split())


def trim(host, work):
    """Write the trimmed data as an assembly file into the folder work."""
    data = next((host/'data/out/tmp').glob('icudt*l.dat'))
    shutil.rmtree(work, ignore_errors=True)
    (work/'bundles').mkdir(parents=True)

    def tool(name, *arguments):
        return subprocess.run([host/f'bin/{name}', *arguments], cwd=work, check=True, capture_output=True,
                              text=True).stdout

    items = tool('icupkg', '-l', data).split()
    missing = sorted(CONVERTERS - {item.removesuffix('.cnv') for item in items})
    if missing:
        raise RuntimeError(f"ICU's data has no converter {', '.join(missing)}")
    indexes = [f'{tree}res_index.res' for tree in LOCALE_TREES]

    def dropped(item):
        tree, name = item[:item.rfind('/') + 1], item[item.rfind('/') + 1:]
        return (tree in DROPPED_TREES or item in DROPPED or
                name.endswith('.cnv') and name[:-4] not in CONVERTERS or
                tree in LOCALE_TREES and item not in indexes and name[:-4] not in LOCALES and
                re.fullmatch(r'(?:[a-z]{2,3}(?:_[A-Za-z0-9]*)*|root)\.res', name))

    (work/'removed.lst').write_text(''.join(f'{item}\n' for item in items if dropped(item)))
    # The bundles naming what goes are rewritten from derb's dumps: each index
    # keeps only the locales left, with the nofallback flag the dump loses
    # (without it ICU would look for a parent), and the break rules' root
    # forgets the dropped dictionaries and rules.
    rewritten = [*indexes, 'brkitr/root.res']
    (work/'rewritten.lst').write_text(''.join(f'{item}\n' for item in rewritten))
    tool('icupkg', '-x', 'rewritten.lst', '-d', 'bundles', data)
    for item in rewritten:
        path = work/'bundles'/item
        text = path.with_suffix('.txt')
        tool('derb', '-s', path.parent, '-d', path.parent, path.name)
        lines = text.read_text().replace('res_index{', 'res_index:table(nofallback){', 1).splitlines()
        if path.stem == 'res_index':
            def keep(line):
                locale = re.fullmatch(r'\s+([A-Za-z0-9_]+) \{ "" \}', line)
                return not locale or locale[1] in LOCALES
        else:
            def keep(line):
                return not any(name.removeprefix('brkitr/') in line for name in DROPPED)
        text.write_text(''.join(f'{line}\n' for line in lines if keep(line)))
        tool('genrb', '-s', path.parent, '-d', path.parent, text.name)
    # One pass: the rewritten bundles replace their originals, whose
    # dependents would otherwise be orphaned between removal and adding.
    tool('icupkg', '-r', 'removed.lst', '-a', 'rewritten.lst', '-s', 'bundles', data, data.name)
    tool('genccode', '-a', 'gcc', '-e', data.stem[:-1], '-d', work, data.name)
    print(f"ICU's data, trimmed: {(work/data.name).stat().st_size} bytes", flush=True)


def host_tools(source):
    """Build ICU for this computer, whose tools make every architecture's data; returns its folder and
    the trimmed data."""
    host, work = SHARED/'build/icu', SHARED/'build/icu-data'
    with locked(SHARED/'icu.lock'):
        configure(host, [source/'configure', *OPTIONS], 'icu-host-configure')
        run(['make', f'-j{JOBS}'], 'icu-host', host)
        stamp, signature = work/'.sos2-trimmed', digest(sources.ENGINE/'icu.py')
        if not stamp.is_file() or stamp.read_text() != signature:
            trim(host, work)
            stamp.write_text(signature)
    return host, next(work.glob('*_dat.S'))


def build():
    source, build = sources.tree('icu')/'source', sources.build('icu')
    host, data = host_tools(source)
    # ICU's C++ instantiates libstdc++'s inline code (std::call_once), which
    # follows libstdc++'s configuration; its makefiles do not track those headers.
    variables = sdk.configure_variables(True) | dict(
        CFLAGS=shlex.join([*sdk.flags(), '-DU_HAVE_MMAP=0']),
        CXXFLAGS=shlex.join([*sdk.flags(True), '-DU_HAVE_MMAP=0']), icu_cv_host_frag='mh-sos2')
    configure(build, [source/'configure', f'--build={sdk.host_triple()}', f'--host={TRIPLE}', f'--prefix={SYSROOT}',
                      f'--with-cross-build={host}', '--with-data-packaging=static', '--disable-tools', *OPTIONS],
              'icu-configure', digest(sdk.ABI), digest(sdk.FEATURES),
              digest(SYSROOT/f'include/c++/{TRIPLE}/bits/c++config.h'), **variables)
    run(['make', f'-j{JOBS}'], 'icu', build, **variables)
    install(['make', 'install'], 'icu-install', build, **variables)
    # The whole data's library was installed; this one keeps its time.
    trimmed = build/'trimmed/libicudata.a'
    static_library(trimmed, compile_files([data], trimmed.parent, *CPU))
    shutil.copy2(trimmed, LIB)
