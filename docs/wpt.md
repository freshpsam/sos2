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
make wpt                # the default set on x64, four SOS2s at a time: about 2⅓ hours
```

| `make wpt` | `tools/wpt.py run` | Effect |
| --- | --- | --- |
| `WPT_PATHS='dom css/css-grid'` | `--paths` | Directories or files of the checkout, or `all`: every test not skipped (about 35,500) |
| `WPT_ARCH=arm32` | `--arch` | Another system (`arm32` or `arm64`) and its engine; the emulated ARM systems run several times slower |
| `WPT_JOBS=N` | `--jobs` | N SOS2s at a time (default 4), each in QEMU with four CPUs and 2 GiB |
| `WPT_UPDATE=1` | `--update` | Record the run as the baseline, `tools/wpt/expected-ARCH.txt`, and in the tables below |
| | `--resume` | Go on with an interrupted run |

`tools/wpt.py report` summarizes the last run again. A run with selected
paths compares only those paths against the baseline. Updating the baseline
requires a finished run of the default selection (partial `--paths` runs cannot
use `--update`). Results go to
`build/wpt/results/`: `ARCH-TIME.json` in wptreport format, which WPT's
tools and [wpt.fyi](https://wpt.fyi) read, and `ARCH-TIME-changes.txt`,
each changed test's `path status passed/total` line before and after.

## How a run works

A run splits its tests into `WPT_JOBS` shards. Shard *k* is one SOS2 in
QEMU, RAM-only and without a display, and a WPT server on the host's
loopback at HTTP ports 8000 + 10 *k* and the next. The servers run on the system's
Python; some handlers need its `cryptography` and PyYAML. A run needs its
ports free, so only one runs at a time. Stopping it (Ctrl-C, `kill`, a
closed terminal) stops its QEMUs and servers.

- The boot argument `sos2.open=` (`kernel/protection/page_host.c`) opens
  the runner page at `tools/wpt/home.html`, on the second HTTP port (an
  origin no test's page has), once the network is up. It is the first
  entry of the page's session history and goes on to `next.py`.
- `sos2.test-host=10.0.2.2` (`kernel/net/network.c`) resolves every name
  under `.test` to the host, so `web-platform.test`, its subdomains and
  `not-web-platform.test` all reach the server, and cross-origin tests
  work.
- `sos2.scale=1` gives pages a device pixel ratio of 1, as browsers run
  WPT. At the default native scale, QEMU's screen rows over the desktop's
  are rarely a whole number, and layout tests then miss by a pixel where
  borders snap to device pixels.
- `sos2.jsc=testRunner=true` makes the pages a test runner's, as WebKit's
  are (`programs/browser/web_main.cpp`): scripts open windows without a
  tap, and the windows a test opened close once the page has a new document.
- `tools/wpt/next.py` sends the page to the next test. Tests run top-level,
  one after another in the same page, each starting with two history
  entries, `home.html`'s and its own; those flagged `www` run on
  `www.web-platform.test`. A window a test opens is a popup over the test's
  page, in the same process, which reports nothing; one without an opener
  (`noopener`) too, where outside the runner it is a page of its own on
  SOS2's desktop.
- SOS2's hook, `tools/wpt/testharnessreport.js`, replaces WPT's and, like
  it, is cached for an hour. It multiplies timeouts by 1 on x64 (KVM) and 5 on
  the emulated ARM systems, posts the results to `tools/wpt/result.py` and
  moves on to `back.py` (or, when `connect-src` blocks the post, sends them
  there as a form). That page goes back to `home.html`, whose next move
  drops the test's entries and the pages kept for them. A test that leaves
  50 entries, all a session history keeps, has pushed `home.html` out: the
  page stays, and the run starts SOS2 again.
- When a page's process ends, `sos2.open` reopens the runner page, which
  records the test as CRASH. A test that reports nothing within its timeout
  plus 30 s is recorded as TIMEOUT, and one whose QEMU exits as CRASH;
  either way the run starts SOS2 again, from the next test. A page that
  leaves its test without results, going back past its first entry say, ends
  the test as ERROR.

## What runs

| Skipped | Why |
| --- | --- |
| Reftests and manual tests | Only testharness tests run |
| Tests flagged `h2`, in the file name (`.h2.`) or the query (`?wpt_flags=h2`) | WPT's HTTP/2 server stays off |
| Tests that use `testdriver.js` | It drives input through WebDriver, which SOS2 lacks |
| `jsshell` and `pac` tests | Not pages: they are for JavaScript shells, or run behind a proxy auto-config script |
| `encoding/legacy-mb-*` | Each is a long test of one legacy multi-byte character set |

Tests flagged `https` (`.https.` in the name), and those that run in a
service worker (`serviceworker`), run over TLS, on the shard's own TLS port:
the run's copy of the engine bundle, `build/wpt/engine-ARCH.bundle`, adds
WPT's test authority (`tools/certs/cacert.pem` in the checkout) to the roots
the browser trusts, which no page or setting can change.

The default set (`DEFAULT_PATHS` in `tools/wpt.py`), about 18,500 tests, is
the platform SOS2's pages use:

- **DOM:** dom, domparsing, shadow-dom, custom-elements, selection.
- **HTML:** html/dom, html/semantics, html/syntax, html/webappapis,
  html/cross-origin-opener-policy, html/cross-origin-embedder-policy.
- **Networking and data:** url, encoding, fetch/api,
  fetch/cross-origin-resource-policy, xhr, streams, FileAPI,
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
- **Browsing, media and more:** html/browsers/history,
  html/browsers/browsing-the-web, html/browsers/the-window-object,
  html/browsers/windows, html/canvas/offscreen, secure-contexts,
  WebCryptoAPI, webaudio, webcodecs, mediasession, notifications, storage,
  fs, service-workers, screen-orientation, clipboard-apis, wasm/jsapi,
  wasm/webapi, gamepad.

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
| `trusted-types/should-sink-type-mismatch-violation-be-blocked-by-csp-001.html` | Flaky | Times out after 6 to 8 of its 15 subtests (it forces its violations with WebSockets) |
| `html/semantics/embedded-content/media-elements/event_canplaythrough_noautoplay.html` | Flaky | Crashed in two full runs before this baseline's; otherwise 2 or 4 of 4 pass (4 in this baseline) |
| `service-workers/service-worker/fetch-canvas-tainting-video-cache.https.html` | Flaky | Crashed in five full runs, this baseline's among them; otherwise 17 or 34 of 40 pass |
| `service-workers/service-worker/fetch-canvas-tainting-video.https.html` | Flaky | Times out after 32 of its 40 in full runs, this baseline's among them; alone it ends with 34 |
| `html/semantics/embedded-content/the-object-element/object-events.html` | Flaky | Crashed in two full runs before the last two baselines', which have it time out after 2 of 4; alone, and after the 2,627 tests run before it in the same SOS2 with no others running, 2 of 4 pass and it times out |
| `fs/FileSystemFileHandle-cross-primitive-locking.https.tentative.worker.html` | Flaky | Times out after 70 to 73 of its 90 subtests |
| `webcodecs/videoFrame-construction.any.html`, "Test we can construct a VideoFrame from a `<video>`" | Flaky | Passes or fails by run (the frame comes out 300 pixels wide, not 320) |
| `websockets/constructor/third-param-ignored.any.worker.html?wss` and `html/semantics/embedded-content/the-iframe-element/iframe-allow.html` | Flaky | Their page crashed in one full run each, the previous baseline's and this one's; they pass alone (3 runs each) |
| `css/css-values/random-item-nested.html` | Flaky | Its fifth subtest samples random values: 4 or 5 of 5 pass (4 in this baseline) |
| `html/semantics/embedded-content/the-iframe-element/sandbox-top-navigation-child-delivered.tentative.sub.window.html` and `sandbox-top-navigation-grandchild-sandboxed-cross-origin-parent.tentative.sub.window.html` | Flaky | Each passed in one of the last two full runs and timed out in the other; alone the second times out |
| `svg/animations/seeking-events-1.html` and `seeking-events-4.html` | Flaky | Each passed in one of the last two full runs (SMIL timing) |
| `html/semantics/document-metadata/the-style-element/no-browsing-context-import.html` | Flaky | Timed out in two full runs; passes in this baseline and alone, and times out or passes by the tests run before it in the same SOS2 |
| Five `:has()` tests in `css/selectors/invalidation` | Flaky | Fail when the hook comes from the cache, pass when it is fetched |
| `fetch/api/credentials/cookies.any.worker.html` and `.sharedworker.html` | Order | 2 of 7 pass when `fetch/api/cors/cors-expose-star.sub.any.js` ran before them in the same SOS2: its credentialed fetch stores the nameless cookie `X`, which their requests then carry |
| The lazy-image tests in `html/semantics/embedded-content/the-img-element` | Flaky | Race their images' loads (lazy loading is on) |
| `intersection-observer/svg-image.html` and `offset-iframe-cross-origin.html` | Order | 1 of 3 and 1 of 1 pass alone or with their folder, 3 of 3 and 0 of 1 in a full run |
| `html/semantics/forms/the-select-element/options-length-too-large.html` | Stall | WebKit takes longer to place its 100,000 options than the watchdog waits |
| `html/syntax/parsing/foster-parenting-moved-table.window.html` | Stall | |
| `mathml/relations/html5-tree/a-rel-policy.html` and `href-navigation.html` | Stall | MathML `_blank` links |
| `navigation-api/navigate-event/navigate-anchor-download.html` | Stall | |
| `custom-elements/registries/adoption-before-upgrade.window.html` | Crash | A WebKit 2.54.4 bug |
| `dom/xpath-evaluation-detached-nodes.html` | Crash | A WebKit 2.54.4 bug |
| `html/syntax/parsing/adoption-agency-reparenting-shadow-cycle.html` and `custom-element-reparenting-shadow-cycle.html` | Crash | WebKit 2.54.4 bugs in the HTML parser's shadow-crossing cycles |
| `websockets/stream/tentative/close.any.*` | Limit | Time out at their fifth stream: the tests before leave theirs open, and a page's process keeps at most 4 WebSockets |
| `websockets/stream/tentative/close.any.worker.html` and `write.any.worker.html` | Order | Fail from their first stream when the shared-worker variant ran just before in the same SOS2, its streams still counting against the 4; alone they pass as the other variants do |
| `websockets/stream/tentative/write.any.*`, "a write that was incomplete at close time should reject" | Flaky | Passes or fails by whether the 8 MiB write was taken before the server's close came |
| `html/dom/aria-attribute-reflection.html` | Conflict | 28 of 41 pass: with enumerated ARIA reflection on, which `aria-attribute-reflection-enumerated.tentative.html` tests (1,731 of 1,761 pass), a missing attribute reflects its default keyword (`"false"`, `"none"`) where this test expects null |

<!-- wpt-results: begin (tools/wpt.py run --update) -->

2026-12-18, x64, WPT 742664426f10 (merge_pr_65919): 18505 tests, 18113 OK, 275 TIMEOUT, 111 ERROR, 6 CRASH; 474959 of 490593 subtests pass (96.8%).

| Area | Tests | Harness OK | Subtests passing |
| --- | ---: | ---: | ---: |
| dom | 703 | 701 | 66599 / 66945 (99.5%) |
| domparsing | 98 | 97 | 3518 / 3764 (93.5%) |
| shadow-dom | 187 | 186 | 8795 / 8886 (99.0%) |
| custom-elements | 214 | 212 | 4120 / 4869 (84.6%) |
| selection | 134 | 133 | 34208 / 34330 (99.6%) |
| html/dom | 258 | 244 | 71710 / 72474 (98.9%) |
| html/semantics | 2265 | 2181 | 14891 / 16903 (88.1%) |
| html/syntax | 406 | 403 | 8906 / 9004 (98.9%) |
| html/webappapis | 364 | 360 | 3550 / 3676 (96.6%) |
| html/cross-origin-opener-policy | 164 | 160 | 297 / 658 (45.1%) |
| html/cross-origin-embedder-policy | 109 | 98 | 503 / 599 (84.0%) |
| url | 79 | 79 | 12539 / 12549 (99.9%) |
| encoding | 137 | 134 | 24181 / 24306 (99.5%) |
| fetch/api | 518 | 513 | 7628 / 7785 (98.0%) |
| fetch/cross-origin-resource-policy | 16 | 16 | 106 / 107 (99.1%) |
| xhr | 440 | 436 | 2233 / 2336 (95.6%) |
| streams | 308 | 303 | 5685 / 5805 (97.9%) |
| FileAPI | 113 | 112 | 1609 / 1645 (97.8%) |
| compression | 78 | 78 | 1316 / 1316 (100.0%) |
| webstorage | 54 | 52 | 1281 / 1291 (99.2%) |
| eventsource | 109 | 109 | 151 / 157 (96.2%) |
| websockets | 585 | 575 | 1420 / 1631 (87.1%) |
| IndexedDB | 819 | 818 | 5864 / 5884 (99.7%) |
| beacon | 17 | 17 | 102 / 102 (100.0%) |
| clear-site-data | 11 | 11 | 26 / 28 (92.9%) |
| css/cssom | 275 | 275 | 4277 / 4470 (95.7%) |
| css/selectors | 400 | 399 | 5838 / 5996 (97.4%) |
| css/css-values | 297 | 296 | 9907 / 10481 (94.5%) |
| css/css-variables | 65 | 65 | 511 / 594 (86.0%) |
| css/css-cascade | 107 | 107 | 1647 / 1685 (97.7%) |
| css/css-color | 72 | 72 | 12536 / 12775 (98.1%) |
| css/css-fonts | 179 | 178 | 8281 / 8728 (94.9%) |
| css/css-flexbox | 391 | 391 | 4683 / 4933 (94.9%) |
| css/css-grid | 777 | 777 | 14998 / 16047 (93.5%) |
| css/css-transforms | 109 | 109 | 5352 / 5531 (96.8%) |
| css/css-animations | 135 | 134 | 1388 / 1451 (95.7%) |
| css/css-transitions | 127 | 127 | 3337 / 3442 (96.9%) |
| css/css-scrollbars | 25 | 25 | 55 / 83 (66.3%) |
| web-animations | 141 | 141 | 4063 / 4232 (96.0%) |
| svg | 819 | 810 | 14733 / 15884 (92.8%) |
| mathml | 214 | 212 | 3599 / 4261 (84.5%) |
| workers | 339 | 333 | 1559 / 1598 (97.6%) |
| webmessaging | 167 | 167 | 299 / 318 (94.0%) |
| hr-time | 22 | 20 | 151 / 164 (92.1%) |
| intersection-observer | 162 | 158 | 349 / 452 (77.2%) |
| resize-observer | 37 | 36 | 119 / 134 (88.8%) |
| uievents | 17 | 17 | 271 / 278 (97.5%) |
| navigation-api | 516 | 504 | 499 / 593 (84.1%) |
| trusted-types | 248 | 226 | 3595 / 3727 (96.5%) |
| permissions | 12 | 12 | 195 / 200 (97.5%) |
| media-capabilities | 12 | 10 | 243 / 308 (78.9%) |
| visual-viewport | 17 | 17 | 14 / 32 (43.8%) |
| screen-wake-lock | 8 | 8 | 38 / 52 (73.1%) |
| fullscreen | 19 | 16 | 126 / 154 (81.8%) |
| loading | 7 | 7 | 7 / 7 (100.0%) |
| html/browsers/history | 141 | 125 | 475 / 516 (92.1%) |
| html/browsers/browsing-the-web | 342 | 316 | 459 / 588 (78.1%) |
| html/browsers/the-window-object | 103 | 91 | 617 / 998 (61.8%) |
| html/browsers/windows | 53 | 50 | 116 / 123 (94.3%) |
| html/canvas/offscreen | 2119 | 2114 | 2113 / 2563 (82.4%) |
| secure-contexts | 13 | 13 | 79 / 86 (91.9%) |
| WebCryptoAPI | 340 | 340 | 70968 / 70994 (100.0%) |
| webaudio | 345 | 333 | 5492 / 5867 (93.6%) |
| webcodecs | 360 | 319 | 2695 / 4124 (65.3%) |
| mediasession | 8 | 8 | 91 / 126 (72.2%) |
| notifications | 21 | 13 | 206 / 297 (69.4%) |
| storage | 56 | 51 | 155 / 482 (32.2%) |
| fs | 103 | 99 | 1021 / 1107 (92.2%) |
| service-workers | 327 | 308 | 2860 / 3209 (89.1%) |
| screen-orientation | 2 | 2 | 20 / 27 (74.1%) |
| clipboard-apis | 7 | 6 | 97 / 110 (88.2%) |
| wasm/jsapi | 170 | 164 | 2432 / 2543 (95.6%) |
| wasm/webapi | 87 | 79 | 1071 / 1081 (99.1%) |
| gamepad | 6 | 5 | 84 / 92 (91.3%) |

The web features with the most tests run ([web-features](https://github.com/web-platform-dx/web-features) IDs):

| Feature | Tests | Subtests passing |
| --- | ---: | ---: |
| offscreen-canvas | 1134 | 1171 / 1561 (75.0%) |
| indexeddb | 811 | 5648 / 5668 (99.6%) |
| websockets | 585 | 1420 / 1631 (87.1%) |
| grid | 574 | 9059 / 9267 (97.8%) |
| navigation | 510 | 480 / 574 (83.6%) |
| fetch | 497 | 6680 / 6778 (98.6%) |
| xhr | 440 | 2233 / 2336 (95.6%) |
| flexbox | 391 | 4683 / 4933 (94.9%) |
| webcodecs | 360 | 2695 / 4124 (65.3%) |
| web-cryptography | 340 | 70968 / 70994 (100.0%) |
| service-workers | 324 | 2842 / 3190 (89.1%) |
| smil-svg-animations | 304 | 290 / 388 (74.7%) |
| script | 299 | 1936 / 1978 (97.9%) |
| trusted-types | 248 | 3595 / 3727 (96.5%) |
| web-audio | 241 | 4124 / 4306 (95.8%) |
| streams | 223 | 4222 / 4251 (99.3%) |
| mathml | 218 | 3619 / 4281 (84.5%) |
| selectors | 156 | 2062 / 2141 (96.3%) |
| dedicated-workers | 151 | 486 / 488 (99.6%) |
| document-write | 147 | 275 / 284 (96.8%) |
| js-modules | 144 | 398 / 460 (86.5%) |
| wasm | 142 | 3182 / 3197 (99.5%) |
| web-animations | 141 | 4063 / 4232 (96.0%) |
| text-encoding | 137 | 24181 / 24306 (99.5%) |
| animations-css | 119 | 1202 / 1261 (95.3%) |
| history | 115 | 246 / 299 (82.3%) |
| intersection-observer | 115 | 332 / 364 (91.2%) |
| masonry | 114 | 2229 / 2962 (75.3%) |
| selection-api | 114 | 33922 / 34002 (99.8%) |
| file | 113 | 1609 / 1645 (97.8%) |
| canvas-roundrect | 112 | 112 / 112 (100.0%) |
| server-sent-events | 109 | 151 / 157 (96.2%) |
| postmessage | 107 | 171 / 174 (98.3%) |
| transitions | 107 | 2610 / 2673 (97.6%) |
| events | 101 | 942 / 993 (94.9%) |
| text-tracks | 101 | 207 / 222 (93.2%) |
| window | 97 | 610 / 989 (61.7%) |
| autonomous-custom-elements | 88 | 3328 / 3358 (99.1%) |
| compression-streams | 78 | 1316 / 1316 (100.0%) |
| form | 78 | 704 / 714 (98.6%) |

<!-- wpt-results: end -->
