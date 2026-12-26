# Web Platform Tests

`make wpt` runs a pinned release of the
[web-platform-tests](https://web-platform-tests.org/) (WPT) in SOS2's
browser, in QEMU, and compares the results with the baseline: the last run
that was recorded, `tests/wpt/expected-x64.txt`.

## Running

```sh
make wpt-fetch          # once: the pinned checkout (about 130 MB) and its manifests
make engine ARCH=x64    # again after each change to the engine or the browser
make wpt                # 75 minutes on a PC with 24 CPUs, 32 with WPT_JOBS=12
```

| `make wpt` | `python3 -m tests.wpt.run run` | |
| --- | --- | --- |
| `WPT_PATHS='dom css/css-grid'` | `--paths` | Folders or files of the checkout to run, or `all`: about 35,500 tests. Without it the run covers the areas in the [table below](#results), about 18,500. |
| `WPT_ARCH=arm32` | `--arch` | `arm32` or `arm64`, with its engine. QEMU emulates them, several times slower than x64. |
| `WPT_JOBS=N` | `--jobs` | N SOS2s at a time instead of four, each with four CPUs and 2 GiB |
| `WPT_UPDATE=1` | `--update` | Record the run: as the baseline, `tests/wpt/expected-ARCH.txt`, and in the tables below. Not with chosen paths |
| | `--resume` | Go on with an interrupted run |

A run of chosen paths is compared with their part of the baseline.
`python3 -m tests.wpt.run report` shows the last run again, with `--paths` a
part of it. Each run leaves two files in `build/wpt/results/`:
`ARCH-TIME.json`, in the wptreport format that WPT's tools and
[wpt.fyi](https://wpt.fyi) read, and `ARCH-TIME-changes.txt`, with each
changed test's line in the baseline and in the run:
`path status passed/total`.

Before you take a change for a regression, run its tests alone a few times:
[some change](#known-exceptions) by chance, others with the tests that ran
before them in the same SOS2. The baseline was recorded with four SOS2s at a
time. With another number about ten tests differ for that reason alone.

## How a run works

Each SOS2 has a QEMU of its own, without a display and with everything in
RAM, a WPT server on the host's loopback, and its share of the tests. Number
*k*, from 0, uses five ports from 8000 + 10*k* and five from 8443 + 10*k*,
so there can be only one run at a time. Stopping the run (**Ctrl+C**,
`kill`, closing the terminal) stops them all.

SOS2 starts with these boot arguments:

- `sos2.open=` opens the runner's page, `tests/wpt/home.html`, and again
  whenever its process has ended.
- `sos2.test-host=10.0.2.2` sends every name under `.test` to the host, so
  that `web-platform.test`, its subdomains and `not-web-platform.test` reach
  the server.
- `sos2.scale=1` gives pages a device pixel ratio of 1, as browsers run WPT.
  By default QEMU's screen has one and a half rows for each of the
  desktop's, and layout tests would miss by a pixel where borders snap to
  whole ones.
- `sos2.jsc=testRunner=true` lets scripts open windows without a tap. All of
  them are popups over the test's page, those with `noopener` too, which
  elsewhere get a page of their own, and they close with the test.

The page then goes from test to test by itself. `next.py` sends it to the
next one, where SOS2's `testharnessreport.js` stands in for WPT's: it posts
the results to `result.py` and moves on to `back.py`, which goes back to
`home.html`, so that no test finds the history of another.

Apart from what the tests report themselves, a test counts as CRASH if its
page's process or QEMU ends, as ERROR if the page leaves it without results,
and as TIMEOUT, with a new start of SOS2, if nothing comes for 30 seconds
after its time. On the emulated systems this time is five times WPT's.

Tests flagged `https` or run in a service worker are served over TLS. WPT's
certificate authority is trusted only in a run's own copy of the engine,
`build/wpt/engine-ARCH.bundle`, since no page or setting can add one.

## What does not run

| Skipped | Why |
| --- | --- |
| Reftests and manual tests | Only tests written with `testharness.js` report results by themselves |
| Tests with `testdriver.js` | It drives input through WebDriver, which SOS2 lacks |
| Tests flagged `h2` | WPT's HTTP/2 server stays off |
| Tests flagged `jsshell` or `pac` | They need a JavaScript shell or a proxy script |
| `encoding/legacy-mb-*` | Long tests, each of one legacy multi-byte character set |

## Moving the pin

`tests/wpt/lock.json` pins a WPT release, a `merge_pr_*` tag: its commit,
and the URL and SHA-256 of its list of tests and of its map of
[web features](https://github.com/web-platform-dx/web-features). After a
change run `make wpt-fetch` and `make wpt WPT_UPDATE=1`, and commit the new
baseline with the lock.

## Known exceptions

A test marked "chance" can end differently in each run, "order" by the tests
before it in the same SOS2. One marked "stall" reports nothing, so that SOS2
is started again.

| Test | | |
| --- | --- | --- |
| `css/css-values/random-item-nested.html` | Chance | 4 or 5 of 5 pass: it compares random values |
| `fs/FileSystemFileHandle-cross-primitive-locking.https.tentative.worker.html` | Chance | Times out after 70 to 73 of 90 |
| `html/semantics/embedded-content/media-elements/event_canplaythrough_noautoplay.html` | Chance | 2 or 4 of 4 pass, or it crashes |
| `html/semantics/embedded-content/the-area-element/area-processing.html` | Chance | 12 or 14 of 14 pass |
| `html/semantics/embedded-content/the-iframe-element/sandbox-top-navigation-*` | Chance | Some pass or time out |
| `html/semantics/embedded-content/the-img-element`, lazy images | Chance | They race their images' loads |
| `html/semantics/embedded-content/the-object-element/object-events.html` | Chance | Times out after 2 of 4, or crashes |
| `svg/animations/seeking-events-1.html` and `seeking-events-4.html` | Chance | Pass or fail, by the animation's timing |
| `trusted-types/should-sink-type-mismatch-violation-be-blocked-by-csp-001.html` | Chance | Times out after 6 to 8 of 15: it causes its violations with WebSockets |
| `webcodecs/videoFrame-construction.any.html`, "Test we can construct a VideoFrame from a `<video>`" | Chance | Passes, or the frame is 300 pixels wide instead of 320 |
| `websockets/stream/tentative/write.any.*`, "a write that was incomplete at close time should reject" | Chance | Passes if the server's close comes before the 8 MiB are taken |
| Other WebSocket tests | Chance | Some fail or time out |
| `css/selectors/invalidation`, five tests of `:has()` | Order | Pass right after a start, so also alone, and fail once `testharnessreport.js` comes from the cache |
| `fetch/api/credentials/cookies.any.*` | Order | 2 of 7 pass after `fetch/api/cors/cors-expose-star.sub.any.js`, which leaves the nameless cookie `X` |
| `html/semantics/document-metadata/the-style-element/no-browsing-context-import.html` | Order | Passes or times out |
| `websockets/stream/tentative/close.any.worker.html` and `write.any.worker.html` | Order | None pass right after the variant in a shared worker, whose WebSockets still count (see below) |
| `websockets/stream/tentative/close.any.*` | Limit | Time out at the fifth stream: the earlier ones stay open, and a page's process has at most four WebSockets |
| `html/semantics/forms/the-select-element/options-length-too-large.html` | Stall | WebKit takes longer to place its 100,000 options than the runner waits |
| `mathml/relations/html5-tree/a-rel-policy.html` and `href-navigation.html` | Stall | MathML links with `_blank` |
| `fs/FileSystemObserver.https.tentative.any.html`, `html/browsers/browsing-the-web/navigating-across-documents/form-submit-and-window-stop.html`, `html/browsers/the-window-object/open-close/declarative-windowfeatures.tentative.html`, `html/syntax/parsing/foster-parenting-moved-table.window.html` | Stall | |
| `custom-elements/registries/adoption-before-upgrade.window.html`, `dom/xpath-evaluation-detached-nodes.html`, `html/syntax/parsing/adoption-agency-reparenting-shadow-cycle.html` and `custom-element-reparenting-shadow-cycle.html` | Crash | Faults of WebKit 2.54.4, the last two where its parser moves nodes across shadow trees in a cycle |
| `html/dom/aria-attribute-reflection.html` | Conflict | 28 of 41 pass: it wants null for a missing attribute, where `aria-attribute-reflection-enumerated.tentative.html`, with 1,731 of 1,761, wants its default, such as `"false"` |

The baseline is out of date for four tests: `iframe-allow.html` in
`the-iframe-element` passes and crashed in it by chance,
`fetch-canvas-tainting-video.https.html` and
`fetch-canvas-tainting-video-cache.https.html` pass 34 of 40, and
`canPlayType.html` passes 46 of 60 instead of 51, as SOS2 does not claim to
play `video/ogg`.

## Results

<!-- wpt-results: begin (tests/wpt/run.py run --update) -->

2026-12-18, x64, WPT 742664426f10 (merge_pr_65919): 18499 tests, 18108 OK, 274 TIMEOUT, 111 ERROR, 6 CRASH; 474875 of 490501 subtests pass (96.8%).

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
