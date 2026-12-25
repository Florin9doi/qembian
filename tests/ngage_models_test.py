"""The EKA1 windows' model table (eka1/tools/ngage_models.py), shared by ngage_phone.py and ngage_wall.py.

Regressions (wall_own_model_table): ngage_wall.py kept its own copy of the displays and key maps, and it fell behind
the window's: the N90 tile had the N70's keys (no capture, no display softkeys) and no cover display, the SX1 tile
was 176x208 instead of 176x220, and the 7650 / 6260 / N-Gage tiles had the QD's keys (no F6-F8 side keys).
Run: python3 -m unittest -v tests/ngage_models_test.py
"""
import os
import sys
import unittest
from pathlib import Path
from unittest.mock import MagicMock, patch

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'eka1/tools'))
import ngage_models as M  # noqa: E402

try:
    from PyQt6 import QtCore, QtWidgets, QtTest
except ImportError:
    QtWidgets = None


def qcodes(model):
    m = M.MODELS[model]
    out = set(m.keys.values()) | {c for row in m.buttons for k in row if k for c in [k[1]]}
    if m.toggle and m.toggle.keys:
        out |= set(m.toggle.keys.values())
    return out


class Table(unittest.TestCase):
    def test_every_model_complete(self):
        for name, m in M.MODELS.items():
            with self.subTest(name):
                self.assertTrue(m.title)
                self.assertTrue(m.displays)
                self.assertEqual(len({d.name for d in m.displays}), len(m.displays))
                for d in m.displays:
                    self.assertEqual(len(d.size), 2)
                    self.assertIn(d.shrink, (1, 2))
                for row in m.buttons:
                    for k in row:
                        self.assertIsInstance(k[0], str)
                        self.assertRegex(k[1], r'^[a-z0-9_]+(\+[a-z0-9_]+)*$')
                if m.toggle:
                    self.assertEqual(len(m.toggle.labels), 2)
                    self.assertTrue(m.toggle.start is not None or not m.toggle.gpio, 'gpio-in cannot be read back')
                if m.choice:
                    self.assertTrue(m.choice.items)

    def test_touch_models(self):
        touch = {k for k, m in M.MODELS.items() if m.touch}
        self.assertTrue({'p800', 'p900', 'p910i', 'nokia7710', 'nokia6708', 'motoa925', 'motoa1000', 'r380',
                         'nokia770_2005', 'nokian800_2008', 'nokian810_2008'} <= touch)
        self.assertNotIn('ngageqd', touch)

    def test_wall_own_model_table(self):
        self.assertIn('f14', qcodes('nokian90'))
        self.assertIn(M.N90_CAPTURE, qcodes('nokian90'))
        self.assertEqual([d.name for d in M.MODELS['nokian90'].displays], ['cover', 'screen'])
        self.assertEqual(M.MODELS['sx1'].displays[0].size, (176, 220))
        for model, f in (('nokia7650', 'f6'), ('nokia6260', 'f8'), ('ngage', 'f7')):
            self.assertIn(f, M.MODELS[model].keys.values(), model)

    def test_display_scale(self):
        big, small = M.Display('screen', (640, 200), shrink=2), M.Display('screen', (176, 208))
        self.assertEqual([M.display_scale(big, s) for s in (1, 2, 3, 4)], [1, 1, 2, 2])
        self.assertEqual(M.display_scale(small, 3), 3)
        self.assertEqual(M.display_scale(big, 1, exact=True), 0.5)

    def test_s60v3_side_keys_from_scan_codes(self):
        side = M.MODELS['nokian80'].buttons[-1]
        self.assertEqual(side, (('Key AB', 'f9'), ('Key BA', 'f10')))
        self.assertEqual(M.MODELS['nokian80'].displays[0].shrink, 2)


@unittest.skipUnless(QtWidgets, 'PyQt6 required')
class QtSide(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.app = QtWidgets.QApplication.instance() or QtWidgets.QApplication([])

    def test_host_key_names_exist(self):
        """Every host key name in the table is a Qt.Key (a typo would raise only when the window opens)."""
        import ngage_phone
        for name, m in M.MODELS.items():
            with self.subTest(name):
                ngage_phone.qt_keys(m.keys)
                if m.toggle and m.toggle.keys:
                    ngage_phone.qt_keys(m.toggle.keys)
                if m.toggle and m.toggle.hotkey:
                    ngage_phone.qt_key(m.toggle.hotkey)
                if m.flip_pad:
                    ngage_phone.qt_keys(m.flip_pad.host)
                    ngage_phone.qt_key(m.flip_pad.hotkey)

    def test_every_window_opens(self):
        import ngage_phone
        for name in M.MODELS:
            with self.subTest(name), patch.object(ngage_phone.ns, 'Qmp'):
                w = ngage_phone.Phone('test', 2, name)
                w.timer.stop()
                self.assertEqual(len(w.labels), len(M.MODELS[name].displays))
                w.deleteLater()

    def tile(self, model):
        import ngage_wall
        wall = MagicMock()
        t = ngage_wall.Tile(wall, 'test', model, model, 1)
        t.qmp = MagicMock()
        t.qmp.cmd.return_value = {'return': {}}
        return t

    def test_wall_tiles(self):
        """Every model makes a tile; the N90's has its cover and its capture key (wall_own_model_table)."""
        for name in M.MODELS:
            with self.subTest(name):
                self.tile(name).deleteLater()
        t = self.tile('nokian90')
        self.assertEqual([v[0] for v in t.views], ['cover', 'screen'])
        self.assertEqual((t.labels[1].width(), t.labels[1].height()), (176, 208))
        self.assertEqual(t.host_keys[QtCore.Qt.Key.Key_F10], M.N90_CAPTURE)

    def test_wall_tile_switches(self):
        """A tile toggles the fold (gpio-in, kept here) and takes the E70's unfolded keys."""
        t = self.tile('nokian92')
        t.toggle_switch()
        t.qmp.cmd.assert_called_with('qom-set', path='/machine', property='gpio-in', value='31:0')
        t = self.tile('nokiae70')
        self.assertNotIn(QtCore.Qt.Key.Key_Q, t.host_keys)
        t.toggle_switch()
        self.assertEqual(t.host_keys[QtCore.Qt.Key.Key_Q], 'q')
        t.wall.release.assert_called_with(t)


if __name__ == '__main__':
    unittest.main()
