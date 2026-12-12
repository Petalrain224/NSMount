#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Stop the daemon. Holder processes use PR_SET_PDEATHSIG and a lifecycle pipe;
# their private namespaces and all mounts inside them disappear when they exit.
# Never run a global umount here.
for pid in $(pidof nsmount-daemon 2>/dev/null); do
  kill -TERM "$pid" 2>/dev/null || true
done
sleep 1
for pid in $(pidof nsmount-daemon 2>/dev/null); do
  kill -KILL "$pid" 2>/dev/null || true
done
exit 0
