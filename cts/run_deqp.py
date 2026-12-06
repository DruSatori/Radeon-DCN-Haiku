#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Run deqp-vk over a case list, one process at a time, resuming after crashes and hangs.

usage: run_deqp.py <deqp-vk> <caselist> <outdir> [timeout_s] [extra deqp args...]

deqp-vk runs from its own directory (it loads vulkan-data relative to it). A test that exits the
process before printing its status is a Crash, one with no status within timeout_s is a Timeout
(the process is killed); either way the run resumes with the next case. --deqp-terminate-on-device-lost
makes a lost device end the process, so the next case gets a fresh device.
Writes <outdir>/results.txt ("<case> <status> <detail>") and prints the counts.
"""
import collections, os, queue, subprocess, sys, threading, time

def reader(pipe, q):
    for line in iter(pipe.readline, ""):
        q.put(line)
    q.put(None)

def main():
    exe, caselist, outdir = os.path.abspath(sys.argv[1]), sys.argv[2], sys.argv[3]
    timeout = float(sys.argv[4]) if len(sys.argv) > 4 else 60.0
    extra = sys.argv[5:]
    os.makedirs(outdir, exist_ok=True)
    cases = [l.split()[-1] for l in open(caselist) if l.strip()]
    res_path = os.path.join(outdir, "results.txt")
    done = {}
    if os.path.exists(res_path):  # resume an interrupted run
        for l in open(res_path):
            p = l.split(" ", 2)
            if len(p) >= 2:
                done[p[0]] = p[1]
    res = open(res_path, "a")
    todo = [c for c in cases if c not in done]
    run = 0
    while todo:
        run += 1
        lst = os.path.join(outdir, "batch.txt")
        with open(lst, "w") as f:
            f.write("\n".join(todo) + "\n")
        cmd = [exe, "--deqp-caselist-file=" + os.path.abspath(lst),
               "--deqp-log-filename=" + os.path.abspath(os.path.join(outdir, "run%04d.qpa" % run)),
               "--deqp-log-images=disable", "--deqp-log-shader-sources=disable",
               "--deqp-terminate-on-device-lost=enable"] + extra
        p = subprocess.Popen(cmd, cwd=os.path.dirname(exe), stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, errors="replace")
        q = queue.Queue()
        threading.Thread(target=reader, args=(p.stdout, q), daemon=True).start()
        log = open(os.path.join(outdir, "stdout.log"), "a")
        cur, started, finished = None, time.time(), set()
        while True:
            try:
                line = q.get(timeout=1)
            except queue.Empty:
                if cur and time.time() - started > timeout:
                    p.kill()
                    res.write("%s Timeout no status after %.0f s\n" % (cur, timeout)); res.flush()
                    finished.add(cur); cur = None
                continue
            if line is None:
                break
            log.write(line)
            if line.startswith("Test case '"):
                cur, started = line[len("Test case '"):].split("'")[0], time.time()
            elif cur and line.startswith("  ") and " (" in line:
                status, detail = line.strip().split(" ", 1)
                res.write("%s %s %s\n" % (cur, status, detail)); res.flush()
                finished.add(cur); cur = None
        rc = p.wait()
        if cur:  # the process died inside a test
            res.write("%s Crash exit %d\n" % (cur, rc)); res.flush()
            finished.add(cur)
        log.close()
        rest = [c for c in todo if c not in finished]
        if len(rest) == len(todo):  # no progress: the harness itself is broken
            print("no progress (exit %d), stopping; see stdout.log" % rc); break
        todo = rest
    res.close()
    counts = collections.Counter(l.split(" ", 2)[1] for l in open(res_path) if " " in l)
    print("%s: %d cases, %d processes: %s" % (outdir, len(cases), run,
          ", ".join("%s %d" % kv for kv in sorted(counts.items()))))

if __name__ == "__main__":
    main()
