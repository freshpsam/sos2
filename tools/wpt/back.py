"""The way back to home.html, the first entry of the runner page's session
history, in an SOS2 run of web-platform-tests (tools/wpt.py): after each test,
a page of the runner's own, free of what the test left (listeners, pending
navigations, its quota of pushes), pushes an entry, which makes it the last,
and goes back history.length - 1 steps. With 50 entries, all a session
history keeps, home.html may have gone: the page stays, and the runner starts
SOS2 again. A POST brings the results of a test whose policy kept
testharnessreport.js from posting them to result.py, a form's "results"
field, recorded for the test in flight first."""
import os
import sys

if os.path.dirname(__file__) not in sys.path:
    sys.path.insert(0, os.path.dirname(__file__))
import wpt_state  # noqa: E402

PAGE = b"""<!doctype html>
<meta charset="utf-8">
<title>web-platform-tests runner</title>
<script>
if (history.length < 50) {
  history.pushState(null, "");
  history.go(1 - history.length);
}
</script>
"""


def main(request, response):
    if request.method == "POST" and b"results" in request.POST:
        with wpt_state.locked(os.environ["SOS2_WPT_RUN"]) as run:
            wpt_state.record_report(run, request.POST.first(b"results"))
    return 200, [("Content-Type", "text/html; charset=utf-8"), ("Cache-Control", "no-store")], PAGE
