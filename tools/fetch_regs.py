#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Fetch the generated AMD register headers DC compiles against (plan P1c 2.1).

  fetch_regs.py DEST [--linux TREE]

Every file listed in tools/MANIFEST.regs.sha256 ends up at DEST/<path>,
verified by sha256 (the same "unmodified upstream" guarantee as upstream/).
With --linux, files are copied from a local tree at the pinned commit
(offline); otherwise a blob-less sparse clone of the pinned commit is made
from kernel.org (UPSTREAM.md) and only these paths are checked out.
A no-op when DEST already matches.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(ROOT, 'tools', 'MANIFEST.regs.sha256')
REPO = 'https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git'
COMMIT = '65e4fd942f72a9dba0e4e257290c4fa1aa756854'	# keep in sync with UPSTREAM.md


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def manifest():
    out = {}
    with open(MANIFEST) as f:
        for l in f:
            l = l.split('#')[0].strip()
            if l:
                h, p = l.split(None, 1)
                out[p] = h
    return out


def bad_files(dest, m):
    return [p for p, h in m.items()
            if not os.path.isfile(os.path.join(dest, p)) or sha256(os.path.join(dest, p)) != h]


def clone(paths):
    tmp = tempfile.mkdtemp(prefix='rdcn-regs-')
    git = ['git', '-C', tmp]
    subprocess.run(['git', 'init', '-q', tmp], check=True)
    subprocess.run(git + ['remote', 'add', 'origin', REPO], check=True)
    subprocess.run(git + ['config', 'core.sparseCheckout', 'true'], check=True)
    with open(os.path.join(tmp, '.git', 'info', 'sparse-checkout'), 'w') as f:
        f.write('\n'.join('/' + p for p in paths) + '\n')
    subprocess.run(git + ['fetch', '-q', '--depth', '1', '--filter=blob:none', 'origin', COMMIT],
                   check=True)
    subprocess.run(git + ['checkout', '-q', 'FETCH_HEAD'], check=True)
    return tmp


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dest')
    ap.add_argument('--linux', help='local Linux tree at the pinned commit')
    a = ap.parse_args()
    m = manifest()
    todo = bad_files(a.dest, m)
    if not todo:
        print('fetch_regs: %d headers present and verified' % len(m))
        return
    src = a.linux or clone(todo)
    try:
        for p in todo:
            d = os.path.join(a.dest, p)
            os.makedirs(os.path.dirname(d), exist_ok=True)
            shutil.copyfile(os.path.join(src, p), d)
    finally:
        if not a.linux:
            shutil.rmtree(src, ignore_errors=True)
    still = bad_files(a.dest, m)
    if still:
        sys.exit('fetch_regs: hash mismatch: ' + ', '.join(still))
    print('fetch_regs: %d headers fetched, %d verified' % (len(todo), len(m)))


if __name__ == '__main__':
    main()
