"""web-platform-tests in SOS2's browser (docs/wpt.md).

  python3 -m tests.wpt.run fetch    the pinned checkout (by its commit) and its manifests
  python3 -m tests.wpt.run run [--arch x64] [--paths PATH ...] [--update] [--resume]
  python3 -m tests.wpt.run report [--arch x64] [--update]

A run serves the checkout with WPT's own server on the host and starts SOS2 in
QEMU with sos2.open= at the runner's first page, which goes on to the run's
first test, and sos2.test-host= sending every .test name to the host (10.0.2.2
on QEMU's user network). Each test's harness posts its results to the server
and takes the page back to that first page, which drops the test's history
and moves on to the next test (tests/wpt/testharnessreport.js, home.html,
next.py, result.py, back.py); a test that stalls, or a QEMU that exits, is
recorded and SOS2 starts again where the run stands. The report:
wptreport JSON in build/wpt/results/, a summary by area and by web feature,
and the changes against tests/wpt/expected-ARCH.txt, which --update rewrites
with the tables in docs/wpt.md."""
import argparse
import collections
import datetime
import fcntl
import gzip
import itertools
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import time
import urllib.parse
import urllib.request

from engine import bundle
from tests.wpt import wpt_state
from tools import qemu
from tools.host import ROOT, download

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / 'lock.json').read_text())
WPT = ROOT / 'build/wpt'
SOURCE = WPT / 'src'
DOCS = ROOT / 'docs/wpt.md'
# Shard k's ports: http PORT + 10 k and the next, https PORT_TLS + 10 k and
# the next. Tests' pages are on the first of each; the second http port's
# origin is the runner's first page's alone (home.html).
PORT, PORT_TLS = 8000, 8443

# What a run covers by default: the platform SOS2's pages use, about 18,500
# tests. --paths all runs every test the exclusions leave, about 35,500.
DEFAULT_PATHS = (
    'dom', 'domparsing', 'shadow-dom', 'custom-elements', 'selection',
    'html/dom', 'html/semantics', 'html/syntax', 'html/webappapis',
    'html/cross-origin-opener-policy', 'html/cross-origin-embedder-policy',
    'url', 'encoding', 'fetch/api', 'fetch/cross-origin-resource-policy', 'xhr', 'streams',
    'FileAPI', 'compression', 'webstorage',
    'eventsource', 'websockets', 'IndexedDB', 'beacon', 'clear-site-data',
    'css/cssom', 'css/selectors', 'css/css-values', 'css/css-variables', 'css/css-cascade',
    'css/css-color', 'css/css-fonts', 'css/css-flexbox', 'css/css-grid', 'css/css-transforms',
    'css/css-animations', 'css/css-transitions', 'css/css-scrollbars', 'web-animations', 'svg',
    'mathml',
    'workers', 'webmessaging', 'hr-time', 'intersection-observer', 'resize-observer', 'uievents',
    'navigation-api', 'trusted-types', 'permissions', 'media-capabilities', 'visual-viewport',
    'screen-wake-lock', 'fullscreen', 'loading',
    'html/browsers/history', 'html/browsers/browsing-the-web', 'html/browsers/the-window-object',
    'html/browsers/windows', 'html/canvas/offscreen', 'secure-contexts', 'WebCryptoAPI',
    'webaudio', 'webcodecs', 'mediasession', 'notifications', 'storage', 'fs',
    'service-workers',
    'screen-orientation', 'clipboard-apis', 'wasm/jsapi', 'wasm/webapi',
)

# Not run: tests over HTTP/2, by the flag WPT reads from a test's file name
# and query; tests that drive input through WebDriver (testdriver.js); tests
# for JavaScript shells, and behind a proxy script (PAC), which no page is;
# and the legacy multi-byte encoding tables, each a long test of one
# character set.
EXCLUDED_PATHS = ('/encoding/legacy-mb-',)
EXCLUDED_FLAGS = {'h2'}

# Harness timeouts are stretched by this for each machine: KVM runs x64 near
# the host's speed (WPT's own multiplier, 1), QEMU's emulator the ARM systems
# far slower. Not x86: its bzImage carries its own command line, so the
# runner cannot pass sos2.open (docs/x86.md).
MULTIPLIER = {'x64': 1, 'arm64': 5, 'arm32': 5}
GRACE = 30      # seconds past a test's harness timeout before the watchdog acts
BOOT = {'x64': 120, 'arm64': 300, 'arm32': 300}  # to the first test
BOOT_FAILURES = 3


def fetch(_):
    """The pinned commit, checked out by git (its hash is the pin), and the
    release's two manifests, by SHA-256."""
    commit = LOCK['commit']
    git = ('git', '-C', SOURCE)
    SOURCE.mkdir(parents=True, exist_ok=True)
    subprocess.run((*git, 'init', '-q'), check=True)
    if subprocess.run((*git, 'rev-parse', 'HEAD'), capture_output=True, text=True).stdout.strip() != commit:
        print(f'Fetching web-platform-tests {commit[:12]} ({LOCK["release"]}), about 130 MB')
        subprocess.run((*git, 'fetch', '-q', '--depth', '1', LOCK['repository'], commit), check=True)
        subprocess.run((*git, '-c', 'core.symlinks=true', 'checkout', '-qf', '--detach', commit), check=True)
    for item in LOCK['manifests']:
        download(item['url'], WPT / item['name'], item['sha256'])
    print(f'web-platform-tests {commit[:12]}: {SOURCE}')


def manifest(name):
    path = WPT / name
    if not path.is_file():
        raise SystemExit(f'{path} is missing; run make wpt-fetch')
    with gzip.open(path, 'rt') as f:
        return json.load(f)


def testharness_tests():
    """Every testharness test variant: its URL, its manifest extras (a long
    timeout, testdriver, jsshell, pac, ...) and its source in the checkout."""
    tests = []

    def walk(node, prefix):
        for key, value in node.items():
            if isinstance(value, list):
                for variant in value[1:]:
                    extras = variant[1] if len(variant) > 1 else {}
                    source = prefix + key
                    tests.append(('/' + variant[0] if variant[0] else source, extras, source))
            else:
                walk(value, prefix + key + '/')

    walk(manifest('MANIFEST.json.gz')['items']['testharness'], '/')
    return tests


def flags(url):
    """A test's flags, as WPT reads them: the parts of its file name between
    the first and the last dot, and its query's wpt_flags."""
    path, _, query = url.partition('?')
    return (set(path.rsplit('/', 1)[1].split('.')[1:-1]) |
            set(urllib.parse.parse_qs(query).get('wpt_flags', ())))


def within_paths(url, paths, source=None):
    path = url.partition('?')[0].strip('/')
    return ((source and source[1:] in paths) or
            any(path == prefix or path.startswith(prefix + '/') for prefix in paths))


def select(paths):
    """The queue: the tests under paths (directories or files; 'all': all)
    that the exclusions leave, in path order. One flagged www runs on WPT's
    www subdomain, as WPT's own runner opens it."""
    wanted = None if paths == ['all'] else [p.strip('/') for p in paths]
    queue = []
    for url, extras, source in sorted(testharness_tests(), key=lambda test: test[0]):
        path = url.split('?')[0]
        # A single .any.js file can generate several .html test URLs.
        if wanted is not None and not within_paths(url, wanted, source):
            continue
        marks = flags(url)
        if (extras.get('testdriver') or extras.get('jsshell') or extras.get('pac') or
                path.startswith(EXCLUDED_PATHS) or marks & EXCLUDED_FLAGS):
            continue
        test = {'test': url, 'timeout': 60 if extras.get('timeout') == 'long' else 10}
        for mark in ('www', 'https'):
            if mark in marks:
                test[mark] = True
        # As WPT's manifest has it (tools/manifest/item.py), a test that runs
        # in a service worker is served over TLS.
        if marks & {'serviceworker', 'serviceworker-module'}:
            test['https'] = True
        queue.append(test)
    return queue


def run_directory(arch):
    return WPT / f'run-{arch}'


def shards(arch):
    """A run's shards: each one SOS2 with its own server, ports and part of
    the queue, in its own directory."""
    return sorted(run_directory(arch).glob('shard-*'), key=lambda d: int(d.name.split('-')[1]))


class Shard:
    """One SOS2 in QEMU and its test server: a part of the run's queue, on
    its own ports (see PORT)."""

    def __init__(self, directory, index, arch, engine):
        self.directory, self.arch, self.engine = directory, arch, engine
        # WPT's automatic port selection releases each socket before its
        # server starts. Parallel shards can then choose the same port.
        # Keep the last digit distinct for all ten listeners across shards.
        http = PORT + 10 * index
        https = PORT_TLS + 10 * index
        self.ports = {'http': [http, http + 1], 'ws': [http + 2],
                      'https': [https, https + 1], 'wss': [https + 2],
                      'http-local': [http + 6], 'http-public': [http + 7],
                      'https-local': [https + 5], 'https-public': [https + 6]}
        self.server = self.qemu = None
        self.boots = self.failures = 0
        self.booted = 0.0
        self.done = False

    def origin(self, scheme='http'):
        return f'{scheme}://web-platform.test:{self.ports[scheme][0]}'

    def home(self):
        """The runner's first page (home.html), on an origin no test's page
        has, so that the navigation API does not list its entry."""
        return f'http://web-platform.test:{self.ports["http"][1]}/sos2/home.html'

    def check_ports(self):
        """A left-over WPT server may still be serving the previous queue."""
        for port in itertools.chain.from_iterable(self.ports.values()):
            with socket.socket() as probe:
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                try:
                    probe.bind(('127.0.0.1', port))
                except OSError as error:
                    raise SystemExit(f'port {port}: {error.strerror}. Are servers left of another run of '
                                     'the tests?') from None

    def start_server(self):
        """WPT's own server with the system's Python, serving SOS2's harness
        hook and /sos2/ handlers on the host loopback that QEMU reaches."""
        run = self.directory
        hook = (HERE / 'testharnessreport.js').read_text()
        for name, value in (('MULTIPLIER', str(MULTIPLIER[self.arch])),
                            ('PLAIN_ORIGIN', self.origin()), ('SECURE_ORIGIN', self.origin('https'))):
            hook = hook.replace(name, value)
        (run / 'testharnessreport.js').write_text(hook)
        # As WPT's own hook is served: in UTF-8 whatever the test page's
        # encoding, which a UTF-16 or legacy page would otherwise lend it.
        (run / 'testharnessreport.js.headers').write_text(
            (SOURCE / 'resources/testharnessreport.js.headers').read_text())
        config = {
            'server_host': '127.0.0.1',
            'check_subdomains': False,
            'logging': {'level': 'warning'},
            'ports': self.ports,
            'aliases': [{'url-path': '/sos2/', 'local-dir': str(HERE)},
                        {'url-path': '/resources/testharnessreport.js', 'local-dir': str(run)}],
        }
        (run / 'config.json').write_text(json.dumps(config, indent=2))
        arguments = ['--config', str(run / 'config.json'), '--no-h2']
        # The handlers import wpt_state.
        script = (f'import sys; sys.path[:0] = ["tools", {str(HERE)!r}]; import localpaths; '
                  'from serve import serve; '
                  f'serve.run(**vars(serve.get_parser().parse_args({arguments!r})))')
        with open(run / 'server.log', 'w') as log:
            self.server = subprocess.Popen([sys.executable, '-c', script], cwd=SOURCE, stdout=log,
                                           stderr=subprocess.STDOUT, start_new_session=True,
                                           env=dict(os.environ, SOS2_WPT_RUN=str(run)))

    def wait_server(self):
        """Until the server answers."""
        run = self.directory
        for _ in range(300):
            if self.server.poll() is not None:
                raise SystemExit(f'a test server stopped; see {run / "server.log"}')
            try:
                port = self.ports['http'][0]
                request = urllib.request.Request(f'http://127.0.0.1:{port}/sos2/done.html',
                                                 headers={'Host': f'web-platform.test:{port}'})
                with urllib.request.urlopen(request, timeout=2):
                    return
            except OSError:
                time.sleep(0.2)
        raise SystemExit(f'a test server did not answer; see {run / "server.log"}')

    def start_sos2(self):
        command = qemu.command(
            self.arch, self.engine, display='none',
            # Tests take a CSS pixel for a device pixel, as browsers run WPT: at the
            # default native scale the screen's rows over the desktop's are rarely whole.
            scale='1',
            # Pages are a test runner's (programs/browser/settings.h): scripts open
            # windows without a tap, and a test's popups close with its page.
            jsc='testRunner=true',
            boot=[f'sos2.open={self.home()}?start', 'sos2.test-host=10.0.2.2'])
        with open(self.directory / f'qemu-{self.boots}.log', 'w') as log:
            self.qemu = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                         start_new_session=True)
        self.boots += 1
        self.booted = time.time()

    def check(self, now):
        """The shard's state once more: whether it has finished, and SOS2
        started again when a test stalled, SOS2 stopped, or no test came
        after a boot or a result."""
        if self.server.poll() is not None:
            raise SystemExit(f'a test server stopped; see {self.directory / "server.log"}')
        with wpt_state.locked(self.directory) as state:
            test = state.inflight
            if state.next >= state.total and not test:
                self.done = True
                stop(self.qemu)
                return
            # Whether SOS2 has reached a test since it started, then how long it may stay at what it is
            # at: a test, on its way to the next one, or starting.
            reached = state.changed >= self.booted
            if test:
                since, limit = test['since'], test['timeout'] * MULTIPLIER[self.arch] + GRACE
            elif reached:
                since, limit = state.changed, 2 * GRACE
            else:
                since, limit = self.booted, BOOT[self.arch]
            stopped = self.qemu.poll() is not None
            if not stopped and now - since <= limit:
                return
            if test and stopped:
                state.record('CRASH', 'SOS2 stopped')
            elif test:
                state.record('TIMEOUT', 'no results from the page; SOS2 restarted')
            decided = time.time()
        stop(self.qemu)
        # A test the page moved on to while SOS2 was being stopped never ran:
        # back in the queue, rather than taken for a crash when SOS2 comes back.
        with wpt_state.locked(self.directory) as state:
            if state.inflight and state.inflight['since'] >= decided:
                state.requeue()
        self.failures = 0 if reached else self.failures + 1
        if self.failures == BOOT_FAILURES:
            raise SystemExit(f'SOS2 reached no test in {BOOT_FAILURES} starts; see {self.directory}/qemu-*.log')
        self.start_sos2()

    def progress(self):
        with wpt_state.locked(self.directory) as state:
            return state.next - (1 if state.inflight else 0), state.total


def stop(process):
    if process and process.poll() is None:
        try:
            os.killpg(process.pid, 15)
            process.wait(10)
        except (OSError, subprocess.TimeoutExpired):
            try:
                os.killpg(process.pid, 9)
            except OSError:
                pass
            process.wait()


def test_engine(engine, arch):
    """The engine's bundle with WPT's test CA among its roots, for the tests
    over TLS: nothing a page or setting adds is trusted, so the run's copy
    carries it."""
    bundle.check(engine)
    files = bundle.files(engine.read_bytes())
    files[b'/certs/roots.der'] += ssl.PEM_cert_to_DER_cert((SOURCE / 'tools/certs/cacert.pem').read_text())
    output = WPT / f'engine-{arch}.bundle'
    output.write_bytes(bundle.pack(files))
    return output


def run(args):
    arch = args.arch
    if args.update and args.paths:
        raise SystemExit('cannot update the baseline from a partial path selection; run without --paths')
    if not (SOURCE / '.git').is_dir():
        raise SystemExit(f'{SOURCE} is missing; run make wpt-fetch')
    # Held until the run ends: all architectures use the same server ports.
    lock = (WPT / 'runner.lock').open('a')
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit('another WPT run is active') from None
    directory = run_directory(arch)
    parts = shards(arch) if args.resume else []
    resuming = bool(parts)
    if resuming and args.paths and args.paths != saved_paths(arch):
        raise SystemExit('the last run used different paths; resume without --paths or start a new run')
    engine = test_engine(args.engine or ROOT / f'build/engine/{arch}/system.bundle', arch)
    if not resuming:
        paths = args.paths or list(DEFAULT_PATHS)
        queue = select(paths)
        if not queue:
            raise SystemExit('no tests selected')
        jobs = max(1, min(args.jobs, len(queue)))
        parts = [directory / f'shard-{k}' for k in range(jobs)]
    runners = [Shard(part, k, arch, engine) for k, part in enumerate(parts)]
    for shard in runners:
        shard.check_ports()
    if resuming:
        for part in parts:
            with wpt_state.locked(part) as state:
                state.requeue()
        print(f'Resuming the last run on {arch} in {len(parts)} shards')
    else:
        shutil.rmtree(directory, ignore_errors=True)
        for k, part in enumerate(parts):
            # Interleaved, so that slow areas spread over every shard.
            wpt_state.start(part, queue[k::jobs])
        (directory / 'paths.json').write_text(json.dumps(paths))
        print(f'{len(queue)} tests on {arch}, {jobs} at a time')
    started = time.time()
    last_report = 0

    def stopped(number, _):
        raise SystemExit(f'stopped by {signal.Signals(number).name}')

    # Stopped or hung up, the run still stops its QEMUs and servers (each in a
    # session of its own, out of the terminal's reach).
    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, stopped)
    try:
        for shard in runners:
            shard.start_server()
        for shard in runners:
            shard.wait_server()
            shard.start_sos2()
        while not all(shard.done for shard in runners):
            time.sleep(1)
            now = time.time()
            for shard in runners:
                if not shard.done:
                    shard.check(now)
            if now - last_report >= 60:
                last_report = now
                progress = [shard.progress() for shard in runners]
                print(f'  {sum(p[0] for p in progress)}/{sum(p[1] for p in progress)} tests, '
                      f'{(now - started) / 60:.0f} min', flush=True)
    finally:
        for number in (signal.SIGTERM, signal.SIGHUP):
            signal.signal(number, signal.SIG_IGN)
        for shard in runners:
            stop(shard.qemu)
            stop(shard.server)
    print(f'Run finished in {(time.time() - started) / 60:.1f} min, '
          f'{sum(shard.boots for shard in runners)} starts of SOS2')
    report(args)


# ---- the report ----

def tally(results):
    """These results added up: the tests, those whose harness was OK, and
    their subtests, those that pass and all."""
    results = list(results)
    subtests = [subtest['status'] for result in results for subtest in result['subtests']]
    return (len(results), sum(result['status'] == 'OK' for result in results),
            subtests.count('PASS'), len(subtests))


def percent(passed, total):
    return f'{100 * passed / total:.1f}%' if total else '-'


def by_area(results, areas, sources):
    """The tally of each area that ran; a test outside them all counts for
    its first directory."""
    groups = {area: [] for area in areas}
    for test, result in results.items():
        source = sources.get(test, test)
        area = max((area for area in areas if within_paths(source, [area])), key=len,
                   default=source.split('?')[0].split('/')[1])
        groups.setdefault(area, []).append(result)
    return [(area, *tally(group)) for area, group in groups.items() if group]


def by_feature(results):
    """The tally of each web feature that ran, those with the most tests first."""
    features = manifest('WEB_FEATURES_MANIFEST.json.gz')['data']
    rows = [(feature, *tally(results[test] for test in tests if test in results))
            for feature, tests in features.items()]
    return sorted((row for row in rows if row[1]), key=lambda row: (-row[1], row[0]))


def changes(previous, current):
    """The baseline's lines that differ: tests whose status or passing
    subtests changed, and tests that came or went."""
    before, after = ({line.rsplit(' ', 2)[0]: line for line in lines} for lines in (previous, current))
    return [(before.get(test, f'{test} (not run)'), after.get(test, f'{test} (not run)'))
            for test in sorted({*before, *after}) if before.get(test) != after.get(test)]


def saved_paths(arch):
    selection = run_directory(arch) / 'paths.json'
    return json.loads(selection.read_text()) if selection.is_file() else list(DEFAULT_PATHS)


def report(args):
    arch, parts = args.arch, shards(args.arch)
    if not parts:
        raise SystemExit(f'no run on {arch} yet; run make wpt')
    results, states = {}, []
    for part in parts:
        with wpt_state.locked(part) as state:
            results.update(wpt_state.results(part))
            states.append(state)
    queued = sum(state.total for state in states)
    # 'report --paths' narrows the last run, whose files stay as they are;
    # 'run --paths' chose the queue, and its report is whole.
    whole = args.command == 'run' or not args.paths or args.paths == ['all']
    paths = saved_paths(arch) if whole else args.paths
    areas = [path.strip('/') for path in paths if path != 'all']
    # Generated variants under a JavaScript file that was selected, those too
    # that have yet to report in an interrupted run.
    scripts = {'/' + area for area in areas if area.endswith('.js')}
    sources = {url: source for url, _, source in testharness_tests() if source in scripts} if scripts else {}

    def chosen(test):
        return not areas or within_paths(test, areas, sources.get(test))

    shown = results if whole else {test: result for test, result in results.items() if chosen(test)}
    # When the run ended, whenever the report is made.
    ended = max(state.changed for state in states)
    stamp = datetime.datetime.fromtimestamp(ended, datetime.timezone.utc)
    files = WPT / 'results' / f'{arch}-{stamp:%Y%m%d-%H%M%S-%f}'
    if whole:
        files.parent.mkdir(parents=True, exist_ok=True)
        webkit = json.loads((ROOT / 'engine/sources.json').read_text())['webkit']['version']
        files.with_suffix('.json').write_text(json.dumps({
            'run_info': {'product': 'sos2', 'browser_version': f'WPE WebKit {webkit}', 'os': 'sos2',
                         'processor': arch, 'revision': LOCK['commit']},
            'time_start': int(min(state.started for state in states) * 1000),
            'time_end': int(ended * 1000),
            'results': [{'test': test, **result, 'duration': round(result['duration'] * 1000)}
                        for test, result in sorted(results.items())],
        }))
    tests, _, passed, total = tally(shown.values())
    statuses = ', '.join(f'{count} {status}' for status, count in
                         collections.Counter(result['status'] for result in shown.values()).most_common())
    print(f'{tests} of {queued} tests reported ({LOCK["commit"][:12]}, {arch}): {statuses}; '
          f'{passed}/{total} subtests pass ({percent(passed, total)})')
    rows = by_area(shown, areas, sources)
    width = max((len(row[0]) for row in rows), default=0)
    for area, count, ok, p, t in rows:
        print(f'  {area:{width}}  {count:5d} tests  {ok:5d} OK  {p:6d}/{t:<6d} {percent(p, t):>6}')
    expected = HERE / f'expected-{arch}.txt'
    current = []
    for test in sorted(shown):
        _, _, p, t = tally([shown[test]])
        current.append(f'{test} {shown[test]["status"]} {p}/{t}')
    if expected.is_file():
        differ = changes([line for line in expected.read_text().splitlines()
                          if chosen(line.rsplit(' ', 2)[0])], current)
        listed = files.with_name(f'{files.name}-changes.txt')
        if whole:
            listed.write_text(''.join(f'- {old}\n+ {new}\n' for old, new in differ))
        print(f'{len(differ)} tests changed against {expected.relative_to(ROOT)}'
              + (f': {listed}' if differ and whole else ''))
        for old, new in differ[:20]:
            print(f'  - {old}\n  + {new}')
    if whole:
        print(f'Results: {files.with_suffix(".json")}')
    if args.update:
        if len(results) != queued or any(state.next != state.total or state.inflight for state in states):
            raise SystemExit('cannot update the baseline from an unfinished run; resume it first')
        if args.paths or paths != list(DEFAULT_PATHS):
            raise SystemExit('cannot update the baseline from a partial path selection; run without --paths')
        update_docs(f'{stamp:%Y-%m-%d}, {arch}, WPT {LOCK["commit"][:12]} ({LOCK["release"]}): {tests} tests, '
                    f'{statuses}; {passed} of {total} subtests pass ({percent(passed, total)}).',
                    rows, by_feature(results)[:40])
        expected.write_text('\n'.join(current) + '\n')
        print(f'Updated {expected.relative_to(ROOT)} and {DOCS.relative_to(ROOT)}')


BEGIN, END = '<!-- wpt-results: begin (tests/wpt/run.py run --update) -->', '<!-- wpt-results: end -->'


def update_docs(summary, areas, features):
    text = DOCS.read_text()
    if BEGIN not in text or END not in text:
        raise SystemExit(f'{DOCS} lacks the results markers')
    lines = [BEGIN, '', summary, '',
             '| Area | Tests | Harness OK | Subtests passing |', '| --- | ---: | ---: | ---: |',
             *(f'| {area} | {tests} | {ok} | {p} / {t} ({percent(p, t)}) |' for area, tests, ok, p, t in areas),
             '', 'The web features with the most tests run '
             '([web-features](https://github.com/web-platform-dx/web-features) IDs):', '',
             '| Feature | Tests | Subtests passing |', '| --- | ---: | ---: |',
             *(f'| {feature} | {tests} | {p} / {t} ({percent(p, t)}) |' for feature, tests, _, p, t in features),
             '', END]
    head, rest = text.split(BEGIN, 1)
    DOCS.write_text(head + '\n'.join(lines) + rest.split(END, 1)[1])


def main():
    parser = argparse.ArgumentParser(prog='python3 -m tests.wpt.run', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('fetch').set_defaults(function=fetch)
    for name, function in (('run', run), ('report', report)):
        command = commands.add_parser(name)
        command.add_argument('--arch', choices=tuple(MULTIPLIER), default='x64')
        command.add_argument('--paths', nargs='+', metavar='PATH',
                             help='directories or files under the checkout, or all (default: the '
                                  'set docs/wpt.md lists)')
        command.add_argument('--update', action='store_true',
                             help='rewrite tests/wpt/expected-ARCH.txt and the tables in '
                                  'docs/wpt.md')
        if name == 'run':
            command.add_argument('--engine', type=Path,
                                 help="the engine's bundle (default: make engine's for --arch)")
            command.add_argument('--jobs', type=int, default=4,
                                 help='SOS2s running at once, each in QEMU with 4 CPUs (default 4)')
            command.add_argument('--resume', action='store_true',
                                 help='go on with the last run on --arch')
        command.set_defaults(function=function)
    args = parser.parse_args()
    try:
        args.function(args)
    except RuntimeError as error:
        raise SystemExit(str(error)) from None


if __name__ == '__main__':
    main()
