"""Template of a host-bridge service module (files starting with "_" are not loaded; copy to services/<name>.py, or
pass --service NAME=FILE.py). hostbridged.py's docstring has the contract. ctx.mode: "fake" on the PC (QEMU sessions,
tests), "real" on the Linux phone: one module serves both, the real branch talking to Linux (sysfs, D-Bus, ...)."""
import struct


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel

    def request(self, id, op, data):
        if op == 1:                                   # e.g. read a value
            value = 42 if self.ctx.mode == 'fake' else int(open('/sys/class/example/value').read())
            return 0, struct.pack('<i', value)
        return -5, b''                                # KErrNotSupported

    def cancel(self, id):
        pass

    def close(self):
        pass


def create(ctx, channel):
    return Handler(ctx, channel)
