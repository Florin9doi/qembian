#!/usr/bin/env python3
"""The session's power state (tools/sydb/daemon.py Session.powered_off / power_on) and the phone window's view of it
(tools/sydb/phone.py), without a phone: a stand-in QMP and modem process.

  QT_QPA_PLATFORM=offscreen python3 tests/sydb_power_test.py

Bug (2026-11-27): a switch-off ended QEMU, so the session went away; the window guessed "switched off" from lost
connections and showed the last picture with a "session lost" status meanwhile. Now QEMU stays (-action
shutdown=pause), the daemon's power state comes from QEMU's SHUTDOWN event and the window draws "Switched off".
"""
import os
import shutil
import sys
import tempfile
import threading
import unittest

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'sydb'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import daemon                          # noqa: E402


class _Proc:
    def __init__(self):
        self.ended = False

    def poll(self):
        return 0 if self.ended else None

    def wait(self, timeout=None):
        self.ended = True
        return 0


def _session(modem=False, says=None):
    s = daemon.Session.__new__(daemon.Session)
    s.sdir = tempfile.mkdtemp()
    s.drives = s.sdir
    s.power, s.state, s.stopping = 'on', 'idle', False
    s.power_lock = threading.Lock()
    s.events, s.ev_seq, s.ev_cv = [], 0, threading.Condition()
    s.t0 = 0
    s.modem_real, s.modem_proc = modem, _Proc() if modem else None
    s.started_modems = 0
    s.calls = []
    s.agent = None
    status = ['shutdown', 'prelaunch']

    def qmp(name, **args):
        s.calls.append(name)
        if name == 'query-status':
            return {'status': status.pop(0) if len(status) > 1 else status[0]}
        if name == 'query-chardev':
            return [{'label': 'cmt', 'filename': 'unix:/x/cmt.sock'}]
        return {}
    s.qmp = qmp

    def start_modem():
        s.started_modems += 1
        s.modem_proc = _Proc()
    s.start_modem = start_modem
    if says:
        os.makedirs(os.path.join(s.sdir, 'modem'))
        with open(os.path.join(s.sdir, 'modem', 'power.txt'), 'w') as f:
            f.write(says + '\n')
    return s


def _kinds(s):
    return [e['kind'] for e in s.events]


class SessionPower(unittest.TestCase):
    def tearDown(self):
        shutil.rmtree(self.s.sdir, True)

    def test_switch_off_keeps_the_session_power_off(self):
        self.s = s = _session()
        s.powered_off('guest-shutdown')
        self.assertEqual((s.power, s.state), ('off', 'off'))
        self.assertEqual(_kinds(s), ['power.off'])
        self.assertEqual(s.events[0]['reason'], 'guest-shutdown')
        self.assertEqual(s.calls, [])                  # stays off until asked

    def test_power_on_resets_and_runs(self):
        self.s = s = _session()
        s.powered_off('guest-shutdown')
        self.assertTrue(s.power_on())
        self.assertEqual(s.calls, ['system_reset', 'query-status', 'query-status', 'cont'])
        self.assertEqual((s.power, s.state), ('on', 'booting'))
        self.assertEqual(_kinds(s), ['power.off', 'power.on'])

    def test_power_on_when_on_does_nothing(self):
        self.s = s = _session()
        self.assertFalse(s.power_on())
        self.assertEqual(s.calls, [])

    def test_real_modem_restarted_on_power_on(self):
        self.s = s = _session(modem=True, says='off')
        s.powered_off('guest-shutdown')
        self.assertEqual(_kinds(s), ['power.off'])    # the modem powered off: the phone stays off
        s.power_on()
        self.assertEqual(s.started_modems, 1)
        self.assertIn('query-chardev', s.calls)        # waits for the link to the new modem
        self.assertLess(s.calls.index('query-chardev'), s.calls.index('cont'))
        self.assertFalse(os.path.exists(os.path.join(s.sdir, 'modem', 'power.txt')))

    def test_modem_reset_is_a_power_cycle(self):
        # the 701's Restart.exe: the modem's reset generate ends its machine; the phone restarts by itself
        self.s = s = _session(modem=True, says='reset')
        s.powered_off('guest-shutdown')
        for t in threading.enumerate():
            if t is not threading.current_thread() and t.daemon:
                t.join(5)
        self.assertEqual(_kinds(s), ['power.off', 'power.reset', 'power.on'])
        self.assertEqual(s.power, 'on')
        self.assertEqual(s.started_modems, 1)

    def test_regression_restarted_modem_outlives_the_request(self):
        # bug (2026-11-27): "power on" restarted the modem from its request thread; the probe dies with the thread
        # that started it (PR_SET_PDEATHSIG), so it was killed as the request returned and the 808 switched off again
        self.s = s = _session(modem=True, says='off')
        del s.start_modem                              # the real one, with start_real_modem stood in
        seen = []
        real = daemon.start_real_modem
        daemon.start_real_modem = lambda sdir, drives: (seen.append(threading.current_thread()), (_Proc(), []))[1]
        try:
            s.powered_off('guest-shutdown')
            t = threading.Thread(target=s.power_on)   # as the daemon's request handler runs it
            t.start()
            t.join(5)
        finally:
            daemon.start_real_modem = real
        self.assertEqual(len(seen), 1)
        self.assertIsNot(seen[0], t)
        self.assertTrue(seen[0].is_alive())            # still there to keep the probe alive

    def test_resume_refused_while_off(self):
        self.s = s = _session()
        s.powered_off('guest-shutdown')
        with self.assertRaises(daemon.AgentError):
            daemon.handle(s, {'op': 'vm', 'sub': 'resume'})

    def test_power_op(self):
        self.s = s = _session()
        self.assertEqual(daemon.handle(s, {'op': 'power'}), {'power': 'on'})
        s.powered_off('guest-shutdown')
        self.assertEqual(daemon.handle(s, {'op': 'power', 'sub': 'status'}), {'power': 'off'})
        self.assertEqual(daemon.handle(s, {'op': 'power', 'sub': 'on'}), {'power': 'on', 'switched_on': True})
        with self.assertRaises(daemon.AgentError):
            daemon.handle(s, {'op': 'power', 'sub': 'off'})


from PyQt6 import QtGui, QtWidgets    # noqa: E402
import phone                           # noqa: E402
APP = QtWidgets.QApplication.instance() or QtWidgets.QApplication([])


def _img(color):
    i = QtGui.QImage(240, 320, QtGui.QImage.Format.Format_RGB32)
    i.fill(QtGui.QColor(color))
    return i


class WindowPower(unittest.TestCase):
    def test_switched_off_shows_placeholder_not_the_last_picture(self):
        s = phone.Screen(1)
        s.set_frame(_img('red'))
        s.set_placeholder('Switched off', 'Press Power to switch on')
        self.assertIsNone(s.img)
        s.set_frame(_img('red'))                       # guest RAM still holds the old picture
        self.assertIsNone(s.img)
        px = s.grab().toImage().pixelColor(5, 5)
        self.assertNotEqual((px.red(), px.green(), px.blue()), (255, 0, 0))

    def test_switched_on_shows_the_phones_new_picture(self):
        s = phone.Screen(1)
        s.set_placeholder('Switched off')
        s.set_placeholder(None)
        s.set_frame(_img('blue'))
        self.assertIsNotNone(s.img)
        px = s.grab().toImage().pixelColor(5, 5)
        self.assertEqual((px.red(), px.green(), px.blue()), (0, 0, 255))

    def fake(self, power):
        class F:
            pass
        f = F()
        f.power, f.power_qcode, f.sent, f.ons = power, 'f4', [], []
        f.call = lambda req, timeout=10: f.sent.append(req)
        f.power_on = lambda: f.ons.append(1)
        return f

    def test_power_key_switches_on_when_off(self):
        f = self.fake('off')
        phone.Phone.send(f, 'f4', True)
        phone.Phone.send(f, 'f4', False)
        phone.Phone.send(f, 'f6', True)                # other keys do nothing on a switched-off phone
        self.assertEqual((f.ons, f.sent), ([1], []))

    def test_keys_go_to_the_phone_when_on(self):
        f = self.fake('on')
        phone.Phone.send(f, 'f4', True)
        self.assertEqual(f.ons, [])
        self.assertEqual(f.sent, [{'op': 'keyev', 'keys': ['f4'], 'down': True}])


if __name__ == '__main__':
    unittest.main()
