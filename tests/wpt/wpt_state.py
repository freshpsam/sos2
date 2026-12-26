"""The state of a web-platform-tests run (tests/wpt/run.py, docs/wpt.md), which
the runner and the server's handlers (next.py, result.py, back.py) share
through files in the run's directory, under one lock:

  queue.json     the tests in order: {"test": URL path, "timeout": seconds,
                 "www": true for one WPT runs on its www subdomain, and
                 "https": true for one it runs over TLS}, read only to hand
                 the next one out
  state.json     where the run stands: the next test's index, the number of
                 tests, the test the browser was sent to and has not
                 reported yet, with the time, and when the run started and
                 last changed
  results.jsonl  a result a line: the test, its harness status and message,
                 its subtests' names, statuses and messages, and how long it took

Statuses are wptreport's: the harness's OK, ERROR, TIMEOUT or
PRECONDITION_FAILED, or CRASH when SOS2 stopped (the runner's watchdog); a
subtest's PASS, FAIL, TIMEOUT, NOTRUN or PRECONDITION_FAILED."""
import contextlib
import fcntl
import json
import os
from pathlib import Path
import time

HARNESS = ("OK", "ERROR", "TIMEOUT", "PRECONDITION_FAILED")
SUBTEST = ("PASS", "FAIL", "TIMEOUT", "NOTRUN", "PRECONDITION_FAILED")


class Run:
    """Where a run stands, as state.json keeps it."""

    def __init__(self, directory, total, next=0, inflight=None, started=None, changed=None):
        self.directory, self.total, self.next, self.inflight = directory, total, next, inflight
        self.started, self.changed = started or time.time(), changed

    def save(self):
        self.changed = time.time()
        state = {name: value for name, value in vars(self).items() if name != "directory"}
        temporary = self.directory / "state.json.partial"
        temporary.write_text(json.dumps(state))
        temporary.replace(self.directory / "state.json")

    def record(self, status, message=None, subtests=()):
        """The test in flight ends with this result."""
        test = self.inflight
        result = {"test": test["test"], "status": status, "message": message,
                  "subtests": list(subtests), "duration": round(time.time() - test["since"], 3)}
        with open(self.directory / "results.jsonl", "a") as f:
            # The newline first: a line a stopped run left half written ends here.
            f.write("\n" + json.dumps(result))
        self.inflight = None
        self.save()

    def requeue(self):
        """The test in flight back in the queue, as a resumed run finds it:
        it runs again."""
        if self.inflight:
            self.inflight = None
            self.next -= 1
            self.save()

    def advance(self):
        """The next test's queue entry, now in flight; None once every test
        has run."""
        if self.next >= self.total:
            self.save()
            return None
        queue = json.loads((self.directory / "queue.json").read_text())
        self.inflight = dict(queue[self.next], since=time.time())
        self.next += 1
        self.save()
        return self.inflight


@contextlib.contextmanager
def locked(directory=None):
    """The state of a run, by default the server's own, held under its lock until the block ends."""
    directory = Path(directory or os.environ["SOS2_WPT_RUN"])
    with open(directory / "lock", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield Run(directory, **json.loads((directory / "state.json").read_text()))


def _name(table, value):
    return table[value] if isinstance(value, int) and 0 <= value < len(table) else "ERROR"


def _text(value):
    return None if value is None else str(value)


def record_report(run, body):
    """The test in flight ends with the results testharnessreport.js sent:
    True, or False for a report that is not one."""
    try:
        report = json.loads(body)
        status = _name(HARNESS, report["status"])
        subtests = [{"name": _text(t["name"]), "status": _name(SUBTEST, t["status"]),
                     "message": _text(t.get("message"))} for t in report["subtests"]]
    except (ValueError, KeyError, TypeError):
        return False
    if run.inflight:
        run.record(status, _text(report.get("message")), subtests)
    return True


def start(directory, tests):
    """A new run of tests (queue entries), replacing any earlier one."""
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "queue.json").write_text(json.dumps(tests))
    (directory / "results.jsonl").write_text("")
    Run(directory, len(tests)).save()


def results(directory):
    """The results so far, the last for each test. A line a stopped run left half written is skipped."""
    found = {}
    for line in (directory / "results.jsonl").read_text().splitlines():
        try:
            result = json.loads(line)
        except json.JSONDecodeError:
            continue
        found[result["test"]] = result
    return found
