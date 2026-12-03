#!/usr/bin/env python3
"""The N9 bundle's start script (tools/hosted/n9/bundle.py START_SH).

Regression (N9 2026-12-02, "phone started before the GL server"): start.sh started kn_efile right after the GL
server; the SGX start takes seconds, WSERV found no GL device ("DisplayDriver no host GL device: software
rendering"), alf died with KErrNotSupported. The script must wait for the server's "device up" line before the
phone starts, and give up (no phone) when the server dies.
"""
import importlib.util, os, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location('n9bundle', os.path.join(ROOT, 'tools/hosted/n9/bundle.py'))
B = importlib.util.module_from_spec(spec)
spec.loader.exec_module(B)


class StartShTest(unittest.TestCase):
    def test_phone_starts_after_gl_device_up(self):
        sh = B.START_SH
        wait = sh.index('until grep -q "device up"')
        self.assertLess(sh.index('/q/glserver/glserver'), wait)
        self.assertLess(wait, sh.index('kn_efile" >'))

    def test_dead_gl_server_stops_the_start(self):
        loop = B.START_SH[B.START_SH.index('until grep -q "device up"'):B.START_SH.index('kn_efile" >')]
        self.assertIn('kill -0 $GLPID', loop)
        self.assertIn('exit 1', loop)

    def test_wait_is_bounded(self):
        loop = B.START_SH[B.START_SH.index('until grep -q "device up"'):]
        self.assertRegex(loop, r'\[ \$n -gt \d+ \]')

    # regression (N9 2026-12-02, "three GL servers"): stop's killall TERM left GL servers alive; a new start beside
    # them never got the panel (black). Stop must escalate to KILL, and start must stop old ones first.
    def test_stop_escalates_to_kill(self):
        body = B.START_SH[B.START_SH.index('stop() {'):B.START_SH.index('\n}\n', B.START_SH.index('stop() {'))]
        self.assertIn('killall -9 kn_efile glserver', body)

    def test_start_stops_old_servers_first(self):
        sh = B.START_SH
        self.assertLess(sh.index('\nstop '), sh.index('/q/glserver/glserver'))

    # regression (N9 2026-12-02, "wrong render-target layout"): Leste's SGX rev 1.2.1 GLES on the rev 1.2.5 chip drew
    # one line / garbage; the GL server must run on TI's ti335x stack with the name/heap shim
    def test_gl_server_runs_on_ti335x_stack_with_shim(self):
        sh = B.START_SH
        env = sh[sh.index('GLENV="'):sh.index('\n', sh.index('GLENV="'))]
        for want in ('MESA_LOADER_DRIVER_OVERRIDE=pvr', 'LD_LIBRARY_PATH=$TI/lib', 'LIBGL_DRIVERS_PATH=$TI/lib/dri',
                     'LD_PRELOAD=$TI/drmname-shim.so', 'DRMNAME_AS=tilcdc', 'DMAHEAP_AS=default_cma_region'):
            self.assertIn(want, env)
        self.assertRegex(sh, r'env \$GLENV (SYBORG_GL_DIAG_FILE=\S+ )?(\$\{GLXENV:-\} )?chroot')
        self.assertNotIn('LIBGL_ALWAYS_SOFTWARE', sh)     # owner 2026-12-02: never software GL on the N9

    # regression (N9 2026-12-02, "horizontal touch mirrored"): the host profile's transform is swap + invx
    def test_n9_touch_transform_mirrors_x(self):
        import tomllib
        prof = tomllib.load(open(os.path.join(ROOT, 'platform/hosts/nokia-n9.toml'), 'rb'))
        self.assertEqual(prof['display']['touch_transform'], 'swap,invx')

    # regression (N9 2026-12-02, "screen dead black"): no light service on the N9, the backlight stayed 0
    def test_gl_server_lights_the_panel(self):
        self.assertRegex(B.START_SH, r'--lit-brightness [1-9]\d*')

    # regression (N9 2026-12-02, "phone lost to OOM"): the 808 ran the phone out of memory and telnet/USB networking died
    # with it. Both processes go into a memory-capped cgroup at OOM score +1000, the cap leaving a reserve
    def test_808_and_gl_server_are_memory_contained(self):
        sh = B.START_SH
        self.assertIn('memory.max', sh)
        self.assertRegex(sh, r'RESERVE_MB:-\d+')
        gl = sh.index('GLPID=$!')
        self.assertIn('contain $GLPID', sh[gl:gl + 200])
        kn = sh.index('kn_efile" >')
        self.assertIn('contain $PHPID', sh[kn:kn + 120])
        self.assertIn('echo 1000 > /proc/$1/oom_score_adj', sh)

    # 2026-12-03 ("GL server queues behind Symbian threads"): on the one-CPU N9 the GL server runs SCHED_FIFO (the
    # host profile's [glserver] rt_priority) and start.sh turns the kernel's RT throttling on before it starts (this
    # kernel had it off; the server refuses FIFO without it)
    def test_rt_throttling_on_before_gl_server(self):
        sh = B.START_SH
        on = sh.index('echo 950000 > /proc/sys/kernel/sched_rt_runtime_us')
        self.assertLess(on, sh.index('/q/glserver/glserver'))
        self.assertIn('@SCHEDARGS@', sh[sh.index('/q/glserver/glserver'):sh.index('GLPID=$!')])

    def test_n9_profile_runs_gl_server_real_time(self):
        import tomllib
        prof = tomllib.load(open(os.path.join(ROOT, 'platform/hosts/nokia-n9.toml'), 'rb'))
        self.assertGreater(prof['glserver']['rt_priority'], 0)
        self.assertLess(prof['glserver']['rt_priority'], 50)     # below the kernel's own RT threads

    def test_init_protects_the_way_in(self):
        init = open(os.path.join(ROOT, 'tools/hosted/n9/init')).read()
        prot = init[init.index('oom_score_adj') - 200:init.index('oom_score_adj')]
        for d in ('watchdog', 'telnetd', 'udhcpd', 'charge.sh'):
            self.assertIn(d, prot)
        self.assertIn('-1000', init)

    def test_phoneenv_reaches_the_phone_program(self):
        sh = B.START_SH
        line = sh[sh.index('env -i HTEST=1'):sh.index('kn_efile" >')]
        self.assertIn('${PHONEENV:-}', line)

    # regression (N9 2026-12-02, "250 ms per frame in eglMakeCurrent"): no window surface switch per frame: the
    # window stays bound to one context, the server's (--window-bound) or the present thread's (--present-thread)
    def test_gl_server_keeps_the_window_bound(self):
        sh = B.START_SH
        srv = sh[sh.index('/q/glserver/glserver'):sh.index('GLPID=$!')]
        self.assertIn('--dummy-surface @SURFARGS@', srv)
        self.assertEqual(B.surf_args({}), '${GLSURF:---window-bound}')
        self.assertEqual(B.surf_args({'glserver': {'present_thread': True}}), '${GLSURF:---present-thread}')

    # 2026-12-03 ("eglSwapBuffers holds the server ~21 ms a frame"): TI's swap waits for the GPU to finish the frame;
    # the N9 swaps on a present thread so the server answers the phone meanwhile (menu scroll 15.4 -> 19.2 fps)
    def test_n9_presents_on_its_own_thread(self):
        import tomllib
        prof = tomllib.load(open(os.path.join(ROOT, 'platform/hosts/nokia-n9.toml'), 'rb'))
        self.assertTrue(prof['glserver'].get('present_thread'))
        self.assertIn('--present-thread', B.surf_args(prof))

    # N9 2026-12-02, "two full-screen passes per frame": the layers are composed straight into the panel's window
    # (verified on the phone: the replayed 808 frame read back equal to the old path, 4.5 -> 5.1 frames/s)
    def test_gl_server_composes_straight_into_the_window(self):
        self.assertIn('--compose-direct', B.START_SH)
        self.assertIn('--window-bound', B.START_SH)      # compose_direct needs the window bound


    # regression (N9 2026-12-02, "language change: the restart hung"): the 808's restart exits kn_efile with 3; start.sh
    # had already ended, PID 1 (a shell) reaps no orphans, the 808 stayed a zombie and nothing started it again. The
    # script's tail runs here under sh with a fake phone (exit CODE after a moment) and a fake GL server (a sleep).
    def run_tail(self, code, resets=0, up_min=120):
        sh = B.START_SH
        tail = sh[sh.index('PHPID=$!'):]
        d = tempfile.mkdtemp()
        with open(os.path.join(d, 'start.sh'), 'w') as f:
            f.write('echo "restarted resets=$QEMBIAN_RESETS"\n')
        script = ('B=%s; RUN=%s; contain() { :; }; usleep() { sleep 0.05; }\n'
                  'sleep 30 & GLPID=$!; echo "gl $GLPID"\n'
                  '(sleep 0.2; exit %d) &\n' % (d, d, code)) + tail.replace('@DEVICE@', 'dev')
        env = dict(os.environ, RESET_MIN_S=str(up_min), QEMBIAN_RESETS=str(resets))
        r = subprocess.run(['sh', '-c', script], capture_output=True, text=True, timeout=20, env=env)
        gl = int(r.stdout.split('gl ')[1].split()[0])
        gl_alive = os.path.exists('/proc/%d' % gl) and 'Z' not in open('/proc/%d/stat' % gl).read().split()[2]
        return r.returncode, r.stdout, gl_alive

    def test_reset_starts_again_and_stops_the_gl_server(self):
        rc, out, gl = self.run_tail(3, up_min=0)
        self.assertIn('exit 3', out)
        self.assertIn('restarted resets=0', out)
        self.assertFalse(gl)

    def test_switch_off_does_not_start_again(self):
        rc, out, gl = self.run_tail(0)
        self.assertNotIn('restarted', out)
        self.assertFalse(gl)

    def test_killed_phone_does_not_start_again(self):
        rc, out, gl = self.run_tail(143)
        self.assertNotIn('restarted', out)

    def test_quick_resets_count_and_a_boot_loop_stops(self):
        rc, out, gl = self.run_tail(3, resets=1)
        self.assertIn('restarted resets=2', out)
        rc, out, gl = self.run_tail(3, resets=2)
        self.assertNotIn('restarted', out)
        self.assertEqual(rc, 1)


if __name__ == '__main__':
    unittest.main()
