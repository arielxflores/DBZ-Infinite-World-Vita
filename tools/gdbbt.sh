#!/bin/bash
# run the host build for N seconds under gdb, then print where every guest thread is
N=${1:-8}
cd /root/iwport/testdata
rm -f gdbout.txt
(IW_DATA=/root/iwport/testdata IW_LOG=${IW_LOG:-1} timeout $((N+30)) gdb -q -batch -ex 'run' -ex 'thread apply all bt 10' --args ../build/host/iw > gdbout.txt 2>&1 &)
sleep $N
pkill -INT -f 'build/host/iw'
for i in $(seq 1 20); do grep -q '^Thread 1 ' gdbout.txt && break; sleep 1; done
sleep 1
grep -E '^#|^Thread' gdbout.txt | grep -v 'clock_nanosleep\|__GI___nanosleep\|usleep\|start_thread\|clone3\|trampoline\|futex\|pthread_cond_wait\|___pthread\|__pthread\|plat_cond_wait\|plat_sleep' 
