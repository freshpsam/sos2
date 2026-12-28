"""A web-platform-test's results in an SOS2 run (tests/wpt/run.py), which
testharnessreport.js posts: recorded for the test in flight. A report that
comes after the runner gave the test up is dropped."""
import wpt_state


def main(request, response):
    headers = [("Access-Control-Allow-Origin", "*"), ("Cache-Control", "no-store")]
    if request.method != "POST":
        return 405, headers, b""
    with wpt_state.locked() as run:
        recorded = wpt_state.record_report(run, request.body)
    return (204 if recorded else 400), headers, b""
