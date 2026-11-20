#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Static stack depth of the add-on (plan P1c 5.3 step 1).

  stackdepth.py BUILDDIR [--roots NAME,...] [--max-frame BYTES] [--dml-max BYTES]

Reads every gcc -fstack-usage (.su) and -fcallgraph-info=su (.ci) file under
BUILDDIR and reports:
  - the largest frames, and every "dynamic" (unbounded) frame;
  - per root, the worst static call chain (a LOWER bound: DC calls through
    function-pointer tables, which .ci shows as __indirect_call);
  - an indirect-call estimate: each indirect call on a path may land in any
    function that has no static caller (the table targets), at most
    --indirect-hops times per path. This is an estimate, not a bound.
Fails (exit 1) if a DML frame exceeds --dml-max (default 2560, plan 5.3) or
any frame exceeds --max-frame (default 4096).
"""
import argparse
import os
import re
import sys
from collections import defaultdict

NODE = re.compile(r'node: \{ title: "([^"]+)" label: "([^"]*)"')
EDGE = re.compile(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"')
BYTES = re.compile(r'\\n(\d+) bytes \(([^)]*)\)')
INDIRECT = '__indirect_call'
DEFAULT_ROOTS = ['dc_create', 'dc_hardware_init', 'dc_commit_streams', 'dc_link_detect',
                 'dcn314_validate_bandwidth', 'dc_update_planes_and_stream']


def short(name):
    # static functions are titled "/abs/path/file.c:fn"; keep "file.c:fn"
    return name.rsplit('/', 1)[-1]


def load(build):
    frame, kind, where, edges = {}, {}, {}, defaultdict(set)
    for d, _, files in os.walk(build):
        for n in files:
            if not n.endswith('.ci'):
                continue
            with open(os.path.join(d, n), errors='replace') as f:
                text = f.read()
            for title, label in NODE.findall(text):
                title = short(title)
                m = BYTES.search(label)
                if m:
                    # static functions can repeat across files: keep the largest
                    if int(m.group(1)) >= frame.get(title, -1):
                        frame[title] = int(m.group(1))
                        kind[title] = m.group(2)
                        where[title] = label.split('\\n')[1] if '\\n' in label else ''
            for s, t in EDGE.findall(text):
                edges[short(s)].add(short(t))
    return frame, kind, where, edges


def worst(frame, edges, roots, indirect_targets, hops):
    memo = {}

    def go(fn, h, stack):
        key = (fn, h)
        if key in memo:
            return memo[key]
        if fn in stack:			# recursion: counted once, reported
            return (0, [fn + ' (recursion)'])
        stack.add(fn)
        best = (0, [])
        for t in edges.get(fn, ()):
            if t == INDIRECT:
                if h > 0:
                    for it in indirect_targets:
                        c = go(it, h - 1, stack)
                        if c[0] > best[0]:
                            best = (c[0], ['<indirect>'] + c[1])
                continue
            c = go(t, h, stack)
            if c[0] > best[0]:
                best = c
        stack.discard(fn)
        r = (frame.get(fn, 0) + best[0], [fn] + best[1])
        memo[key] = r
        return r

    return {r: go(r, hops, set()) for r in roots}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('--roots', default=','.join(DEFAULT_ROOTS))
    ap.add_argument('--max-frame', type=int, default=4096)
    ap.add_argument('--dml-max', type=int, default=2560)
    ap.add_argument('--indirect-hops', type=int, default=2)
    a = ap.parse_args()
    frame, kind, where, edges = load(a.build)
    if not frame:
        sys.exit('stackdepth: no .ci files under ' + a.build)
    bad = 0
    print('stackdepth: %d functions with frames, %d call edges, %d indirect call sites'
          % (len(frame), sum(len(v) for v in edges.values()),
             sum(1 for v in edges.values() if INDIRECT in v)))
    print('largest frames:')
    for fn in sorted(frame, key=frame.get, reverse=True)[:12]:
        print('  %6d  %-14s %s  %s' % (frame[fn], kind[fn], fn, os.path.basename(where[fn])))
    dyn = [fn for fn in frame if 'dynamic' in kind[fn] and 'bounded' not in kind[fn]]
    print('unbounded dynamic frames: %d %s' % (len(dyn), ' '.join(sorted(dyn))))
    for fn, b in frame.items():
        dml = '/dc/dml/' in where[fn]
        if b > a.max_frame or (dml and b > a.dml_max):
            print('FAIL frame %s %d bytes (%s)' % (fn, b, where[fn]))
            bad += 1
    called = set(t for v in edges.values() for t in v)
    indirect_targets = [fn for fn in frame if fn not in called]
    roots = [r for r in a.roots.split(',') if r]
    print('static worst chains (lower bound, indirect calls ignored):')
    for r, (b, path) in worst(frame, edges, roots, [], 0).items():
        print('  %-30s %6d bytes, depth %d: %s' % (r, b, len(path), ' > '.join(path)))
    print('with up to %d indirect hops into %d uncalled functions (estimate):'
          % (a.indirect_hops, len(indirect_targets)))
    for r, (b, path) in worst(frame, edges, roots, indirect_targets, a.indirect_hops).items():
        print('  %-30s %6d bytes, depth %d: %s' % (r, b, len(path), ' > '.join(path)))
    print('stackdepth: %s' % ('FAIL' if bad else 'PASS'))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
