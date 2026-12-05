#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Vendor the measured Linux DC/DMUB subset into upstream/ (plan P1c section 2).

  extract_upstream.py --linux TREE            copy every file in upstream/MANIFEST.txt
                                              from TREE into upstream/linux/, verify sha256
  extract_upstream.py --linux TREE --regen    recompute the closure first: gcc -M -MG over
                                              tools/dc_sources.txt with the build's defines and
                                              include dirs (shim first), then rewrite
                                              upstream/MANIFEST.txt and tools/MANIFEST.regs.sha256
  extract_upstream.py --check                 verify upstream/ against MANIFEST.txt only

Generated register headers (asic_reg/, *_ip_offset.h) are never vendored; they go to
tools/MANIFEST.regs.sha256 and are fetched at configure time (tools/fetch_regs.py).
Files listed in upstream/EXCLUDED.txt are never vendored (licence).
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UP = os.path.join(ROOT, 'upstream')
MANIFEST = os.path.join(UP, 'MANIFEST.txt')
REGS = os.path.join(ROOT, 'tools', 'MANIFEST.regs.sha256')
EXCLUDED = os.path.join(UP, 'EXCLUDED.txt')
REG_RX = re.compile(r'(/asic_reg/|amd/include/[a-z0-9_]+_offset\.h$)')
# The only headers taken from the Linux include/ tree (everything else under
# <linux/...>, <drm/...>, <asm/...> is the clean-room shim in shim/include).
VENDOR_INCLUDES = ['include/drm/display/drm_dp.h', 'include/drm/display/drm_dp_helper.h',
                   'include/drm/display/drm_dsc.h', 'include/drm/display/drm_dsc_helper.h',
                   'include/drm/amd_asic_type.h',
                   'include/uapi/drm/amdgpu_drm.h']   # GPU3D_AMDGPU_INFO structs (3D-KERNEL-INTERFACE D2)


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def lines(path):
    with open(path) as f:
        return [l.split('#')[0].strip() for l in f if l.split('#')[0].strip()]


def read_manifest(path):
    out = {}
    for l in lines(path):
        h, p = l.split(None, 1)
        out[p] = h
    return out


def write_manifest(path, entries, header):
    with open(path, 'w', newline='\n') as f:
        f.write(header)
        for p in sorted(entries):
            f.write('%s  %s\n' % (entries[p], p))


def defines():
    # keep in sync with dc_defs in meson.build
    return ['-D__KERNEL__', '-DCONFIG_DRM_AMD_DC_FP=1', '-DCONFIG_DRM_AMD_DC_DCE=1',
            '-DCONFIG_X86=1', '-DCONFIG_X86_64=1', '-DCONFIG_64BIT=1',
            '-DBUILD_FEATURE_TIMING_SYNC=0', '-D__LITTLE_ENDIAN=1234',
            '-D__x86_64__=1', '-U__aarch64__']


def regen(tree, gcc):
    excluded = set(lines(EXCLUDED))
    incs = ['-I' + os.path.join(ROOT, 'shim', 'include'),
            '-I' + os.path.join(ROOT, 'overlay', 'include')]
    incs += ['-I' + os.path.join(tree, d) for d in lines(os.path.join(ROOT, 'tools', 'dc_include_dirs.txt'))]
    tmp = tempfile.mkdtemp()
    for p in VENDOR_INCLUDES:
        os.makedirs(os.path.dirname(os.path.join(tmp, p)), exist_ok=True)
        os.symlink(os.path.realpath(os.path.join(tree, p)), os.path.join(tmp, p))
    incs += ['-I' + os.path.join(tmp, 'include')]
    tree_abs = os.path.realpath(tree) + os.sep
    deps = set(VENDOR_INCLUDES)
    for src in lines(os.path.join(ROOT, 'tools', 'dc_sources.txt')):
        deps.add(src)
        full = os.path.join(tree, src)
        cmd = [gcc, '-M', '-MG', '-nostdinc', '-std=gnu11', '-include', 'linux/kconfig.h'] + defines() + incs + [full]
        r = subprocess.run(cmd, cwd=os.path.dirname(full), capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit('gcc -M failed for %s:\n%s' % (src, r.stderr))
        for tok in r.stdout.replace('\\\n', ' ').split()[1:]:
            p = os.path.realpath(os.path.join(os.path.dirname(full), tok))
            # -MG reports missing (shim-provided) headers as if generated: skip them
            if p.startswith(tree_abs) and os.path.isfile(p):
                deps.add(p[len(tree_abs):].replace(os.sep, '/'))
    shutil.rmtree(tmp)
    deps -= excluded
    regs = {p: sha256(os.path.join(tree, p)) for p in deps if REG_RX.search(p)}
    vend = {p: sha256(os.path.join(tree, p)) for p in deps if not REG_RX.search(p)}
    return vend, regs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--linux', help='Linux source tree at the pinned commit (UPSTREAM.md)')
    ap.add_argument('--regen', action='store_true')
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--gcc', default='gcc')
    a = ap.parse_args()

    if a.check:
        bad = 0
        m = read_manifest(MANIFEST)
        for p, h in m.items():
            f = os.path.join(UP, 'linux', p)
            if not os.path.exists(f) or sha256(f) != h:
                print('MISMATCH', p)
                bad += 1
        have = set()
        for d, _, fs in os.walk(os.path.join(UP, 'linux')):
            for n in fs:
                have.add(os.path.relpath(os.path.join(d, n), os.path.join(UP, 'linux')).replace(os.sep, '/'))
        for p in sorted(have - set(m)):
            print('NOT IN MANIFEST', p)
            bad += 1
        print('upstream check: %d files, %d problem(s)' % (len(m), bad))
        sys.exit(1 if bad else 0)

    if not a.linux:
        ap.error('--linux is required')
    if a.regen:
        vend, regs = regen(a.linux, a.gcc)
        hdr = '# sha256  path (relative to the Linux tree); generated by tools/extract_upstream.py --regen\n'
        write_manifest(MANIFEST, vend, hdr)
        write_manifest(REGS, regs, hdr.replace('--regen', '--regen (register headers, fetched, not vendored)'))
        print('closure: %d vendored files, %d register headers' % (len(vend), len(regs)))

    m = read_manifest(MANIFEST)
    dst_root = os.path.join(UP, 'linux')
    shutil.rmtree(dst_root, ignore_errors=True)
    for p, h in sorted(m.items()):
        src = os.path.join(a.linux, p)
        if sha256(src) != h:
            sys.exit('hash mismatch in the Linux tree: %s (wrong commit?)' % p)
        dst = os.path.join(dst_root, p)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(src, dst)
    print('copied %d files into %s' % (len(m), dst_root))


if __name__ == '__main__':
    main()
