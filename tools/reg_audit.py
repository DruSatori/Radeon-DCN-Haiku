#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Register-offset audit (plan P1c.0 gate f, 4.2): every register DC can
touch on DCN 3.1.4 must lie inside BAR5 (dm_read/write_reg_func take a
dword offset; host_rd32/wr32 refuse anything past the BAR, never wrap).

  reg_audit.py BUILDDIR [--bar5 0x80000]

Uses BUILDDIR/compile_commands.json: re-runs each DCN 3.1.4-specific
translation unit (the ones that program DCN/MP1/CLK registers with 3.1.4
base addresses) with -E -dU to list the reg* macros it actually expands,
then computes byte = (segment base[BASE_IDX] + dword) * 4 with the bases
those files define (dcn314_resource.c, dmub_dcn314.c, dcn314_smu.c,
dcn314_clk_mgr.c). Exit 1 if any used register is outside BAR5.
"""
import argparse
import json
import re
import shlex
import subprocess
import sys
from collections import defaultdict

# segment bases, dword units (V: the defines in the files named)
BASES = {
    'DCN': [0x12, 0xC0, 0x34C0, 0x9000, 0x02403C00, 0],	# dmub_dcn314.c:33-38
    'MP1': [0x16000, 0x0243FC00, 0x00DC0000, 0x00E00000, 0x00E40000, 0],	# dcn314_smu.c:38-43
    'CLK': [0x16C00, 0x02401800],				# dcn314_clk_mgr.c CLK_BASE inst 0
    'NBIO': [0, 0x14],					# dcn314_resource.c:113
}
# TU -> which register family it addresses with 3.1.4 bases
TUS = [
    (r'resource/dcn314/dcn314_resource\.c', 'DCN'),
    (r'dmub/src/dmub_dcn314\.c', 'DCN'),
    (r'irq/dcn314/irq_service_dcn314\.c', 'DCN'),
    (r'clk_mgr/dcn314/dcn314_smu\.c', 'MP1'),
    (r'clk_mgr/dcn314/dcn314_clk_mgr\.c', 'CLK'),
]
DEF = re.compile(r'^#define (reg[A-Za-z0-9_]+?)(_BASE_IDX)?\s+(0x[0-9a-fA-F]+|\d+)', re.M)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('--bar5', type=lambda v: int(v, 0), default=0x80000)
    a = ap.parse_args()
    cmds = json.load(open(a.build + '/compile_commands.json'))
    bad = 0
    for rx, fam in TUS:
        cc = [c for c in cmds if re.search(rx, c['file'])]
        if not cc:
            print('reg_audit: %s not in the build' % rx)
            bad += 1
            continue
        c = cc[0]
        argv = shlex.split(c['command'])
        out = argv.index('-o')
        argv = argv[:out] + argv[out + 2:]
        argv = [x for x in argv if x not in ('-c', '-MD')]
        # drop the dependency-file arguments' values too
        clean = []
        skip = False
        for x in argv:
            if skip:
                skip = False
                continue
            if x in ('-MQ', '-MF'):
                skip = True
                continue
            clean.append(x)
        # -dU prints a #define for every macro the TU actually expands
        r = subprocess.run(clean + ['-E', '-dU', '-o', '-'], cwd=c['directory'],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stderr[-2000:])
            sys.exit('reg_audit: preprocessing failed for ' + c['file'])
        offs, idx = {}, {}
        for name, is_idx, val in DEF.findall(r.stdout):
            (idx if is_idx else offs)[name] = int(val, 0)
        used = set(offs)
        per = defaultdict(lambda: [0, 0, ''])
        over = []
        for n in sorted(used):
            if n not in offs or n not in idx:
                continue
            i = idx[n]
            f = 'NBIO' if n.startswith('regBIF_') else fam	# NBIO_SR in dcn314_resource.c
            base = BASES[f][i] if i < len(BASES[f]) else None
            if base is None:
                over.append((n, i, None))
                continue
            byte = (base + offs[n]) * 4
            p = per[i]
            p[0] += 1
            if byte >= p[1]:
                p[1], p[2] = byte, n
            if byte + 4 > a.bar5:
                over.append((n, i, byte))
        print('%-36s %s: %d registers used' % (rx.replace('\\', ''), fam, sum(p[0] for p in per.values())))
        for i in sorted(per):
            print('   BASE_IDX %d (seg 0x%x): %4d regs, max byte 0x%06x (%s)'
                  % (i, BASES[fam][i], per[i][0], per[i][1], per[i][2]))
        for n, i, byte in over:
            print('   OUTSIDE BAR5: %s idx %d byte %s' % (n, i, 'unknown seg' if byte is None else '0x%x' % byte))
            bad += 1
    print('reg_audit: BAR5 0x%x, %s' % (a.bar5, 'FAIL (%d)' % bad if bad else 'PASS'))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
