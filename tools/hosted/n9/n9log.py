#!/usr/bin/env python3
"""Stream the N9 kernel log live to a file over telnet (dmesg -w), until the phone dies or N seconds pass.
TCP from the PC, so a firewall does not drop it (unlike netconsole UDP). Usage: n9log.py OUTFILE [seconds]"""
import socket, sys, time
out, tmo = sys.argv[1], float(sys.argv[2]) if len(sys.argv) > 2 else 600
s = socket.create_connection(("172.16.9.1", 23), timeout=5)
s.sendall(b"dmesg -n 1; dmesg -w\n")
s.settimeout(1)
end = time.time() + tmo
with open(out, "ab") as f:
	while time.time() < end:
		try:
			d = s.recv(65536)
			if not d: break
			f.write(bytes(b for b in d if b != 255)); f.flush()
		except socket.timeout:
			continue
		except OSError:
			break
	f.write(b"\n== n9log: connection ended %s\n" % time.strftime("%H:%M:%S").encode())
