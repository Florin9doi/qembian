"""Check EKA1 keyboard shortcuts without a QEMU process or ROM."""
import os
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'eka1/tools'))
try:
    from PyQt6 import QtCore, QtWidgets, QtTest
except ImportError:
    QtWidgets = None


@unittest.skipUnless(QtWidgets, 'PyQt6 required')
class PhoneKeys(unittest.TestCase):
    def test_missing_side_keys_and_lost_function_keys(self):
        import ngage_phone as phone
        app = QtWidgets.QApplication.instance() or QtWidgets.QApplication([])
        for model, keys in [('nokia3230', (6,)), ('nokia6260', (6, 7, 8)),
                            ('nokian70', (9, 10, 11)), ('nokian72', (9, 10, 11)),
                            ('nokian90', (9, 11, 13, 14))]:
            with self.subTest(model=model), patch.object(phone.ns, 'Qmp'):
                window = phone.Phone('test', 1, model)
                window.timer.stop()
                for key in keys:
                    window.qmp.cmd.reset_mock()
                    QtTest.QTest.keyClick(window, getattr(QtCore.Qt.Key, 'Key_F%d' % key))
                    events = [c.kwargs['events'][0]['data'] for c in window.qmp.cmd.call_args_list]
                    self.assertEqual([(e['key']['data'], e['down']) for e in events],
                                     [('f%d' % key, True), ('f%d' % key, False)])
                window.deleteLater()

    def s60v3(self, model):
        import ngage_phone as phone
        self.app = QtWidgets.QApplication.instance() or QtWidgets.QApplication([])
        with patch.object(phone.ns, 'Qmp'):
            window = phone.Phone('test', 1, model)
        window.timer.stop()
        window.qmp.cmd.reset_mock()
        window.qmp.cmd.return_value = {'return': {}}
        return window

    def test_cover_and_fold(self):
        """Bug: the N92's and N71's cover display and fold were missing from the window."""
        for model, size, line in (('nokian92', (128, 36), '31:'), ('nokian71', (98, 70), '10:')):
            with self.subTest(model):
                w = self.s60v3(model)
                self.assertEqual([(v[0], v[2]) for v in w.views][0], ('cover', size))
                w.switch.click()
                w.qmp.cmd.assert_called_with('qom-set', path='/machine', property='gpio-in', value=line + '0')
                self.assertEqual(w.switch.text(), 'Open fold')
                w.switch.click()
                w.qmp.cmd.assert_called_with('qom-set', path='/machine', property='gpio-in', value=line + '1')

    def test_later_phones(self):
        """Every S60 phone of 2026-12-25 has a title, its screen's size and its side keys."""
        for model, size, key in (('nokiae61', (320, 240), 'F11'), ('nokiae62', (320, 240), 'F11'), ('nokiae65', (240, 320), 'F15'),
                                 ('nokian77', (240, 320), 'F13'), ('nokia3250', (176, 208), 'F13'), ('nokia6681', (176, 208), 'F1')):
            with self.subTest(model):
                w = self.s60v3(model)
                self.assertIn(size, [v[2] for v in w.views])
                QtTest.QTest.keyClick(w, getattr(QtCore.Qt.Key, 'Key_' + key))
                self.assertEqual(w.qmp.cmd.call_args.kwargs['events'][0]['data']['key']['data'], key.lower())

    def test_e70_unfold(self):
        """Bug: the E70 had no fold-out keyboard. Unfolded: landscape picture, letters; a refused fold changes nothing."""
        w = self.s60v3('nokiae70')
        QtTest.QTest.keyClick(w, QtCore.Qt.Key.Key_Q)
        w.qmp.cmd.assert_not_called()
        w.switch.click()
        w.qmp.cmd.assert_called_with('qom-set', path='/machine', property='unfolded', value=True)
        self.assertEqual((w.labels[0].width(), w.labels[0].height()), (416, 352))
        QtTest.QTest.keyClick(w, QtCore.Qt.Key.Key_Q)
        self.assertEqual(w.qmp.cmd.call_args.kwargs['events'][0]['data']['key']['data'], 'q')
        w.qmp.cmd.return_value = {'error': {'desc': 'no'}}
        w.switch.click()
        self.assertTrue(w.switch_on)
        w.qmp.cmd.return_value = {'return': {}}
        w.switch.click()
        self.assertEqual((w.labels[0].width(), w.labels[0].height()), (352, 416))

    def n90(self):
        import ngage_phone as phone
        self.app = QtWidgets.QApplication.instance() or QtWidgets.QApplication([])
        with patch.object(phone.ns, 'Qmp'):
            window = phone.Phone('test', 1, 'nokian90')
        window.timer.stop()
        window.qmp.cmd.reset_mock()
        return phone, window

    def test_rm42_capture_key_ignored(self):
        """The camera takes a picture only with both contacts of the key closed, the half-press one first."""
        _, window = self.n90()
        QtTest.QTest.keyClick(window, QtCore.Qt.Key.Key_F10)
        events = [c.kwargs['events'][0]['data'] for c in window.qmp.cmd.call_args_list]
        self.assertEqual([(e['key']['data'], e['down']) for e in events],
                         [('f14', True), ('f10', True), ('f10', False), ('f14', False)])

    def test_n90_positions(self):
        """One list, in the owner's order; every entry sets all three sensors, so no invalid mix is possible."""
        phone, window = self.n90()
        box = window.choice
        self.assertEqual([box.itemText(i) for i in range(box.count())],
                         ['Fold open', 'Camera mode', 'Fold closed', 'Imaging mode'])
        self.assertEqual(box.currentIndex(), 0)
        want = [(False, False, 180), (True, False, 90), (True, False, 180), (False, True, 180)]
        for i, sensors in enumerate(want):
            window.qmp.cmd.reset_mock()
            box.setCurrentIndex(i)
            window.set_choice(i)
            got = {c.kwargs['property']: c.kwargs['value'] for c in window.qmp.cmd.call_args_list}
            self.assertEqual((got['fold-closed'], got['twisted'], got['camera-angle']), sensors)

    def test_n90_displays_upright(self):
        """Main display landscape in Imaging mode, cover turned in Camera mode, colours untouched."""
        from PyQt6 import QtGui
        _, window = self.n90()
        box = window.choice
        for i, (cover, main) in enumerate([(0, 0), (1, 0), (0, 0), (0, 1)]):
            box.setCurrentIndex(i)
            window.set_choice(i)
            for (name, _, (w, h), sc), label, turned in zip(window.views, window.labels, (cover, main)):
                img = QtGui.QImage(w, h, QtGui.QImage.Format.Format_RGB32)
                img.fill(QtGui.QColor(10, 20, 30))
                img.setPixelColor(w - 1, 0, QtGui.QColor(200, 100, 50))      # the landscape picture's top left
                out = window.view_image(name, img)
                self.assertEqual((out.width(), out.height()), (h, w) if turned else (w, h))
                self.assertEqual((label.width(), label.height()), (out.width() * sc, out.height() * sc))
                self.assertEqual(out.pixelColor(0 if turned else w - 1, 0), QtGui.QColor(200, 100, 50))


if __name__ == '__main__':
    unittest.main()
