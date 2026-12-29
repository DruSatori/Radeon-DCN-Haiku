#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# subsets.sh <all.txt> <outdir>: the first-pass case lists, one file per area.
# all.txt is every TEST line of `deqp-vk --deqp-runmode=txt-caselist`, prefix stripped.
# "pick <name> <stride> <regex>" keeps every <stride>-th matching case (1 = all), so a sampled
# subset still spreads across the area's subgroups.
all=$1
out=$2
mkdir -p "$out"
pick() {
	grep -E "^$3" "$all" | awk -v n="$2" '(NR - 1) % n == 0' > "$out/$1.txt"
	echo "$1: $(wc -l < "$out/$1.txt")"
}
pick 01-info               1   'dEQP-VK\.info\.'
pick 02-api-smoke          1   'dEQP-VK\.api\.smoke\.'
pick 03-api-info           4   'dEQP-VK\.api\.info\.'
pick 04-memory-allocation  1   'dEQP-VK\.memory\.allocation\.'
pick 05-api-buffer         4   'dEQP-VK\.api\.buffer\.'
pick 06-copy-blit          100 'dEQP-VK\.api\.copy_and_blit\.core\.'
pick 07-compute            40  'dEQP-VK\.compute\.'
pick 08-sync-basic         1   'dEQP-VK\.synchronization2?\.basic\.'
pick 09-simple-draw        1   'dEQP-VK\.draw\.renderpass\.simple_draw\.'
pick 10-rp-suballocation   20  'dEQP-VK\.renderpasses\.renderpass1\.suballocation\.'
pick 11-depth              20  'dEQP-VK\.pipeline\.monolithic\.depth\.'
pick 12-blend              30  'dEQP-VK\.pipeline\.monolithic\.blend\.'
pick 13-tex-filter-2d      5   'dEQP-VK\.texture\.filtering\.2d\.'
pick 14-load-store         8   'dEQP-VK\.image\.load_store\.'
pick 15-glsl-basic         3   'dEQP-VK\.glsl\.(arrays|conditionals|constants|constant_expressions|functions|loops|struct|switch|discard|return|scoping|linkage|builtin_var)\.'
pick 16-glsl-sampled       20  'dEQP-VK\.glsl\.(operator|swizzles|matrix|indexing|conversions)\.'
pick 17-query-pool         20  'dEQP-VK\.query_pool\.'
pick 18-multiview          4   'dEQP-VK\.multiview\.'
pick 19-sparse             100 'dEQP-VK\.sparse_resources\.'
# second pass: denser where the first was cheap, and every 200th case of the whole suite
pick 20-compute-nocm       2   'dEQP-VK\.compute\.' && grep -v cooperative_matrix "$out/20-compute-nocm.txt" > "$out/t" && mv "$out/t" "$out/20-compute-nocm.txt"
pick 21-copy-blit          10  'dEQP-VK\.api\.copy_and_blit\.core\.'
pick 22-sync               20  'dEQP-VK\.synchronization2?\.'
pick 23-draw               5   'dEQP-VK\.draw\.'
pick 24-renderpasses       20  'dEQP-VK\.renderpasses\.'
pick 25-glsl               4   'dEQP-VK\.glsl\.'
pick 26-query-pool         1   'dEQP-VK\.query_pool\.'
pick 27-multiview          1   'dEQP-VK\.multiview\.'
pick 28-memory             1   'dEQP-VK\.memory\.'
pick 29-suite-1in200       200 'dEQP-VK\.'
pick 30-sparse             20  'dEQP-VK\.sparse_resources\.'
