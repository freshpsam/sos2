"""A web-platform-test's results in an SOS2 run (tools/wpt.py), which
testharnessreport.js posts: recorded for the test in flight. A report that
comes after the runner gave the test up is dropped."""
import os
import sys

if os.path.dirname(__file__) not in sys.path:
    sys.path.insert(0, os.path.dirname(__file__))
import wpt_state  # noqa: E402


def main(request, response):
    headers = [("Access-Control-Allow-Origin", "*"), ("Cache-Control", "no-store")]
    if request.method != "POST":
        return 405, headers, b""
    with wpt_state.locked(os.environ["SOS2_WPT_RUN"]) as run:
        recorded = wpt_state.record_report(run, request.body)
    return (204 if recorded else 400), headers, b""
