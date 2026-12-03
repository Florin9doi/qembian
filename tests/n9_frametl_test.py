#!/usr/bin/env python3
"""tools/hosted/n9/frametl.py + frametl.sh (2026-12-03, the frame timeline): the files the phone script writes are the
files the driver pulls and analyses; the dump trigger and the trace environment match the rings' switches
(kn_efile SCHEDTRACE/GLTRACE, glserver SYBORG_GL_TRACE); the analysis runs on a pulled directory (a synthetic one
from tests/n9_frametrace_test.py's present-thread case). No phone needed."""
import importlib.util, os, re, shutil, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
N9 = os.path.join(ROOT, 'tools/hosted/n9')


class FrameTl(unittest.TestCase):
    def setUp(self):
        self.sh = open(os.path.join(N9, 'frametl.sh')).read()
        self.py = open(os.path.join(N9, 'frametl.py')).read()

    def test_pulled_files_are_written(self):
        pulled = re.search(r"for f in \(([^)]*)\):", self.py).group(1)
        for f in re.findall(r"'([^']+)'", pulled):
            self.assertIn('$O/' + f, self.sh, f)

    def test_trace_switches(self):
        self.assertIn('SYBORG_GL_TRACE=/run/qembian/gl.trace', self.py)
        self.assertIn('SCHEDTRACE=1 GLTRACE=1', self.py)
        self.assertIn('$RUNQ/gl.trace', self.sh)
        self.assertIn('seek=128', self.sh)                      # phone.shm 0x80: the diagnosis word
        self.assertIn('PHONEDIAG end', self.sh)

    def test_shell_syntax(self):
        self.assertEqual(subprocess.run(['sh', '-n', os.path.join(N9, 'frametl.sh')]).returncode, 0)

    def test_analyse_a_pulled_directory(self):
        spec = importlib.util.spec_from_file_location('ft', os.path.join(ROOT, 'tests/n9_frametrace_test.py'))
        ft = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ft)
        d = tempfile.mkdtemp()
        p1, p2, p3 = ft.write_pt(d)
        out = tempfile.mkdtemp()
        lab = os.path.join(out, 'x')
        os.makedirs(lab)
        for src, dst in ((p1, 'phone-diag.log'), (p2, 'gl-trace.txt'), (p3, 'hwperf.txt')):
            shutil.copy(src, os.path.join(lab, dst))
        open(os.path.join(lab, 'clocks.txt'), 'w').write('probes kernel server gpu\nbuild diag\n')
        spec = importlib.util.spec_from_file_location('frametl', os.path.join(N9, 'frametl.py'))
        tl = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tl)
        tl.OUT = out
        tl.analyse('x')
        rep = open(os.path.join(lab, 'report.txt')).read()
        self.assertIn('W_SLOT', rep)
        self.assertIn('GPU busy per frame', rep)
        self.assertTrue(os.path.getsize(os.path.join(lab, 'timeline.json')) > 100)



def load_tl(out):
    spec = importlib.util.spec_from_file_location('frametl', os.path.join(N9, 'frametl.py'))
    tl = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tl)
    tl.OUT = out
    return tl


def pulled(out, lab, build, probes, fps, files=None, ctr=None):
    d = os.path.join(out, lab)
    os.makedirs(d)
    open(os.path.join(d, 'clocks.txt'), 'w').write('probes %s\nbuild %s\n' % (probes, build))
    ub = 'uibench %s: %d frames in 10.0 s = %.1f fps\n' % (lab, int(fps * 10), fps)
    for k, v in (ctr or {}).items():
        ub += '%-16s %8.0f/s\n' % (k, v)
    open(os.path.join(d, 'uibench.txt'), 'w').write(ub)
    for f, text in (files or {}).items():
        open(os.path.join(d, f), 'w').write(text)
    return d


class Probes(unittest.TestCase):
    """the plan's single-probe runs (docs/research/n9-frame-timeline-plan.md): each probe's analysis alone, its
    cross-check against uibench's counters, and the cost table against the release build with no probe"""

    def setUp(self):
        self.out = tempfile.mkdtemp()
        self.tl = load_tl(self.out)

    def tearDown(self):
        shutil.rmtree(self.out)

    def kernel_log(self, switches_per_s=100, gl_per_s=20, secs=2):
        lines = ['PHONEDIAG begin', 'THREADMAP 00000a01 WSERV', 'THREADMAP 00000b02 alf']
        for i in range(switches_per_s * secs):
            t = 1000.0 + i / float(switches_per_s)
            lines.append('SCHED %.6f %08x %08x' % (t, 0xa01 if i % 2 else 0xb02, 0xb02 if i % 2 else 0xa01))
        for i in range(gl_per_s * secs):
            lines.append('GLREQ %.6f %d us reg 4 write thread 00000b02' % (1000.0 + i / float(gl_per_s), 300 + i))
        lines.append('PHONEDIAG end')
        return '\n'.join(lines) + '\n'

    def test_kernel_only_shares_and_round_trips(self):
        self.tl.OUT = self.out
        d = pulled(self.out, 'k', 'release', 'kernel', 19.0, {'phone-diag.log': self.kernel_log()},
                   {'Switches': 100, 'GlRequests': 20})
        self.tl.analyse('k')
        rep = open(os.path.join(d, 'report.txt')).read()
        self.assertIn('kernel rings alone', rep)
        self.assertRegex(rep, r'5\d\.\d%  (WSERV|alf)')               # two threads, about half each
        self.assertRegex(rep, r'20\.\d +\d+ +\d+ .*alf')             # 20 round trips a second, all alf's
        self.assertIn('ok   EKA2 switches', rep)
        self.assertIn('ok   GL round trips', rep)
        self.assertNotIn('server ring alone', rep)

    def test_crosscheck_flags_a_ring_that_lost_events(self):
        # the ring holds half the switches the counter saw: the probe is broken (plan: > 10% off)
        d = pulled(self.out, 'k', 'release', 'kernel', 19.0, {'phone-diag.log': self.kernel_log(50, 20)},
                   {'Switches': 100, 'GlRequests': 20})
        self.tl.analyse('k')
        rep = open(os.path.join(d, 'report.txt')).read()
        self.assertIn('OFF  EKA2 switches', rep)
        self.assertIn('ok   GL round trips', rep)

    def test_server_only_intervals_and_frames(self):
        ev = []
        for f in range(40):                                   # a frame every 50 ms: request 2 ms, swap 5 ms
            t = 5000000 + f * 50000
            ev += [(t, 'REQ', 0), (t + 2000, 'REQ_END', 0), (t + 3000, 'SWAP', 0), (t + 8000, 'SWAP_END', 0),
                   (t + 8100, 'COMPOSE', 0)]
        text = ''.join('GLS %d.%06d %s %x\n' % (t // 1000000, t % 1000000, n, a) for t, n, a in ev)
        d = pulled(self.out, 's', 'diag', 'server', 20.0, {'gl-trace.txt': text})
        self.tl.analyse('s')
        rep = open(os.path.join(d, 'report.txt')).read()
        self.assertIn('server ring alone', rep)
        self.assertRegex(rep, r'request +\S+/s +median +2\.00 ms')
        self.assertRegex(rep, r'server swap +\S+/s +median +5\.00 ms')
        self.assertIn('frame intervals (compositions <= 500 ms apart): 39, median 50.0 ms', rep)
        self.assertNotIn('kernel rings alone', rep)

    def test_gpu_probe_without_events_is_flagged(self):
        d = pulled(self.out, 'g', 'release', 'gpu', 19.0, {'hwperf.txt': ''})
        self.tl.analyse('g')
        self.assertIn('OFF  GPU events: 0', open(os.path.join(d, 'report.txt')).read())

    def test_no_probe_run_has_no_ring_analysis(self):
        d = pulled(self.out, 'n', 'release', 'none', 19.0)
        self.tl.analyse('n')
        rep = open(os.path.join(d, 'report.txt')).read()
        self.assertNotIn('cross-checks', rep)
        self.assertNotIn('alone', rep)

    def run_overhead(self, prefix=''):
        import contextlib, io
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = self.tl.overhead(prefix)
        return rc, buf.getvalue()

    def test_overhead_table(self):
        for i, f in enumerate((19.0, 20.0, 21.0, 20.0)):
            pulled(self.out, 'r0-%d' % (i + 1), 'release', 'none', f)
        for i, f in enumerate((18.0, 19.0, 19.0, 18.0)):
            pulled(self.out, 'r2-%d' % (i + 1), 'release', 'kernel', f)
        pulled(self.out, 'other', 'diag', 'server', 10.0)
        rc, out = self.run_overhead('r')
        self.assertEqual(rc, 0)
        base = [l for l in out.splitlines() if l.startswith('release  none')][0].split()
        self.assertEqual(base[2:4], ['4', '20.00'])
        self.assertEqual(base[4], '0.82')                       # sd of 19, 20, 21, 20
        self.assertEqual(base[-1], '+0.0%')
        k = [l for l in out.splitlines() if l.startswith('release  kernel')][0].split()
        self.assertEqual(k[-1], '-7.5%')                       # 18.5 against 20
        self.assertNotIn('diag', out)                          # the prefix leaves 'other' out

    def test_overhead_without_baseline_says_so(self):
        pulled(self.out, 'a', 'diag', 'server', 18.0)
        rc, out = self.run_overhead()
        self.assertIn('no release build run without probes', out)

    def test_start_rejects_unknown_probe_and_release_server_probe(self):
        r = subprocess.run([sys.executable, os.path.join(N9, 'frametl.py'), 'start', '--probes=kernal'],
                           capture_output=True, text=True)
        self.assertIn('unknown probe kernal', r.stderr)
        r = subprocess.run([sys.executable, os.path.join(N9, 'frametl.py'), 'start', '--probes=server',
                            '--build=release'], capture_output=True, text=True)
        self.assertIn('needs the measurement build', r.stderr)

    def test_phone_script_records_probes_and_build(self):
        sh = open(os.path.join(N9, 'frametl.sh')).read()
        self.assertIn('echo "probes $P"', sh)
        self.assertIn('frametl.build', sh)
        self.assertIn('HWPERF_POLL_MS=10', sh)


if __name__ == '__main__':
    unittest.main()
