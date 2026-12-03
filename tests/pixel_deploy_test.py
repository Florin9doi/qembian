#!/usr/bin/env python3
"""tools/hosted/pixel/deploy.sh syncs the bundle without touching what the phone made itself.
Bug 2026-12-01 (test_deploy_keeps_phone_build_dir): `rsync --delete` tried to remove the phone's build/ (glserver, made
as root by `run.sh build-gl`) and root-owned __pycache__, failed with code 23 (Permission denied) and set -e stopped the
deploy before build-gl and the restart. The rsync is run here on two local directories with the script's options.
  python3 tests/pixel_deploy_test.py"""
import os, re, shlex, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Deploy(unittest.TestCase):
    def test_deploy_keeps_phone_build_dir(self):
        src = open(os.path.join(ROOT, 'tools/hosted/pixel/deploy.sh')).read()
        line = next(l for l in src.splitlines() if l.strip().startswith('rsync -aS'))
        opts = [o for o in shlex.split(line.split('"${EXCL[@]}"')[0])[1:]]
        self.assertIn('--delete', opts)
        with tempfile.TemporaryDirectory() as t:
            b, d = os.path.join(t, 'bundle'), os.path.join(t, 'dest')
            os.makedirs(os.path.join(b, 'tools'))
            open(os.path.join(b, 'run.sh'), 'w').write('new\n')
            for f in ('build/hosted/glserver/glserver', 'tools/__pycache__/x.pyc', 'stale.txt'):
                os.makedirs(os.path.dirname(os.path.join(d, f)) or d, exist_ok=True)
                open(os.path.join(d, f), 'w').write('phone\n')
            r = subprocess.run(['rsync'] + opts + [b + '/', d + '/'], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue(os.path.exists(os.path.join(d, 'build/hosted/glserver/glserver')), 'the phone build kept')
            self.assertTrue(os.path.exists(os.path.join(d, 'tools/__pycache__/x.pyc')))
            self.assertFalse(os.path.exists(os.path.join(d, 'stale.txt')), 'stale bundle files still deleted')
            self.assertEqual(open(os.path.join(d, 'run.sh')).read(), 'new\n')


if __name__ == '__main__':
    unittest.main()
