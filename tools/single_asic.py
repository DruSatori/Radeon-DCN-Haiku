#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Single-ASIC (DCN 3.1.4) transform of the 8 DC dispatch sites (plan P1c section 2).

  single_asic.py --src UPSTREAM_LINUX --out DIR      write the patched copies into DIR
                                                     (DIR/<path relative to the Linux tree>)
  single_asic.py --src UPSTREAM_LINUX --diff FILE    write the unified diff (patches/)
  single_asic.py --list                              print the patched paths
  single_asic.py --src S --one PATH --to FILE        patch one file (meson)

A semantic edit: each named function's `switch` is found by regex and its
brace-matched body replaced, so it survives line drift on a new tag. An
`assert` fails loudly if a function or switch moved (then re-check the site).
Measured: 8 files, +17 / -989 lines (DC-SHIM-MEASUREMENT.md section 1); pruning
the 3.1.5/3.1.6 arms of dmub_srv.c's DCN31 block (needed once P1c.1a links
dmub_srv_create) removes 6 more.
"""
import argparse
import difflib
import os
import re
import sys

D = 'drivers/gpu/drm/amd/display/'


def match_brace(t, i):
    depth = 0
    while i < len(t):
        if t[i] == '{':
            depth += 1
        elif t[i] == '}':
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise AssertionError('unbalanced braces')


def replace_switch(text, func_rx, sw_rx, new):
    m = re.search(func_rx, text, re.M)
    assert m, 'function not found: ' + func_rx
    s = re.compile(sw_rx).search(text, m.end())
    assert s, 'switch not found after %s: %s' % (func_rx, sw_rx)
    b = text.index('{', s.start())
    e = match_brace(text, b)
    return text[:s.start()] + new + text[e + 1:]


def clk(t):
    t = replace_switch(t, r'^struct clk_mgr \*dc_clk_mgr_create', r'switch \(asic_id\.chip_family\)',
        '{\n\tstruct clk_mgr_dcn314 *clk_mgr = kzalloc_obj(*clk_mgr);\n\n'
        '\tif (clk_mgr == NULL)\n\t\treturn NULL;\n'
        '\tdcn314_clk_mgr_construct(ctx, clk_mgr, pp_smu, dccg);\n'
        '\treturn &clk_mgr->base.base;\n\t}')
    return replace_switch(t, r'^void dc_destroy_clk_mgr',
        r'switch \(clk_mgr_base->ctx->asic_id\.chip_family\)', 'dcn314_clk_mgr_destroy(clk_mgr);')


def dmub(t):
    m = re.search(r'\tcase DMUB_ASIC_DCN31:.*?\n(?=\tcase DMUB_ASIC_DCN32:)', t, re.S)
    assert m, 'DMUB_ASIC_DCN31 case block not found'
    blk = m.group(0)
    # The shared block also names the 3.1.5/3.1.6 register tables (dmub_dcn315.c,
    # dmub_dcn316.c, not vendored); it links once dmub_srv_create does (P1c.1a).
    # Keep only the 3.1.4 and 3.1 arms.
    dead = re.compile(r'\t\t\} else if \(asic == DMUB_ASIC_DCN315\) \{\n.*?(?=\t\t\} else \{\n)',
                      re.S)
    assert dead.search(blk), 'DCN315/316 arms of the DCN31 block not found'
    blk = dead.sub('', blk, count=1)
    for c in ('\tcase DMUB_ASIC_DCN315:\n', '\tcase DMUB_ASIC_DCN316:\n'):
        assert c in blk, c
        blk = blk.replace(c, '')
    return replace_switch(t, r'^static bool dmub_srv_hw_setup', r'switch \(asic\)',
        'switch (asic) {\n' + blk + '\tdefault:\n\t\treturn false;\n\t}')


EDITS = [
    ('dc/core/dc_resource.c', lambda t: replace_switch(t,
        r'^struct resource_pool \*dc_create_resource_pool', r'switch \(dc_version\)',
        'if (dc_version == DCN_VERSION_3_14)\n\t\tres_pool = dcn314_create_resource_pool(init_data, dc);')),
    ('dc/clk_mgr/clk_mgr.c', clk),
    ('dc/gpio/hw_factory.c', lambda t: replace_switch(t, r'^bool dal_hw_factory_init',
        r'switch \(dce_version\)',
        'if (dce_version == DCN_VERSION_3_14) {\n\t\tdal_hw_factory_dcn30_init(factory);\n'
        '\t\treturn true;\n\t}\n\treturn false;')),
    ('dc/gpio/hw_translate.c', lambda t: replace_switch(t, r'^bool dal_hw_translate_init',
        r'switch \(dce_version\)',
        'if (dce_version == DCN_VERSION_3_14) {\n\t\tdal_hw_translate_dcn30_init(translate);\n'
        '\t\treturn true;\n\t}\n\treturn false;')),
    ('dc/bios/command_table_helper2.c', lambda t: replace_switch(t,
        r'^bool dal_bios_parser_init_cmd_tbl_helper2', r'switch \(dce\)',
        '*h = dal_cmd_tbl_helper_dce112_get_table2();\n\treturn true;')),
    ('dc/dml/display_mode_lib.c', lambda t: replace_switch(t, r'^void dml_init_instance',
        r'switch \(project\)', 'lib->funcs = dml314_funcs;')),
    ('dmub/src/dmub_srv.c', dmub),
    ('dc/soc_and_ip_translator/soc_and_ip_translator.c', lambda t: replace_switch(t,
        r'^static void dc_construct_soc_and_ip_translator', r'switch \(dc_version\)',
        '(void)soc_and_ip_translator;\n\t(void)dc_version;')),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', help='upstream/linux (the vendored tree)')
    ap.add_argument('--out', help='directory for the patched copies')
    ap.add_argument('--diff', help='write the unified diff here')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--one', help='with --to: patch only this path (build-system mode)')
    ap.add_argument('--to')
    a = ap.parse_args()
    if a.one:
        fn = dict((D + r, f) for r, f in EDITS)[a.one]
        with open(os.path.join(a.src, a.one), newline='') as f:
            out = fn(f.read())
        with open(a.to, 'w', newline='') as f:
            f.write(out)
        return
    if a.list:
        for rel, _ in EDITS:
            print(D + rel)
        return
    if not a.src or not (a.out or a.diff):
        ap.error('--src and --out or --diff are required')
    diff = []
    plus = minus = 0
    for rel, fn in EDITS:
        path = D + rel
        with open(os.path.join(a.src, path), newline='') as f:
            src = f.read()
        out = fn(src)
        if a.out:
            dst = os.path.join(a.out, path)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, 'w', newline='') as f:
                f.write(out)
        d = list(difflib.unified_diff(src.splitlines(True), out.splitlines(True),
                                      'a/' + path, 'b/' + path, n=3))
        plus += sum(1 for l in d if l.startswith('+') and not l.startswith('+++'))
        minus += sum(1 for l in d if l.startswith('-') and not l.startswith('---'))
        diff += d
    if a.diff:
        with open(a.diff, 'w', newline='\n') as f:
            f.writelines(diff)
    print('single_asic: %d files, +%d -%d' % (len(EDITS), plus, minus), file=sys.stderr)


if __name__ == '__main__':
    main()
