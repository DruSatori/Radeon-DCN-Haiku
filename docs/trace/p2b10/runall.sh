#!/bin/sh
cd ~/p2b10
sh head1_loop.sh 50 > head1.out 2>&1
grep -q "STOP" run.log && { echo "STOP after head1" >> run.log; exit 1; }
sh soak.sh 30 > soak.out 2>&1
grep -q "STOP" run.log && { echo "STOP after soak" >> run.log; exit 1; }
sh modes17.sh 10 > modes17.out 2>&1
echo "RUNALL DONE" >> run.log
