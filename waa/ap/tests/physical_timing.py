"""Common machine-disturbance and verdict policy for the WAA test lane."""

from contextlib import contextmanager
import operator
import os
from pathlib import Path
import threading
import time


COMPARISONS = {operator.lt: "<", operator.le: "<=", operator.gt: ">", operator.ge: ">=", operator.eq: "=="}
DISTURBANCE_NS = 8_000_000
STALL_SECONDS = 120
_reported_missing = set()


def missing(source):
    if source not in _reported_missing:
        print(f"PHYSICAL unavailable {source}", flush=True)
        _reported_missing.add(source)


def steal_ticks():
    try:
        return int(Path("/proc/stat").read_text().splitlines()[0].split()[8])
    except (OSError, IndexError, ValueError):
        return None


def throttle_ns():
    # In a private cgroup namespace /sys/fs/cgroup is already the test's
    # cgroup. In a visible hierarchy select the current process's cgroup.
    try:
        path = next(line[3:] for line in Path("/proc/self/cgroup").read_text().splitlines()
                    if line.startswith("0::"))
        root = Path("/sys/fs/cgroup")
        stats = root / path.lstrip("/") / "cpu.stat"
        if not stats.exists():
            stats = root / "cpu.stat"
        return int(dict(line.split() for line in stats.read_text().splitlines())["throttled_usec"]) * 1000
    except (OSError, StopIteration, KeyError, ValueError):
        return None


class Watch:
    """Sample driver and descendant threads, including qemu-user host threads."""

    def __init__(self):
        self.quit = threading.Event()
        self.worst = 0
        self.waits = {}
        self.continued = False
        self.running = set()
        self.root = os.getpid()
        self.threads = ()

    def sample(self):
        pending = [self.root]
        seen = set()
        observers = {str(thread.native_id) for thread in self.threads}
        while pending:
            pid = pending.pop()
            if pid in seen:
                continue
            seen.add(pid)
            if pid != self.root:
                try:
                    event = os.waitid(os.P_PID, pid, os.WCONTINUED | os.WNOHANG)
                    self.continued |= event is not None
                except ChildProcessError:
                    pass  # qemu/PRoot descendants are observed via /proc state
            try:
                tasks = list(Path(f"/proc/{pid}/task").iterdir())
            except OSError:
                continue
            for task in tasks:
                # The observers do not feed or consume product work. The
                # canary reports its own wake lateness through its clock.
                if pid == self.root and task.name in observers:
                    continue
                try:
                    fields = (task / "stat").read_text().rsplit(") ", 1)[1].split()
                    key = (task.name, fields[19])
                    if fields[0] == "T":
                        self.continued |= key in self.running
                    else:
                        self.running.add(key)
                    delay = int((task / "schedstat").read_text().split()[1])
                    initial, _ = self.waits.get(key, (delay if pid == self.root else 0, delay))
                    self.waits[key] = (initial, delay)
                except (OSError, IndexError, ValueError):
                    pass
                try:
                    pending.extend(map(int, (task / "children").read_text().split()))
                except (OSError, ValueError):
                    pass

    def canary(self):
        period = 1_000_000
        while not self.quit.is_set():
            now = time.monotonic_ns()
            if self.quit.wait(period / 1e9):
                return
            self.worst = max(self.worst, time.monotonic_ns() - now - period)

    def sampler(self):
        while not self.quit.wait(.005):
            self.sample()

    def __enter__(self):
        self.steal_before = steal_ticks()
        self.throttle_before = throttle_ns()
        self.sample()
        self.continued = False
        # Existing long-lived threads need a start-of-window baseline.
        self.waits = {key: (now, now) for key, (_, now) in self.waits.items()}
        self.threads = [threading.Thread(target=task) for task in (self.canary, self.sampler)]
        for thread in self.threads:
            thread.start()
        return self

    def __exit__(self, *_):
        self.quit.set()
        for thread in self.threads:
            thread.join()
        self.sample()
        self.steal_after = steal_ticks()
        self.throttle_after = throttle_ns()

    def disturbance(self):
        delays = ((end - begin, tid) for (tid, _), (begin, end) in self.waits.items())
        waits, tid = max(delays, default=(None, None))
        reasons = []
        if waits is None:
            missing("/proc task schedstat")
        elif waits > DISTURBANCE_NS:
            reasons.append(f"run-queue={waits / 1e6:.1f}ms tid={tid}")
        if self.continued:
            reasons.append("process stopped")
        if self.worst > DISTURBANCE_NS:
            reasons.append(f"canary={self.worst / 1e6:.1f}ms")
        for name, before, after in (
                ("guest steal", self.steal_before, self.steal_after),
                ("cgroup throttling", self.throttle_before, self.throttle_after)):
            if before is None or after is None:
                missing(name)
            elif after > before:
                reasons.append(f"{name} +{after - before}")
        return ", ".join(reasons)


class Attempt:
    def __init__(self, number, lane):
        self.number = number
        self.lane = lane
        self.failures = []

    @contextmanager
    def watch(self):
        if self.lane:
            with Watch() as watch:
                yield watch
            # Report unavailable sources even when the score passed.
            watch.disturbance()
        else:
            yield None

    def disturbance(self, watch):
        return watch.disturbance() if watch is not None else ""

    def score(self, what, value, limit, compare, *, watch=None, detail=""):
        verdict = compare(value, limit)
        measured = f"{what} {value:.6g} {COMPARISONS[compare]} {limit:.6g}"
        if detail:
            measured += f" ({detail})"
        if not self.lane:
            word = "ok" if verdict else "not-judged"
            print(f"PHYSICAL {word} {measured} (shared mode; the physical lane judges)", flush=True)
        elif verdict:
            print(f"PHYSICAL ok {measured}", flush=True)
        else:
            self.failures.append((what, measured, watch))


def physical_attempts(measure):
    lane = os.environ.get("MX5_PHYSICAL_LANE") == "1"
    for number in range(1, 4 if lane else 2):
        attempt = Attempt(number, lane)
        measure(attempt)
        if not attempt.failures:
            return
        failures = [(what, measured, attempt.disturbance(watch)) for what, measured, watch in attempt.failures]
        for _, measured, disturbance in failures:
            if not disturbance:
                raise AssertionError(f"physical verdict failed: {measured}")
        for _, measured, disturbance in failures:
            print(f"PHYSICAL retry {number}/3 {measured}: {disturbance}", flush=True)
    names = ", ".join(dict.fromkeys(what for what, _, _ in attempt.failures))
    raise AssertionError(f"physical verdict undecided on all three attempts: {names}")
