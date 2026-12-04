"""The browser's next web-platform-test in an SOS2 run (tools/wpt.py): a
redirect to it, or to done.html once every test has run. Results may come
with the request, a form's "results" field, from a test whose policy kept
testharnessreport.js from posting them to result.py. A test the browser was
sent to and comes back from without results ends as CRASH when the request
is SOS2 opening the page again (?start: sos2.open after the page closed),
else as ERROR."""
import os
import sys

if os.path.dirname(__file__) not in sys.path:
    sys.path.insert(0, os.path.dirname(__file__))
import wpt_state  # noqa: E402


def main(request, response):
    with wpt_state.locked(os.environ["SOS2_WPT_RUN"]) as run:
        if request.method == "POST" and b"results" in request.POST:
            wpt_state.record_report(run, request.POST.first(b"results"))
        if run.inflight and b"start" in request.GET:
            run.record("CRASH", "the page closed; SOS2 opened the runner again")
        elif run.inflight:
            run.record("ERROR", "the page left the test without the harness's results")
        test = run.advance()
    # This shard's server, on its own port: web-platform.test, or its www
    # subdomain for a test flagged www.
    host = "www.web-platform.test" if test and test.get("www") else "web-platform.test"
    location = "http://%s:%d%s" % (host, request.url_parts.port,
                                   "/sos2/done.html" if test is None else test["test"])
    return 303, [("Location", location), ("Cache-Control", "no-store")], b""
