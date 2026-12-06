"""The R380 window's closed-flip keys (eka1/tools/ngage_phone.py R380_FLIP_KEYS), read without Qt.

Regression r380_arrow_up_down: the arrow up key did nothing and arrow down moved up. The points were guessed as a row
(up (210,60), down (180,60)); measured in the Phone menu list they are a cross: up (180,60), down (150,60), left
(180,30), right (180,90), and (210,60) does nothing.
Run: python3 -m unittest -v tests/r380_flip_keys_test.py
"""
import ast
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parent.parent / 'eka1/tools/ngage_phone.py'


def flip_keys():
    for node in ast.parse(SRC.read_text()).body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], 'id', '') == 'R380_FLIP_KEYS':
            return ast.literal_eval(node.value)
    raise AssertionError('R380_FLIP_KEYS not found')


class R380FlipKeys(unittest.TestCase):
    def test_r380_arrow_up_down(self):
        pts = {k[0]: k[1] for row in flip_keys() for k in row if k}
        self.assertEqual(pts['▲'], (180, 60))
        self.assertEqual(pts['▼'], (150, 60))
        self.assertEqual(pts['◀'], (180, 30))
        self.assertEqual(pts['▶'], (180, 90))
        self.assertNotIn((210, 60), pts.values())

    def test_points_unique(self):
        pts = [k[1] for row in flip_keys() for k in row if k]
        self.assertEqual(len(pts), len(set(pts)))


if __name__ == '__main__':
    unittest.main()
