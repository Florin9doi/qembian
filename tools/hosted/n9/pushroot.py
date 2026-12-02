#!/usr/bin/env python3
"""Copy a directory tree into the N9's RAM (tmpfs at /mnt/root) over the USB network: the phone listens with
busybox nc and untars; the PC connects (outbound, so a host firewall does not matter).
Usage: tools/hosted/n9/pushroot.py DIR [size_mb]   -> chroot /mnt/root on the phone"""
import io, os, socket, subprocess, sys, tarfile, time
here = os.path.dirname(os.path.abspath(__file__))
src, size = sys.argv[1], (sys.argv[2] if len(sys.argv) > 2 else "700")
sh = lambda c, t=30: subprocess.run([sys.executable, here + "/n9sh.py", c, str(t)], capture_output=True, text=True).stdout
print(sh(f"mkdir -p /mnt/root; mountpoint -q /mnt/root || mount -t tmpfs -o size={size}m tmpfs /mnt/root; "
	"(nc -l -p 5000 | tar x -C /mnt/root; echo done > /tmp/push.done) </dev/null >/tmp/push.log 2>&1 & echo listening"))
time.sleep(1)
s = socket.create_connection(("172.16.9.1", 5000), timeout=10)
t0 = time.time()
f = s.makefile("wb")
with tarfile.open(fileobj=f, mode="w|", format=tarfile.GNU_FORMAT) as t:
	t.add(src, arcname=".")
f.close(); s.shutdown(socket.SHUT_WR); s.close()
for _ in range(120):
	if "done" in sh("cat /tmp/push.done 2>/dev/null", 5): break
	time.sleep(1)
print(f"pushed in {time.time()-t0:.1f}s:", sh("cat /tmp/push.log; du -sm /mnt/root; ls /mnt/root", 20))
