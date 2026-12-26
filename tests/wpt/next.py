"""The browser's next web-platform-test in an SOS2 run (tests/wpt/run.py), which
home.html asks for: a redirect to it, or to done.html once every test has
run. A test the browser was sent to and comes back from without results
ends as CRASH when the request is SOS2 opening the page again (?start:
sos2.open after the page closed), else as ERROR."""
import wpt_state


def main(request, response):
    with wpt_state.locked() as run:
        if run.inflight and b"start" in request.GET:
            run.record("CRASH", "the page closed; SOS2 opened the runner again")
        elif run.inflight:
            run.record("ERROR", "the page left the test without the harness's results")
        test = run.advance()
    # This shard's server, on its own ports: web-platform.test, or its www
    # subdomain for a test flagged www, over TLS for one flagged https.
    host = "www.web-platform.test" if test and test.get("www") else "web-platform.test"
    scheme = "https" if test and test.get("https") else "http"
    location = "%s://%s:%d%s" % (scheme, host, request.server.config.ports[scheme][0],
                                 "/sos2/done.html" if test is None else test["test"])
    return 303, [("Location", location), ("Cache-Control", "no-store")], b""
