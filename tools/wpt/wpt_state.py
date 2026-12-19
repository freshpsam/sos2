"""The state of a web-platform-tests run (tools/wpt.py, docs/wpt.md), which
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
import time

HARNESS = ("OK", "ERROR", "TIMEOUT", "PRECONDITION_FAILED")
SUBTEST = ("PASS", "FAIL", "TIMEOUT", "NOTRUN", "PRECONDITION_FAILED")
_QUEUE_CACHE = {}


def _load_queue(path):
    stat = os.stat(path)
    key = os.path.realpath(path)
    cached = _QUEUE_CACHE.get(key)
    if cached and cached[0] == (stat.st_mtime_ns, stat.st_size):
        return cached[1]
    with open(path) as f:
        tests = json.load(f)
    _QUEUE_CACHE[key] = ((stat.st_mtime_ns, stat.st_size), tests)
    return tests


class Run:
    def __init__(self, directory):
        self.directory = directory
        with open(self._path("state.json")) as f:
            state = json.load(f)
        self.next = state["next"]
        self.total = state["total"]
        self.inflight = state["inflight"]
        self.started = state["started"]
        self.changed = state["changed"]

    def _path(self, name):
        return os.path.join(self.directory, name)

    def save(self):
        self.changed = time.time()
        temporary = self._path("state.json.partial")
        with open(temporary, "w") as f:
            json.dump({"next": self.next, "total": self.total, "inflight": self.inflight,
                       "started": self.started, "changed": self.changed}, f)
        os.replace(temporary, self._path("state.json"))

    def record(self, status, message=None, subtests=()):
        """The test in flight ends with this result."""
        test = self.inflight
        result = {"test": test["test"], "status": status, "message": message,
                  "subtests": list(subtests), "duration": round(time.time() - test["since"], 3)}
        with open(self._path("results.jsonl"), "a+b") as f:
            # A line a stopped run left half written ends here; this one
            # starts a line of its own.
            f.seek(0, os.SEEK_END)
            if f.tell():
                f.seek(-1, os.SEEK_END)
                if f.read(1) != b"\n":
                    f.write(b"\n")
            f.write(json.dumps(result).encode() + b"\n")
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
        tests = _load_queue(self._path("queue.json"))
        self.inflight = dict(tests[self.next], since=time.time())
        self.next += 1
        self.save()
        return self.inflight


@contextlib.contextmanager
def locked(directory):
    """The run's state, held under its lock until the block ends."""
    with open(os.path.join(directory, "lock"), "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            yield Run(directory)
        finally:
            fcntl.flock(lock, fcntl.LOCK_UN)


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
    os.makedirs(directory, exist_ok=True)
    queue_path = os.path.join(directory, "queue.json")
    with open(queue_path, "w") as f:
        json.dump(tests, f)
    _QUEUE_CACHE.pop(os.path.realpath(queue_path), None)
    with open(os.path.join(directory, "results.jsonl"), "w"):
        pass
    now = time.time()
    with open(os.path.join(directory, "state.json"), "w") as f:
        json.dump({"next": 0, "total": len(tests), "inflight": None, "started": now,
                   "changed": now}, f)


def results(directory):
    """The results so far, the last for each test. A line a stopped run left
    half written is skipped."""
    found = {}
    with open(os.path.join(directory, "results.jsonl")) as f:
        for line in f:
            if line.strip():
                try:
                    result = json.loads(line)
                except json.JSONDecodeError:
                    continue
                found[result["test"]] = result
    return found
