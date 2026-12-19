#!/usr/bin/env python3
"""web-platform-tests in SOS2's browser (docs/wpt.md).

  tools/wpt.py fetch    the pinned checkout (by its commit) and its manifests
  tools/wpt.py run [--arch x64] [--paths PATH ...] [--update] [--resume]
  tools/wpt.py report [--arch x64] [--update]

A run serves the checkout with WPT's own server on the host and starts SOS2 in
QEMU with sos2.open= at the runner's first page, which goes on to the run's
first test, and sos2.test-host= sending every .test name to the host (10.0.2.2
on QEMU's user network). Each test's harness posts its results to the server
and takes the page back to that first page, which drops the test's history
and moves on to the next test (tools/wpt/testharnessreport.js, home.html,
next.py, result.py, back.py); a test that stalls, or a QEMU that exits, is
recorded and SOS2 starts again where the run stands. The report:
wptreport JSON in build/wpt/results/, a summary by area and by web feature,
and the changes against tools/wpt/expected-ARCH.txt, which --update rewrites
with the tables in docs/wpt.md."""
import argparse
import collections
import datetime
import errno
import fcntl
import gzip
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tools/wpt'))
from native_sources import download  # noqa: E402
import wpt_state  # noqa: E402

LOCK = json.loads((ROOT / 'tools/browser/wpt.lock.json').read_text())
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
    'screen-orientation', 'clipboard-apis', 'wasm/jsapi', 'wasm/webapi', 'gamepad',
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
    if not (SOURCE / '.git').is_dir() or git('rev-parse', 'HEAD', cwd=SOURCE) != commit:
        staging = WPT / 'src.partial'
        shutil.rmtree(staging, ignore_errors=True)
        staging.mkdir(parents=True)
        git('init', '-q', cwd=staging)
        git('config', 'core.symlinks', 'true', cwd=staging)
        print(f'Fetching web-platform-tests {commit[:12]} ({LOCK["release"]}), about 130 MB')
        git('fetch', '-q', '--depth', '1', LOCK['repository'], commit, cwd=staging)
        git('-c', 'advice.detachedHead=false', 'checkout', '-q', '--detach', 'FETCH_HEAD',
            cwd=staging)
        if git('rev-parse', 'HEAD', cwd=staging) != commit:
            raise SystemExit('the fetched checkout is not the pinned commit')
        shutil.rmtree(SOURCE, ignore_errors=True)
        staging.rename(SOURCE)
    for item in LOCK['manifests']:
        download(item['url'], WPT / item['name'], item['sha256'])
    print(f'web-platform-tests {commit[:12]}: {SOURCE}')


def git(*args, cwd):
    return subprocess.run(('git',) + args, cwd=cwd, check=True, capture_output=True,
                          text=True).stdout.strip()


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
        # As WPT's config gives them.
        self.ports = {'http': [PORT + 10 * index, PORT + 10 * index + 1],
                      'https': [PORT_TLS + 10 * index, PORT_TLS + 10 * index + 1]}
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
        for port in self.ports['http'] + self.ports['https']:
            with socket.socket() as probe:
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                try:
                    probe.bind(('127.0.0.1', port))
                except OSError as error:
                    if error.errno != errno.EADDRINUSE:
                        raise SystemExit(f'cannot bind 127.0.0.1:{port}: {error.strerror}') from None
                    raise SystemExit(f'port {port} is in use: another run of the tests, or '
                                     'servers one left?') from None

    def start_server(self):
        """WPT's own server with the system's Python, serving SOS2's harness
        hook and /sos2/ handlers on the host loopback that QEMU reaches."""
        run = self.directory
        hook = (ROOT / 'tools/wpt/testharnessreport.js').read_text()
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
            'aliases': [{'url-path': '/sos2/', 'local-dir': str(ROOT / 'tools/wpt')},
                        {'url-path': '/resources/testharnessreport.js', 'local-dir': str(run)}],
        }
        (run / 'config.json').write_text(json.dumps(config, indent=2))
        arguments = ['--config', str(run / 'config.json'), '--no-h2']
        script = ('import sys; sys.path.insert(0, "tools"); import localpaths; '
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
        import run_qemu
        command = run_qemu.command(
            display='none', bundle=self.engine, ram_only=True, arch=self.arch, audio='none',
            # Tests take a CSS pixel for a device pixel, as browsers run WPT: at the
            # default native scale the screen's rows over the desktop's are rarely whole.
            # Pages are a test runner's (programs/browser/web_main.cpp): scripts open
            # windows without a tap, and a test's popups close with its page.
            boot=[f'sos2.open={self.home()}?start', 'sos2.test-host=10.0.2.2', 'sos2.scale=1',
                  'sos2.jsc=testRunner=true'])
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
        with wpt_state.locked(str(self.directory)) as state:
            if state.next >= state.total and not state.inflight:
                self.done = True
                stop(self.qemu)
                return
            inflight = state.inflight
            if self.qemu.poll() is not None:
                if inflight:
                    state.record('CRASH', 'SOS2 stopped')
                # QEMU that stops before SOS2 reached a test (it could not
                # start, or SOS2 never booted) is a failed start.
                reason = 'restart' if inflight or state.changed >= self.booted else 'boot'
            elif inflight and (now - inflight['since'] >
                               inflight['timeout'] * MULTIPLIER[self.arch] + GRACE):
                state.record('TIMEOUT', 'no results from the page; SOS2 restarted')
                reason = 'restart'
            elif (not inflight and state.changed < self.booted and
                  now - self.booted > BOOT[self.arch]):
                reason = 'boot'
            elif not inflight and state.changed >= self.booted and now - state.changed > 2 * GRACE:
                reason = 'restart'
            else:
                return
            decided = time.time()
        stop(self.qemu)
        # A test the page moved on to while SOS2 was being stopped never ran:
        # back in the queue, rather than taken for a crash when SOS2 comes back.
        with wpt_state.locked(str(self.directory)) as state:
            if state.inflight and state.inflight['since'] >= decided:
                state.requeue()
        if reason == 'boot':
            self.failures += 1
            if self.failures == BOOT_FAILURES:
                raise SystemExit(f'SOS2 reached no test in {BOOT_FAILURES} starts; see '
                                 f'{self.directory}/qemu-*.log')
        else:
            self.failures = 0
        self.start_sos2()

    def progress(self):
        with wpt_state.locked(str(self.directory)) as state:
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


def engine_for(name, given):
    # arch.py, and so project.py, read the architecture when first imported.
    os.environ['SOS2_ARCH'] = name
    import arch
    engine = Path(given) if given else ROOT / f'build/native-webkit{arch.SUFFIX}/native-web.bundle'
    if not engine.is_file():
        raise SystemExit(f'{engine} is missing; run make engine ARCH={name}')
    import project
    stale = project.check_engine(engine)
    if stale:
        raise SystemExit(stale)
    return engine


def run(args):
    # All architectures use the same server ports. Hold the lock outside the
    # per-run directory, which a new run replaces before starting its servers.
    WPT.mkdir(parents=True, exist_ok=True)
    with (WPT / 'runner.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit('another WPT run is active') from None
        run_shards(args)


def test_engine(engine, arch):
    """The engine's bundle with WPT's test CA among its roots, for the tests
    over TLS: nothing a page or setting adds is trusted
    (tools/build_native_webkit.py), so the run's copy carries it."""
    from runtime_bundle import bundle, bundle_files
    files = bundle_files(Path(engine).read_bytes())
    root = ssl.PEM_cert_to_DER_cert((SOURCE / 'tools/certs/cacert.pem').read_text())
    if root[:2] != b'\x30\x82':
        raise SystemExit("WPT's test CA is not in the roots' encoding")
    files[b'/certs/roots.der'] += root
    output = WPT / f'engine-{arch}.bundle'
    bundle(output, {name.decode(): data for name, data in files.items()})
    return output


def run_shards(args):
    arch = args.arch
    if not (SOURCE / '.git').is_dir():
        raise SystemExit(f'{SOURCE} is missing; run make wpt-fetch')
    engine = test_engine(engine_for(arch, args.engine), arch)
    directory = run_directory(arch)
    parts = shards(arch) if args.resume else []
    resuming = bool(parts)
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
            with wpt_state.locked(str(part)) as state:
                state.requeue()
        print(f'Resuming the last run on {arch} in {len(parts)} shards')
    else:
        with tempfile.TemporaryDirectory(prefix='.' + directory.name + '-', dir=WPT) as staging:
            pending = Path(staging) / directory.name
            for k, part in enumerate(parts):
                # Interleaved, so that slow areas spread over every shard.
                wpt_state.start(pending / part.name, queue[k::jobs])
            (pending / 'paths.json').write_text(json.dumps(paths))
            previous = Path(staging) / 'previous'
            try:
                if directory.exists():
                    directory.rename(previous)
                pending.rename(directory)
            finally:
                if previous.exists() and not directory.exists():
                    previous.rename(directory)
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

def counts(result):
    subtests = result['subtests']
    return sum(1 for s in subtests if s['status'] == 'PASS'), len(subtests)


def area_of(test, areas):
    path = test.split('?')[0]
    for area in sorted(areas, key=len, reverse=True):
        if path.startswith('/' + area + '/') or path == '/' + area:
            return area
    return path.split('/')[1]


def summarize(results, areas, sources):
    rows = collections.OrderedDict()
    for area in areas:
        rows[area] = [0, 0, 0, 0]
    for test, result in results.items():
        row = rows.setdefault(area_of(sources.get(test, test), areas), [0, 0, 0, 0])
        passed, total = counts(result)
        row[0] += 1
        row[1] += result['status'] == 'OK'
        row[2] += passed
        row[3] += total
    return [(area, *row) for area, row in rows.items() if row[0]]


def features(results):
    mapping = manifest('WEB_FEATURES_MANIFEST.json.gz')['data']
    rows = []
    for feature, tests in mapping.items():
        ran = [results[t] for t in tests if t in results]
        if not ran:
            continue
        passed = sum(counts(r)[0] for r in ran)
        total = sum(counts(r)[1] for r in ran)
        rows.append((feature, len(ran), passed, total))
    return sorted(rows, key=lambda r: (-r[1], r[0]))


def percent(passed, total):
    return f'{100 * passed / total:.1f}%' if total else '-'


def expected_lines(results):
    lines = []
    for test in sorted(results):
        passed, total = counts(results[test])
        lines.append(f'{test} {results[test]["status"]} {passed}/{total}')
    return lines


def changes(previous, current):
    """What differs: tests whose status or passing subtests changed, and
    tests that came or went."""
    before = {line.rsplit(' ', 2)[0]: line for line in previous}
    after = {line.rsplit(' ', 2)[0]: line for line in current}
    changed = []
    for test in sorted(set(before) | set(after)):
        if before.get(test) != after.get(test):
            changed.append((before.get(test, f'{test} (not run)'),
                            after.get(test, f'{test} (not run)')))
    return changed


def report(args):
    arch = args.arch
    parts = shards(arch)
    if not parts:
        raise SystemExit(f'no run on {arch} yet; run make wpt')
    results, queued, started, ended = {}, 0, [], []
    finished = True
    for part in parts:
        with wpt_state.locked(str(part)) as state:
            results.update(wpt_state.results(str(part)))
            queued += state.total
            started.append(state.started)
            ended.append(state.changed)
            if state.next != state.total or state.inflight is not None:
                finished = False
    selection = run_directory(arch) / 'paths.json'
    run_paths = (json.loads(selection.read_text()) or list(DEFAULT_PATHS)) if selection.is_file() else list(DEFAULT_PATHS)
    paths = args.paths or run_paths
    areas = [p.strip('/') for p in paths if p != 'all']
    # Group and compare generated variants under a selected JavaScript file,
    # including variants that have yet to report in an interrupted run.
    prefixes = [p.strip('/') for p in paths or ()]
    scripts = {'/' + p for p in areas + prefixes if p.endswith('.js')}
    sources = ({url: source for url, _, source in testharness_tests() if source in scripts}
               if scripts else {})
    filtered = bool(args.paths and args.paths != ['all'])
    shown = ({test: result for test, result in results.items()
              if within_paths(test, prefixes, sources.get(test))}
             if filtered else results)
    # When the run ended, whenever the report is made.
    stamp = datetime.datetime.fromtimestamp(max(ended), datetime.timezone.utc)
    commit = LOCK['commit']
    webkit_version = json.loads((ROOT / 'tools/browser/native-webkit.lock.json').read_text())['version']
    out = WPT / 'results'
    out.mkdir(parents=True, exist_ok=True)
    name = f'{arch}-{stamp:%Y%m%d-%H%M%S-%f}'
    if not filtered:
        wptreport = {
            'run_info': {'product': 'sos2', 'browser_version': f'WPE WebKit {webkit_version}', 'os': 'sos2',
                         'processor': arch, 'revision': commit},
            'time_start': int(min(started) * 1000),
            'time_end': int(max(ended) * 1000),
            'results': [{'test': t, 'status': r['status'], 'message': r['message'],
                         'subtests': r['subtests'], 'duration': round(r['duration'] * 1000)}
                        for t, r in sorted(results.items())],
        }
        (out / f'{name}.json').write_text(json.dumps(wptreport))
    statuses = collections.Counter(r['status'] for r in shown.values())
    passed = sum(counts(r)[0] for r in shown.values())
    total = sum(counts(r)[1] for r in shown.values())
    print(f'{len(shown)} of {queued} tests reported ({commit[:12]}, {arch}): ' +
          ', '.join(f'{n} {s}' for s, n in statuses.most_common()) +
          f'; {passed}/{total} subtests pass ({percent(passed, total)})')
    rows = summarize(shown, areas, sources)
    width = max(len(r[0]) for r in rows) if rows else 10
    for area, tests, ok, p, t in rows:
        print(f'  {area:{width}}  {tests:5d} tests  {ok:5d} OK  {p:6d}/{t:<6d} {percent(p, t):>6}')
    expected = ROOT / f'tools/wpt/expected-{arch}.txt'
    current = expected_lines(shown)
    if expected.is_file():
        previous = expected.read_text().splitlines()
        if paths and paths != ['all']:
            def selected(line):
                test = line.rsplit(' ', 2)[0]
                return within_paths(test, prefixes, sources.get(test))

            previous = [line for line in previous if selected(line)]
        diff = changes(previous, current)
        lines = [f'- {old}\n+ {new}' for old, new in diff]
        if not filtered:
            (out / f'{name}-changes.txt').write_text('\n'.join(lines) + '\n' if lines else '')
        print(f'{len(diff)} tests changed against {expected.relative_to(ROOT)}'
              + (f': {out / (name + "-changes.txt")}' if diff and not filtered else ''))
        for old, new in diff[:20]:
            print(f'  - {old}\n  + {new}')
    if not filtered:
        print(f'Results: {out / (name + ".json")}')
    if args.update:
        if not finished or len(results) != queued:
            raise SystemExit('cannot update the baseline from an unfinished run; resume it first')
        if run_paths != list(DEFAULT_PATHS) or args.paths:
            raise SystemExit('cannot update the baseline from a partial path selection; run without --paths')
        update_docs(arch, commit, stamp, results, rows, statuses, passed, total)
        expected.write_text('\n'.join(current) + '\n')
        print(f'Updated {expected.relative_to(ROOT)} and {DOCS.relative_to(ROOT)}')


BEGIN, END = '<!-- wpt-results: begin (tools/wpt.py run --update) -->', '<!-- wpt-results: end -->'


def update_docs(arch, commit, stamp, results, rows, statuses, passed, total):
    text = DOCS.read_text()
    if BEGIN not in text or END not in text:
        raise SystemExit(f'{DOCS} lacks the results markers')
    lines = [BEGIN, '',
             f'{stamp:%Y-%m-%d}, {arch}, WPT {commit[:12]} ({LOCK["release"]}): '
             f'{len(results)} tests, '
             + ', '.join(f'{n} {s}' for s, n in statuses.most_common())
             + f'; {passed} of {total} subtests pass ({percent(passed, total)}).', '',
             '| Area | Tests | Harness OK | Subtests passing |', '| --- | ---: | ---: | ---: |']
    for area, tests, ok, p, t in rows:
        lines.append(f'| {area} | {tests} | {ok} | {p} / {t} ({percent(p, t)}) |')
    lines += ['', 'The web features with the most tests run '
              '([web-features](https://github.com/web-platform-dx/web-features) IDs):', '',
              '| Feature | Tests | Subtests passing |', '| --- | ---: | ---: |']
    for feature, tests, p, t in features(results)[:40]:
        lines.append(f'| {feature} | {tests} | {p} / {t} ({percent(p, t)}) |')
    lines += ['', END]
    head, rest = text.split(BEGIN, 1)
    DOCS.write_text(head + '\n'.join(lines) + rest.split(END, 1)[1])


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('fetch').set_defaults(function=fetch)
    for name, function in (('run', run), ('report', report)):
        command = commands.add_parser(name)
        command.add_argument('--arch', choices=tuple(MULTIPLIER), default='x64')
        command.add_argument('--paths', nargs='+', metavar='PATH',
                             help='directories or files under the checkout, or all (default: the '
                                  'set '
                                  'docs/wpt.md lists)')
        command.add_argument('--update', action='store_true',
                             help='rewrite tools/wpt/expected-ARCH.txt and the tables in '
                                  'docs/wpt.md')
        if name == 'run':
            command.add_argument('--engine',
                                 help='the engine bundle (default: make engine\'s for --arch)')
            command.add_argument('--jobs', type=int, default=4,
                                 help='SOS2s running at once, each in QEMU with 4 CPUs (default 4)')
            command.add_argument('--resume', action='store_true',
                                 help='go on with the last run on --arch')
        command.set_defaults(function=function)
    args = parser.parse_args()
    args.function(args)


if __name__ == '__main__':
    main()
