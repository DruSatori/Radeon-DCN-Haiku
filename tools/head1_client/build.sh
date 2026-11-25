#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
# build.sh [HOST]: builds rdcn_head1 with the box's gcc in HOST:~/rdcn_head1 (default haiku780).
# Run from the repo root.
set -e
host=${1:-haiku780}
ssh "$host" 'mkdir -p ~/rdcn_head1'
scp -q tools/head1_client/rdcn_head1.c include/rdcn_dmode.h include/rdcn_modes.h \
	include/rdcn_pattern.h include/dcn_backend.h "$host:rdcn_head1/"
ssh "$host" 'cd ~/rdcn_head1 && gcc -std=gnu11 -O2 -Wall -Wno-unused-result -I. \
	-o rdcn_head1 rdcn_head1.c && ls -l rdcn_head1'
