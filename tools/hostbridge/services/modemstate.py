"""Host-bridge service `modemstate`: the SIM and radio state of the Linux phone (docs/hostbridge/modemstate.md,
H-modemstate). One state, two readers that must agree:
  - the fake modem core (QEMU syborg_modem.c, hosted hmodem.cpp) reads the state FILE and answers SAServer's start-up
    ISI on channel 35 from it (UICC 8C 03 card status + 8C 05/0B indications, 53 00 security state, MTC 15 02/16);
  - guest clients (the future linuxtsy and our sastartupservice replacement) open this service.

The state file (default <socket's directory>/modemstate: a sydb session's <session>/modemstate; $HOSTBRIDGE_MODEMSTATE
overrides; the bundle's run.sh: $RUN/modemstate -> HOST_MODEMSTATE for the hosted board), "key=value" lines:
    sim = absent | present | pin | puk        (present = inserted, ready, PIN1 disabled or already given)
    airplane = 0 | 1                          (1: radio off, Symbian offline)
    pin = 1234, puk = 12345678                (fake card's codes; the core checks UICC_PIN_REQ against them)
No file = no host state: the board config's virtual SIM stands (the behaviour before this service).

The phone's own offline/online requests (MTC_STATE_REQ 15 01 RF_INACTIVE/NORMAL) come back as FILE.phone
("airplane=N", written by the modem core's host); this module's start() watches it and applies it:
  fake: to the state file (airplane=N), as a real radio would follow;
  real: ModemManager (Modem.Enable false/true over busctl) [untested: no device check yet], then the state is re-read.

Modes:
  fake  the state file is written only by `sydb modemstate` (set_fake below) and the phone's radio requests; nothing
        is created at start, so a session without stepping keeps the board config's SIM.
  real  every 2 s from ModemManager over D-Bus (busctl --json; org.freedesktop.ModemManager1, first modem): SIM =
        absent when Modem.Sim is "/" or the modem failed with sim-missing, pin/puk from UnlockRequired, airplane =
        PowerState != on or State <= disabled. Without busctl or ModemManager the file is left alone (todo: note logged).

Channel protocol (guest clients):
  op 1 GET          -> {i8 sim (-1 unknown, 0 absent, 1 ready, 2 pin, 3 puk), i8 airplane (-1, 0, 1), u16 0}
  NOTIFY op 2       the same 4 bytes, sent after the open and on every change (state file polled every 0.5 s)
  op 3 AIRPLANE     {u8 on}: radio off/on (fake: the state file; real: ModemManager) -> KErrNone / KErrNotSupported
  op 4 VERIFY_PIN   {ASCII PIN}: fake: compared with pin= -> KErrNone (sim becomes present) / KErrAccessDenied (-21);
                    real: KErrNotSupported (todo: Sim.SendPin)
"""
import json
import os
import shutil
import struct
import subprocess

OP_GET, OP_CHANGED, OP_AIRPLANE, OP_VERIFY_PIN = 1, 2, 3, 4
KErrNone, KErrNotSupported, KErrArgument, KErrAccessDenied = 0, -5, -6, -21
SIMS = {'absent': 0, 'present': 1, 'ready': 1, 'pin': 2, 'puk': 3}
SIM_NAMES = ['absent', 'present', 'pin', 'puk']
POLL = 0.5
REAL_POLL = 2.0


def state_path(ctx=None):
    p = os.environ.get('HOSTBRIDGE_MODEMSTATE')
    if p:
        return p
    return os.path.join(os.path.dirname(os.path.abspath(getattr(ctx, 'path', '.') or '.')), 'modemstate')


def parse(text):
    """the file's keys (as the C core's sybmodem_radio_parse): {'sim': 0..3 or -1, 'airplane': 0/1/-1, 'pin', 'puk'}"""
    out = {'sim': -1, 'airplane': -1, 'pin': '', 'puk': ''}
    for line in text.replace(';', '\n').splitlines():
        line = ''.join(line.split())
        if line.startswith('#') or '=' not in line:
            continue
        k, v = line.split('=', 1)
        if k == 'sim' and v in SIMS:
            out['sim'] = SIMS[v]
        elif k == 'airplane' and v in ('0', '1', 'on', 'off'):
            out['airplane'] = 1 if v in ('1', 'on') else 0
        elif k in ('pin', 'puk') and len(v) <= 8:
            out[k] = v
    return out


def read_state(path):
    """the parsed state file, or None when there is none"""
    try:
        with open(path) as f:
            return parse(f.read())
    except OSError:
        return None


def write_state(path, st):
    lines = []
    if st.get('sim', -1) >= 0:
        lines.append('sim=%s' % SIM_NAMES[st['sim']])
    if st.get('airplane', -1) >= 0:
        lines.append('airplane=%d' % st['airplane'])
    for k in ('pin', 'puk'):
        if st.get(k):
            lines.append('%s=%s' % (k, st[k]))
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    os.replace(tmp, path)


def set_fake(path, sim=None, airplane=None, pin=None, puk=None):
    """change the state file (sydb modemstate, tests); None keeps a value; returns the new state"""
    st = read_state(path) or {'sim': -1, 'airplane': -1, 'pin': '', 'puk': ''}
    if sim is not None:
        if sim not in SIMS:
            raise ValueError('sim: one of %s' % ', '.join(sorted(SIMS)))
        st['sim'] = SIMS[sim]
    if airplane is not None:
        st['airplane'] = 1 if str(airplane) in ('1', 'on', 'True') else 0
    if pin is not None:
        st['pin'] = pin
    if puk is not None:
        st['puk'] = puk
    write_state(path, st)
    return st


def clear(path):
    """no host state any more (the board config's SIM again)"""
    if os.path.exists(path):
        os.unlink(path)


def pack(st):
    st = st or {}
    return struct.pack('<bbH', st.get('sim', -1), st.get('airplane', -1), 0)


# ---------------------------------------------------------------- ModemManager (real mode)

MM = 'org.freedesktop.ModemManager1'


def busctl(*args):
    if not shutil.which('busctl'):
        return None
    try:
        r = subprocess.run(['busctl', '--system', '--json=short'] + list(args), capture_output=True, text=True,
                           timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if r.returncode:
        return None
    try:
        return json.loads(r.stdout) if r.stdout.strip() else {}
    except ValueError:
        return None


def mm_from_props(props):
    """state from a ModemManager Modem's properties (dict name -> value) [MM API: MMModemLock 2 sim-pin, 4 sim-puk;
    MMModemState -1 failed, 2 locked, 3 disabled; StateFailedReason 2 sim-missing; PowerState 3 on]"""
    sim = 1
    if props.get('Sim', '/') in ('/', '') or (props.get('State') == -1 and props.get('StateFailedReason') == 2):
        sim = 0
    elif props.get('UnlockRequired') == 2:
        sim = 2
    elif props.get('UnlockRequired') == 4:
        sim = 3
    off = props.get('PowerState', 3) != 3 or (sim == 1 and 0 <= props.get('State', 8) <= 3)   # disabled with a SIM
    airplane = 1 if off else 0
    return {'sim': sim, 'airplane': airplane, 'pin': '', 'puk': ''}


def mm_modem():
    """(object path, properties) of the first ModemManager modem, or None"""
    objs = busctl('call', MM, '/org/freedesktop/ModemManager1', 'org.freedesktop.DBus.ObjectManager',
                  'GetManagedObjects')
    if not objs:
        return None
    try:
        for path, ifaces in objs['data'][0].items():
            m = ifaces.get(MM + '.Modem')
            if m:
                return path, {k: v.get('data') for k, v in m.items()}
    except (KeyError, IndexError, AttributeError, TypeError):
        pass
    return None


def mm_enable(on):
    m = mm_modem()
    if not m:
        return False
    return busctl('call', MM, m[0], MM + '.Modem', 'Enable', 'b', 'true' if on else 'false') is not None


# ---------------------------------------------------------------- the daemon side

def apply_airplane(ctx, path, mode, on, who):
    """radio off (on=1) / on: real -> ModemManager, fake -> the state file; True when done"""
    log = getattr(ctx, 'log', lambda t: None)
    if mode == 'real':
        ok = mm_enable(not on)
        log('modemstate: %s asks airplane %d: ModemManager %s' % (who, on, 'done' if ok else
                                                                'not reachable (todo: no modem/busctl)'))
        return ok
    set_fake(path, airplane=on)
    log('modemstate: %s asks airplane %d: state file updated' % (who, on))
    return True


class Watcher:
    """one per daemon (start): the phone's radio requests (FILE.phone) and, in real mode, ModemManager"""

    def __init__(self, ctx):
        self.ctx, self.path = ctx, state_path(ctx)
        self.mode = getattr(ctx, 'mode', 'fake')
        self.phone_seen = self.mtime(self.path + '.phone')
        self.noted = False
        self.log('modemstate: %s (mode %s)%s' % (self.path, self.mode,
                                                  '' if os.path.exists(self.path) else ', no file: the board config SIM'))
        ctx.call_later(0, self.poll)

    def log(self, text):
        if hasattr(self.ctx, 'log'):
            self.ctx.log(text)

    @staticmethod
    def mtime(p):
        try:
            st = os.stat(p)
            return (st.st_mtime_ns, st.st_size)
        except OSError:
            return None

    def poll(self):
        m = self.mtime(self.path + '.phone')
        if m and m != self.phone_seen:
            self.phone_seen = m
            try:
                req = parse(open(self.path + '.phone').read())
            except OSError:
                req = {'airplane': -1}
            if req['airplane'] >= 0:
                self.apply_airplane(req['airplane'], 'the phone')
        if self.mode == 'real':
            self.real_poll()
        self.ctx.call_later(REAL_POLL if self.mode == 'real' else POLL, self.poll)

    def apply_airplane(self, on, who):
        return apply_airplane(self.ctx, self.path, self.mode, on, who)

    def real_poll(self):
        m = mm_modem()
        if not m:
            if not self.noted:
                self.noted = True
                self.log('modemstate: no ModemManager modem over busctl: state file left alone (todo)')
            return
        st = mm_from_props(m[1])
        if st != read_state(self.path):
            write_state(self.path, st)
            self.log('modemstate: ModemManager: sim %s airplane %d' % (SIM_NAMES[st['sim']], st['airplane']))


def start(ctx):
    ctx.modemstate_watcher = Watcher(ctx)


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch, self.timer, self.last = ctx, channel, None, None
        self.path = state_path(ctx)
        self.mode = getattr(ctx, 'mode', 'fake')
        if hasattr(ctx, 'call_later'):
            self.timer = ctx.call_later(0, self.poll)

    def poll(self):
        st = read_state(self.path)
        if pack(st) != self.last:
            self.last = pack(st)
            self.ch.notify(OP_CHANGED, 0, self.last)
        self.timer = self.ctx.call_later(POLL, self.poll)

    def request(self, id, op, data):
        if op == OP_GET:
            return KErrNone, pack(read_state(self.path))
        if op == OP_AIRPLANE:
            if len(data) < 1:
                return KErrArgument, b''
            ok = apply_airplane(self.ctx, self.path, self.mode, 1 if data[0] else 0, 'a guest client')
            return (KErrNone if ok else KErrNotSupported), b''
        if op == OP_VERIFY_PIN:
            if self.mode == 'real':
                return KErrNotSupported, b''
            st = read_state(self.path)
            if not st or st['sim'] not in (2, 3):
                return KErrNone if st and st['sim'] == 1 else KErrNotSupported, b''
            if st['sim'] == 2 and data.decode('ascii', 'replace') == (st['pin'] or '1234'):
                set_fake(self.path, sim='present')
                return KErrNone, b''
            return KErrAccessDenied, b''
        return KErrNotSupported, b''

    def cancel(self, id):
        pass

    def close(self):
        if self.timer:
            self.timer.cancelled = True
            self.timer = None


def create(ctx, channel):
    return Handler(ctx, channel)
