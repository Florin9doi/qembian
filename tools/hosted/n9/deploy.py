#!/usr/bin/env python3
"""Copy the N9 storage image (tools/hosted/n9/mkimage.sh -> build/n9/n9q.ext4) into MyDocs on the phone running our
RAM-boot kernel, as one file: MyDocs/.qembian/q.ext4 (the user-files partition, vfat; nothing else on the phone is
touched), then loop-mount it at /mnt/q. The PC connects to the phone's nc (outbound: a host firewall does not matter).
Usage: tools/hosted/n9/deploy.py [IMAGE]"""
import os, socket, subprocess, sys, time
here = os.path.dirname(os.path.abspath(__file__))
img = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '../../../build/n9/n9q.ext4')
size = os.path.getsize(img)
sh = lambda c, t=30: subprocess.run([sys.executable, here + '/n9sh.py', c, str(t)], capture_output=True, text=True).stdout
print(sh('umount /mnt/q 2>/dev/null; mkdir -p /mnt/mydocs /mnt/q; mountpoint -q /mnt/mydocs || '
         'mount -t vfat -o utf8,shortname=mixed /dev/mmcblk1p1 /mnt/mydocs; df -k /mnt/mydocs | tail -1'))
free = int(sh("df -k /mnt/mydocs | tail -1 | awk '{print $4}'").strip() or 0) * 1024
old = sh("ls -l /mnt/mydocs/.qembian/q.ext4 2>/dev/null | awk '{print $5}'").strip()
if free + int(old or 0) < size + (256 << 20):
	sys.exit('deploy: MyDocs has %d MB free, the image needs %d MB (+256 MB margin)' % (free >> 20, size >> 20))
print(sh('mkdir -p /mnt/mydocs/.qembian; rm -f /tmp/deploy.done; (nc -l -p 5002 | dd of=/mnt/mydocs/.qembian/q.ext4 '
         'bs=1048576 2>/tmp/deploy.log; sync; echo done > /tmp/deploy.done) </dev/null >/dev/null 2>&1 & echo listening'))
time.sleep(1)
s = socket.create_connection(('172.16.9.1', 5002), timeout=30)
t0, sent = time.time(), 0
with open(img, 'rb') as f:
	while True:
		b = f.read(1 << 20)
		if not b: break
		s.sendall(b); sent += len(b)
		if sent % (256 << 20) == 0:
			print('deploy: %d/%d MB, %.1f MB/s' % (sent >> 20, size >> 20, sent / (time.time() - t0) / 1e6), flush=True)
s.shutdown(socket.SHUT_WR); s.close()
for _ in range(600):
	if 'done' in sh('cat /tmp/deploy.done 2>/dev/null', 5): break
	time.sleep(1)
print('deploy: sent in %.0f s' % (time.time() - t0))
print(sh('cat /tmp/deploy.log; ls -l /mnt/mydocs/.qembian/; mount -o loop /mnt/mydocs/.qembian/q.ext4 /mnt/q && ls /mnt/q && df -h /mnt/q', 60))
