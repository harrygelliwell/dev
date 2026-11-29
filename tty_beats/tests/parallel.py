"""Runs all tests in parallel shards (every test has its own tbd, so they are independent); each result is printed as it comes.
Usage: parallel.py [jobs]  (default: number of CPUs). Run from the tests directory."""
import os
import subprocess
import sys
import threading
import time
import unittest


def ids(suite):
    for t in suite:
        if isinstance(t, unittest.TestSuite):
            yield from ids(t)
        else:
            yield t.id()


jobs = int(sys.argv[1]) if len(sys.argv) > 1 else os.cpu_count()
names = sorted(ids(unittest.defaultTestLoader.discover(".", top_level_dir=".")))
shards = [s for s in (names[i::jobs] for i in range(jobs)) if s]
lock = threading.Lock()
done, bad, outputs = 0, [], []


def run(shard):
    global done
    p = subprocess.Popen([sys.executable, "-m", "unittest", "-v", *shard], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    lines = []
    for line in p.stdout:
        lines.append(line)
        word = line.rstrip().rsplit(" ", 1)[-1]
        if " ... " in line and word in ("ok", "FAIL", "ERROR") or word.startswith("skipped"):
            with lock:
                done += 1
                if word in ("FAIL", "ERROR"):
                    bad.append(line.split(" ... ")[0])
                print(f"[{done:>{len(str(len(names)))}}/{len(names)}] {line.rstrip()}", flush=True)
    p.wait()
    with lock:
        outputs.append((p.returncode, "".join(lines)))


start = time.time()
threads = [threading.Thread(target=run, args=(s,)) for s in shards]
for t in threads:
    t.start()
for t in threads:
    t.join()
for code, out in outputs:
    if code:
        print(out[out.find("=" * 70):] if "=" * 70 in out else out)
print(f"{len(names)} tests in {len(shards)} shards, {time.time() - start:.0f} s: {'FAILED: ' + ', '.join(bad) if bad else 'OK'}")
sys.exit(bool(bad) or any(c for c, _ in outputs))
