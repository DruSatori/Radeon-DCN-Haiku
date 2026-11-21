#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Link a Haiku x86_64 kernel add-on with the Linux-targeted cross toolchain.

  link_addon.py --cc CC --objcopy OBJCOPY --kernel _KERNEL_ --glue GLUE.o
                [--roots FILE] [--user] -o OUT INPUT.a|INPUT.o...

Three things differ from a box link (makefile-engine TYPE=DRIVER) and are
fixed here so the result has the box build's ELF shape (plan 3.3 step 4):
 1. Linux gcc emits .note.GNU-stack, so ld adds a PT_GNU_STACK header the
    Haiku linker never writes: inputs are merged with `ld -r`, the note is
    removed, then the add-on is linked.
 2. Ubuntu's specs add --hash-style=gnu, --build-id, -Bsymbolic, separate
    code segments: overridden on the command line.
 3. DT_NEEDED is the _KERNEL_ path as given (our sysroot copy): rewritten in
    .dynstr to the box path /boot/system/develop/lib/_KERNEL_ (the Haiku
    kernel resolves add-on symbols against itself and ignores DT_NEEDED, but
    the bytes now match the box build). Refused if the string is shared.
--user: a user-space add-on (the accelerant): --kernel is libroot.so, whose
SONAME is the DT_NEEDED the runtime loader wants, so 3 is skipped.
"""
import argparse
import os
import struct
import subprocess
import sys

BOX_KERNEL = b'/boot/system/develop/lib/_KERNEL_'
LINK = ['-nostdlib', '-shared', '-Wl,--no-undefined', '-Wl,--hash-style=sysv',
        '-Wl,--build-id=none', '-Wl,-z,max-page-size=0x1000', '-Wl,-z,norelro',
        '-Wl,-z,noseparate-code', '-Wl,--no-as-needed', '-Wl,-Bno-symbolic',
        '-Wl,--eh-frame-hdr', '-Wl,--gc-sections']


def run(cmd):
    r = subprocess.run(cmd)
    if r.returncode != 0:
        sys.exit('link_addon: failed: ' + ' '.join(cmd))


def fix_needed(path, old):
    data = bytearray(open(path, 'rb').read())
    assert data[:4] == b'\x7fELF' and data[4] == 2 and data[5] == 1, 'not ELF64 LE'
    shoff, = struct.unpack_from('<Q', data, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', data, 0x3a)
    secs = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
    by_type = {}
    for s in secs:
        by_type.setdefault(s[1], []).append(s)
    dynamic = by_type[6][0]			# SHT_DYNAMIC
    dynstr = secs[dynamic[6]]		# sh_link
    str_off, str_size = dynstr[4], dynstr[5]
    refs = []
    needed = None
    for i in range(dynamic[5] // 16):
        tag, val = struct.unpack_from('<qQ', data, dynamic[4] + 16 * i)
        if tag in (1, 14):		# DT_NEEDED, DT_SONAME
            refs.append(val)
            if tag == 1:
                needed = val
    for s in by_type.get(11, []):		# SHT_DYNSYM st_name
        for j in range(s[5] // 24):
            refs.append(struct.unpack_from('<I', data, s[4] + 24 * j)[0])
    for s in by_type.get(0x6ffffffe, []):	# SHT_GNU_verneed
        off = s[4]
        while True:
            _, cnt, vfile, aux, nxt = struct.unpack_from('<HHIII', data, off)
            refs.append(vfile)
            a = off + aux
            for _ in range(cnt):
                _, _, _, name, anext = struct.unpack_from('<IHHII', data, a)
                refs.append(name)
                a += anext
            if nxt == 0:
                break
            off += nxt
    assert needed is not None, 'no DT_NEEDED'
    cur = data[str_off + needed:str_off + str_size].split(b'\0')[0]
    if cur == BOX_KERNEL:
        return
    if cur != old.encode():
        sys.exit('link_addon: DT_NEEDED is %r, expected %r' % (cur, old))
    if len(BOX_KERNEL) > len(cur):
        sys.exit('link_addon: sysroot path shorter than %s; use a longer one' % BOX_KERNEL.decode())
    if any(needed < r <= needed + len(cur) for r in refs):
        sys.exit('link_addon: DT_NEEDED string is shared with another name')
    start = str_off + needed
    data[start:start + len(cur)] = BOX_KERNEL + b'\0' * (len(cur) - len(BOX_KERNEL))
    open(path, 'wb').write(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cc', required=True)
    ap.add_argument('--objcopy', required=True)
    ap.add_argument('--kernel', required=True)
    ap.add_argument('--glue', required=True)
    ap.add_argument('--roots', help='file of symbols to keep (-u) through --gc-sections')
    ap.add_argument('--user', action='store_true', help='user add-on: keep DT_NEEDED')
    ap.add_argument('-o', required=True)
    ap.add_argument('inputs', nargs='+')
    a = ap.parse_args()
    merged = a.o + '.r.o'
    libs = [i for i in a.inputs if i.endswith('.a')]
    objs = [i for i in a.inputs if not i.endswith('.a')]
    run([a.cc, '-r', '-nostdlib', '-o', merged] + objs
        + ['-Wl,--whole-archive'] + libs + ['-Wl,--no-whole-archive'])
    run([a.objcopy, '--remove-section=.note.GNU-stack', merged])
    roots = []
    if a.roots:
        with open(a.roots) as f:
            roots = ['-Wl,-u,' + l.split('#')[0].strip() for l in f if l.split('#')[0].strip()]
    run([a.cc] + LINK + roots + ['-o', a.o, merged, os.path.abspath(a.kernel), a.glue])
    os.unlink(merged)
    if not a.user:
        fix_needed(a.o, os.path.abspath(a.kernel))


if __name__ == '__main__':
    main()
