#!/usr/bin/env python3
"""Run shell commands on the N9 RAM-boot system (busybox telnetd -l /bin/sh at 172.16.9.1:23) and print the output.
Usage: tools/hosted/n9/n9sh.py 'cmd; cmd' [timeout_s]"""
import socket, sys, time
cmd, tmo = sys.argv[1], float(sys.argv[2]) if len(sys.argv) > 2 else 10
s = socket.create_connection(("172.16.9.1", 23), timeout=5)
mark = "__N9SH_DONE__"
time.sleep(0.3)
def strip_iac(b):	# drop telnet option negotiation (IAC sequences); refuse everything
	out, i = bytearray(), 0
	while i < len(b):
		if b[i] == 255 and i + 2 < len(b):
			i += 3
		else:
			out.append(b[i]); i += 1
	return bytes(out)
# markers written as __N9S''H_S__ in the command: the terminal's echo of the command shows the quotes, the output not
s.sendall(("echo __N9S''H_S__; " + cmd + "; echo __N9S''H_E__\n").encode())
buf, end = b"", time.time() + tmo
s.settimeout(0.5)
while time.time() < end and b"__N9SH_E__" not in buf:
	try:
		d = s.recv(65536)
		if not d: break
		buf += strip_iac(d)
	except socket.timeout:
		pass
txt = buf.decode(errors="replace")
if "__N9SH_S__" in txt: txt = txt.split("__N9SH_S__", 1)[1]
txt = txt.split("__N9SH_E__")[0]
print(txt.replace("\r", "").strip("\n"))
