# Web-platform-tests

`make wpt` runs a pinned
[web-platform-tests](https://web-platform-tests.org/) (WPT) release in SOS2
under QEMU and compares the results with the baseline,
`tools/wpt/expected-x64.txt`, so its diff shows what the browser gains or
loses.

## Running

```sh
make wpt-fetch          # once: the pinned checkout (about 130 MB) and its manifests
make engine ARCH=x64    # the engine the runs use
make wpt                # the default set on x64, four SOS2s at a time: about 1½ hours
```

| `make wpt` | `tools/wpt.py run` | Effect |
| --- | --- | --- |
| `WPT_PATHS='dom css/css-grid'` | `--paths` | Directories or files of the checkout, or `all`: every test not skipped (about 29,000) |
| `WPT_ARCH=arm32` | `--arch` | Another system (`arm32` or `arm64`) and its engine; the emulated ARM systems run several times slower |
| `WPT_JOBS=N` | `--jobs` | N SOS2s at a time (default 4), each in QEMU with four CPUs and 2 GiB |
| `WPT_UPDATE=1` | `--update` | Record the run as the baseline, `tools/wpt/expected-ARCH.txt`, and in the tables below |
| | `--resume` | Go on with an interrupted run |

`tools/wpt.py report` summarizes the last run again. A run with selected
paths compares only those paths against the baseline. Updating the baseline
requires a finished run and replaces it with that run's selection. Results go to
`build/wpt/results/`: `ARCH-TIME.json` in wptreport format, which WPT's
tools and [wpt.fyi](https://wpt.fyi) read, and `ARCH-TIME-changes.txt`,
each changed test's `path status passed/total` line before and after.

## How a run works

A run splits its tests into `WPT_JOBS` shards. Shard *k* is one SOS2 in
QEMU, RAM-only and without a display, and a WPT server on the host's
loopback at HTTP port 8000 + 10 *k*. The servers run on the system's
Python; some handlers need its `cryptography` and PyYAML. A run needs its
ports free, so only one runs at a time. Stopping it (Ctrl-C, `kill`, a
closed terminal) stops its QEMUs and servers.

- The boot argument `sos2.open=` (`kernel/protection/page_host.c`) opens
  the runner page, `/sos2/next.py?start`, once the network is up.
- `sos2.test-host=10.0.2.2` (`kernel/net/network.c`) resolves every name
  under `.test` to the host, so `web-platform.test`, its subdomains and
  `not-web-platform.test` all reach the server, and cross-origin tests
  work.
- `tools/wpt/next.py` sends the page to the next test. Tests run top-level,
  as SOS2 opens no windows; those flagged `www` run on
  `www.web-platform.test`.
- SOS2's hook, `tools/wpt/testharnessreport.js`, replaces WPT's and, like
  it, is cached for an hour. It multiplies timeouts by 1 on x64 (KVM) and 5 on
  the emulated ARM systems, posts the results to
  `tools/wpt/result.py` (or, when `connect-src` blocks that, to `next.py`
  as a form) and moves on to `next.py`.
- When a page's process ends, `sos2.open` reopens the runner page, which
  records the test as CRASH. A test that reports nothing within its timeout
  plus 30 s is recorded as TIMEOUT, and one whose QEMU exits as CRASH;
  either way the run starts SOS2 again, from the next test.

## What runs

| Skipped | Why |
| --- | --- |
| Reftests and manual tests | Only testharness tests run |
| Tests flagged `https`, `h2`, `serviceworker` or `serviceworker-module`, in the file name (`.https.`) or the query (`?wpt_flags=h2`) | They need TLS, and SOS2's certificate store lacks WPT's test authority |
| Tests that use `testdriver.js` | It drives input through WebDriver, which SOS2 lacks |
| `jsshell` and `pac` tests | Not pages: they are for JavaScript shells, or run behind a proxy auto-config script |
| `encoding/legacy-mb-*` | Each is a long test of one legacy multi-byte character set |

The WebSocket tests' `?wss` variants still run (their pages are plain HTTP)
and time out.

The default set (`DEFAULT_PATHS` in `tools/wpt.py`), about 13,000 tests, is
the platform SOS2's pages use:

- **DOM:** dom, domparsing, shadow-dom, custom-elements, selection.
- **HTML:** html/dom, html/semantics, html/syntax, html/webappapis,
  html/cross-origin-opener-policy, html/cross-origin-embedder-policy.
- **Networking and data:** url, encoding, fetch/api, xhr, streams, FileAPI,
  compression, webstorage, eventsource, websockets, IndexedDB, beacon,
  clear-site-data.
- **CSS:** css/cssom, css/selectors, css/css-values, css/css-variables,
  css/css-cascade, css/css-color, css/css-fonts, css/css-flexbox,
  css/css-grid, css/css-transforms, css/css-animations,
  css/css-transitions, css/css-scrollbars, web-animations.
- **SVG and MathML:** svg, mathml.
- **Platform APIs:** workers, webmessaging, hr-time, intersection-observer,
  resize-observer, uievents, navigation-api, trusted-types, permissions,
  media-capabilities, visual-viewport, screen-wake-lock, fullscreen,
  loading.

SOS2 has no WebSocket ([Architecture](architecture.md)); its tests stay in
the set, failing, to show it.

## Moving the pin

`tools/browser/wpt.lock.json` pins a WPT release (a `merge_pr_*` tag, which
publishes manifests for its commit): the commit, and the URL and SHA-256 of
the test list, with each test's timeout and needs, and of the
[web-features](https://github.com/web-platform-dx/web-features) map behind
the feature table below. After a move, run `make wpt-fetch` and
`make wpt WPT_UPDATE=1`, then commit the new baseline with the lock.

## Results

Runs mostly repeat. Known exceptions in the baseline below (a stall reports
nothing, so SOS2 is restarted):

| Test | Kind | Note |
| --- | --- | --- |
| `html/semantics/embedded-content/the-area-element/area-processing.html` | Flaky | 12 or 14 of its 14 subtests pass |
| Some WebSocket tests | Flaky | TIMEOUT or OK, failing either way |
| `trusted-types/should-sink-type-mismatch-violation-be-blocked-by-csp-001.html` | Flaky | Times out after 6 or 7 of its 15 subtests (it forces its violations with WebSockets) |
| `html/semantics/embedded-content/media-elements/event_canplaythrough_noautoplay.html` | Flaky | Crashed in two full runs, this baseline's among them; otherwise 2 of 4 pass |
| `html/semantics/document-metadata/the-style-element/no-browsing-context-import.html` | Flaky | Timed out in two full runs; passes in this baseline and alone, and times out or passes by the tests run before it in the same SOS2 |
| Five `:has()` tests in `css/selectors/invalidation` | Flaky | Fail when the hook comes from the cache, pass when it is fetched |
| `fetch/api/credentials/cookies.any.worker.html` and `.sharedworker.html` | Order | 2 of 7 pass when `fetch/api/cors/cors-expose-star.sub.any.js` ran before them in the same SOS2: its credentialed fetch stores the nameless cookie `X`, which their requests then carry |
| The lazy-image tests in `html/semantics/embedded-content/the-img-element` | Flaky | Race their images' loads (lazy loading is on) |
| `intersection-observer/svg-image.html` and `offset-iframe-cross-origin.html` | Order | 1 of 3 and 1 of 1 pass alone or with their folder, 3 of 3 and 0 of 1 in a full run |
| `html/semantics/forms/the-select-element/options-length-too-large.html` | Stall | WebKit takes longer to place its 100,000 options than the watchdog waits |
| `html/syntax/parsing/foster-parenting-moved-table.window.html` | Stall | |
| `mathml/relations/html5-tree/a-rel-policy.html` and `href-navigation.html` | Stall | MathML `_blank` links |
| `navigation-api/navigate-event/navigate-anchor-download.html` | Stall | |
| `custom-elements/registries/adoption-before-upgrade.window.html` | Crash | A WebKit 2.54.3 bug |
| `dom/xpath-evaluation-detached-nodes.html` | Crash | A WebKit 2.54.3 bug |
| `html/syntax/parsing/adoption-agency-reparenting-shadow-cycle.html` and `custom-element-reparenting-shadow-cycle.html` | Crash | WebKit 2.54.3 bugs in the HTML parser's shadow-crossing cycles |
| WebSockets over TLS, lazily loaded audio and video | Timeout | They wait for what SOS2 lacks instead of failing |

<!-- wpt-results: begin (tools/wpt.py run --update) -->

2026-12-09, x64, WPT 742664426f10 (merge_pr_65919): 13042 tests, 12161 OK, 772 TIMEOUT, 104 ERROR, 5 CRASH; 355815 of 381013 subtests pass (93.4%).

| Area | Tests | Harness OK | Subtests passing |
| --- | ---: | ---: | ---: |
| dom | 700 | 694 | 64513 / 66443 (97.1%) |
| domparsing | 98 | 98 | 807 / 3764 (21.4%) |
| shadow-dom | 187 | 185 | 8790 / 8885 (98.9%) |
| custom-elements | 214 | 211 | 3885 / 4865 (79.9%) |
| selection | 134 | 133 | 34208 / 34330 (99.6%) |
| html/dom | 254 | 241 | 64307 / 66298 (97.0%) |
| html/semantics | 2252 | 2019 | 13875 / 16728 (82.9%) |
| html/syntax | 406 | 403 | 8645 / 9004 (96.0%) |
| html/webappapis | 352 | 336 | 3198 / 3349 (95.5%) |
| html/cross-origin-opener-policy | 5 | 0 | 0 / 10 (0.0%) |
| html/cross-origin-embedder-policy | 7 | 2 | 2 / 12 (16.7%) |
| url | 79 | 79 | 12344 / 12549 (98.4%) |
| encoding | 120 | 113 | 23116 / 23967 (96.4%) |
| fetch/api | 404 | 400 | 5200 / 5753 (90.4%) |
| xhr | 439 | 433 | 2157 / 2324 (92.8%) |
| streams | 234 | 229 | 4278 / 4379 (97.7%) |
| FileAPI | 106 | 104 | 1544 / 1604 (96.3%) |
| compression | 57 | 57 | 699 / 957 (73.0%) |
| webstorage | 53 | 43 | 1271 / 1290 (98.5%) |
| eventsource | 107 | 107 | 148 / 154 (96.1%) |
| websockets | 555 | 292 | 767 / 1503 (51.0%) |
| IndexedDB | 629 | 617 | 4426 / 4524 (97.8%) |
| beacon | 8 | 8 | 46 / 46 (100.0%) |
| clear-site-data | 3 | 2 | 4 / 10 (40.0%) |
| css/cssom | 275 | 275 | 4277 / 4470 (95.7%) |
| css/selectors | 400 | 391 | 5821 / 5996 (97.1%) |
| css/css-values | 297 | 296 | 6826 / 10481 (65.1%) |
| css/css-variables | 65 | 65 | 511 / 594 (86.0%) |
| css/css-cascade | 107 | 107 | 1639 / 1677 (97.7%) |
| css/css-color | 72 | 72 | 11802 / 12775 (92.4%) |
| css/css-fonts | 179 | 178 | 8260 / 8728 (94.6%) |
| css/css-flexbox | 391 | 391 | 4683 / 4933 (94.9%) |
| css/css-grid | 777 | 777 | 14998 / 16047 (93.5%) |
| css/css-transforms | 109 | 109 | 5352 / 5531 (96.8%) |
| css/css-animations | 135 | 134 | 1388 / 1451 (95.7%) |
| css/css-transitions | 127 | 127 | 3337 / 3442 (96.9%) |
| css/css-scrollbars | 25 | 25 | 55 / 83 (66.3%) |
| web-animations | 141 | 141 | 4061 / 4232 (96.0%) |
| svg | 819 | 766 | 14246 / 15860 (89.8%) |
| mathml | 214 | 212 | 3599 / 4261 (84.5%) |
| workers | 314 | 301 | 1443 / 1539 (93.8%) |
| webmessaging | 164 | 148 | 245 / 309 (79.3%) |
| hr-time | 14 | 14 | 117 / 120 (97.5%) |
| intersection-observer | 162 | 156 | 349 / 452 (77.2%) |
| resize-observer | 37 | 36 | 119 / 134 (88.8%) |
| uievents | 17 | 17 | 271 / 278 (97.5%) |
| navigation-api | 504 | 353 | 148 / 574 (25.8%) |
| trusted-types | 228 | 204 | 3486 / 3643 (95.7%) |
| permissions | 9 | 9 | 167 / 172 (97.1%) |
| media-capabilities | 11 | 9 | 237 / 287 (82.6%) |
| visual-viewport | 17 | 16 | 13 / 32 (40.6%) |
| screen-wake-lock | 3 | 3 | 2 / 3 (66.7%) |
| fullscreen | 19 | 16 | 126 / 154 (81.8%) |
| loading | 7 | 7 | 7 / 7 (100.0%) |

The web features with the most tests run ([web-features](https://github.com/web-platform-dx/web-features) IDs):

| Feature | Tests | Subtests passing |
| --- | ---: | ---: |
| indexeddb | 623 | 4264 / 4362 (97.8%) |
| grid | 574 | 9059 / 9267 (97.8%) |
| websockets | 555 | 767 / 1503 (51.0%) |
| navigation | 498 | 147 / 555 (26.5%) |
| xhr | 439 | 2157 / 2324 (92.8%) |
| flexbox | 391 | 4683 / 4933 (94.9%) |
| fetch | 386 | 4936 / 5438 (90.8%) |
| smil-svg-animations | 304 | 83 / 388 (21.4%) |
| script | 299 | 1936 / 1978 (97.9%) |
| trusted-types | 228 | 3486 / 3643 (95.7%) |
| mathml | 218 | 3619 / 4281 (84.5%) |
| streams | 169 | 3176 / 3199 (99.3%) |
| selectors | 156 | 2062 / 2141 (96.3%) |
| dedicated-workers | 148 | 478 / 484 (98.8%) |
| document-write | 147 | 261 / 284 (91.9%) |
| web-animations | 141 | 4061 / 4232 (96.0%) |
| js-modules | 138 | 375 / 440 (85.2%) |
| text-encoding | 120 | 23116 / 23967 (96.4%) |
| animations-css | 119 | 1202 / 1261 (95.3%) |
| intersection-observer | 115 | 332 / 364 (91.2%) |
| masonry | 114 | 2229 / 2962 (75.3%) |
| selection-api | 114 | 33922 / 34002 (99.8%) |
| server-sent-events | 107 | 148 / 154 (96.1%) |
| transitions | 107 | 2610 / 2673 (97.6%) |
| file | 106 | 1544 / 1604 (96.3%) |
| postmessage | 105 | 169 / 172 (98.3%) |
| text-tracks | 101 | 163 / 222 (73.4%) |
| events | 99 | 673 / 713 (94.4%) |
| autonomous-custom-elements | 88 | 3102 / 3358 (92.4%) |
| form | 78 | 682 / 714 (95.5%) |
| transforms2d | 77 | 4672 / 4782 (97.7%) |
| url | 77 | 12328 / 12533 (98.4%) |
| template-for | 73 | 20 / 581 (3.4%) |
| loading-lazy | 72 | 65 / 87 (74.7%) |
| iframe-sandbox | 69 | 56 / 99 (56.6%) |
| canvas | 68 | 118 / 140 (84.3%) |
| custom-properties | 65 | 511 / 594 (86.0%) |
| blocking-render | 60 | 98 / 113 (86.7%) |
| move-before | 60 | 3 / 174 (1.7%) |
| shared-workers | 60 | 205 / 220 (93.2%) |

<!-- wpt-results: end -->
