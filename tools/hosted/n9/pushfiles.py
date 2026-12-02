#!/usr/bin/env python3
"""Copy files into a directory on the N9 (our RAM-boot system) over the USB network: tar through the phone's nc
(the PC connects out, so a host firewall does not matter). For updating the mounted storage image file by file
instead of re-sending the whole image (3 MB/s on MyDocs' vfat).
Usage: tools/hosted/n9/pushfiles.py DEST_DIR_ON_PHONE LOCAL_FILE_OR_DIR[=NAME] ..."""
import os, socket, subprocess, sys, tarfile, time
here = os.path.dirname(os.path.abspath(__file__))
dest, items = sys.argv[1], sys.argv[2:]
sh = lambda c, t=30: subprocess.run([sys.executable, here + '/n9sh.py', c, str(t)], capture_output=True, text=True).stdout
# the listener must detach (setsid) before this telnet session ends, or the hangup kills it: wait inside the session
sh('mkdir -p %s; rm -f /tmp/push.done; setsid sh -c "nc -l -p 5004 | tar x -C %s; echo done > /tmp/push.done" '
   '</dev/null >/dev/null 2>&1 & sleep 1' % (dest, dest))
for _ in range(20):
	if ":138C " in sh("cat /proc/net/tcp /proc/net/tcp6", 5): break
	time.sleep(0.3)
s = socket.create_connection(('172.16.9.1', 5004), timeout=10)
f = s.makefile('wb')
with tarfile.open(fileobj=f, mode='w|', format=tarfile.GNU_FORMAT) as t:
	for it in items:
		src, _, name = it.partition('=')
		t.add(src, arcname=name or os.path.basename(src))
f.close(); s.shutdown(socket.SHUT_WR); s.close()
for _ in range(120):
	if 'done' in sh('cat /tmp/push.done 2>/dev/null', 5): break
	time.sleep(0.5)
print(sh('cd %s && ls -l %s' % (dest, ' '.join((it.partition('=')[2] or os.path.basename(it.partition('=')[0])) for it in items))))
