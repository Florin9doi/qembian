package org.qembian.hosted

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

// the same cases as tests/android_probe_test.py (the PC's parser)
class ProbeTest {
    private val sample = """
        PROBE 1 start ok pagesz=4096 hwcap=0x119ffb hwcap2=0x0 uid=0 release=6.18.63 machine=aarch64 min_addr=4096
        PROBE 1 host ok
        PROBE 2 lowmap info line=00008000-00009000_r--p_00000000_00:00_0
        PROBE 2 maps info lines=6 below_4g=1
        PROBE 2 reserve ok lo=0x1000 view=0xfffe00000000
        PROBE 3 memfd ok addr=0x3e000000 view=0xfffe3e000000
        PROBE 4 thread ok tid=49
        PROBE 4 affinity ok cpu=0
        PROBE 4 futex ok
        PROBE 5 fault-signal ok addr=0x3e100000
        PROBE 5 thread-signal ok
        PROBE 6 jit-run ok
        PROBE 6 unit-store ok via=memfd
        PROBE 6 jit-chain ok
        PROBE 7 image ok lo=0xd0000000 hi=0xd0a4d000 entry=0xd00ae17c
        PROBE 7 boot ok ms=0
        PROBE 7 process info name=efile.exe[100039e3]0001 ms=161
        HOSTED: some serial log line in between
        PROBE 7 process info name=EwSrv.exe[10003b20]0001 ms=10583
        PROBE 7 wserv ok ms=10583
    """.trimIndent().lines()

    @Test fun parse() {
        val p = Probe.parse("PROBE 2 reserve ok lo=0x1000 view=0xfffe00000000")!!
        assertEquals(2, p.step); assertEquals("reserve", p.check); assertEquals("ok", p.status)
        assertEquals(mapOf("lo" to "0x1000", "view" to "0xfffe00000000"), p.kv)
        assertEquals(emptyMap<String, String>(), Probe.parse("PROBE 1 host ok")!!.kv)
        assertEquals(mapOf("line" to "a=b"), Probe.parse("PROBE 2 lowmap info line=a=b")!!.kv)
        assertEquals("futex", Probe.parse("PROBE 4 futex ok\r\n")!!.check)
    }

    @Test fun notProbeLines() {
        for (s in listOf("", "HOSTED: x", "PROBE", "PROBE x host ok", "PROBE 1 host maybe", "PROBE 1 host ok novalue",
                "XPROBE 1 host ok", "PROBE 1 host ok =v")) assertNull(s, Probe.parse(s))
    }

    @Test fun fullBoot() {
        val s = Probe.summary(sample)
        assertNull(s.failure)
        assertEquals(7, s.lastStep)
        assertEquals(10583, s.milestones["wserv"])
        assertEquals(161, s.milestones["efile.exe[100039e3]0001"])
        assertEquals(listOf("00008000-00009000_r--p_00000000_00:00_0"), s.lowmaps)
        assertEquals("4096", s.start["pagesz"])
    }

    @Test fun firstFailureKept() {
        val s = Probe.summary(listOf("PROBE 1 start ok pagesz=16384", "PROBE 1 host fail code=pagesize pagesz=0x4000",
            "PROBE 6 probe fail code=jit"))
        assertEquals(Triple(1, "host", "pagesize"), s.failure)
        assertEquals(Triple(3, "memfd", "?"), Probe.summary(listOf("PROBE 3 memfd fail")).failure)
    }

    @Test fun truncated() {
        val s = Probe.summary(sample.take(8))
        assertEquals(4, s.lastStep); assertNull(s.failure)
    }

    @Test fun waitStatus() {
        assertEquals(Probe.End(101, null), Probe.decodeWaitStatus(101 shl 8))
        assertEquals(Probe.End(0, null), Probe.decodeWaitStatus(0))
        assertEquals(Probe.End(null, 31), Probe.decodeWaitStatus(31))
        assertEquals(Probe.End(null, 11), Probe.decodeWaitStatus(11 or 0x80))     // core dumped
    }

    @Test fun ends() {
        assertEquals("nucleus-check" to "pagesize", Probe.explainEnd(Probe.End(101, null)))
        assertEquals("nucleus-check" to "execmem", Probe.explainEnd(Probe.End(108, null)))
        assertEquals("exit", Probe.explainEnd(Probe.End(113, null)).first)
        val sys = Probe.explainEnd(Probe.End(null, 31))
        assertEquals("signal", sys.first); assertTrue(sys.second.contains("seccomp"))
        assertEquals("ok", Probe.explainEnd(Probe.End(0, null)).first)
        assertEquals("nucleus", Probe.explainEnd(Probe.End(127, null)).first)
        assertEquals("no-rom", Probe.explainEnd(Probe.End(77, null)).first)
        // S23 cold boot 2026-12-02 ended "exit code 3" after WSERV: hmodem.cpp's reset, said in words
        assertEquals("reset", Probe.explainEnd(Probe.End(3, null)).first)
        assertTrue(Probe.explainEnd(Probe.End(null, 9)).second.contains("killed"))
        assertEquals("SIGSEGV", Probe.explainEnd(Probe.End(null, 11)).second)
        assertEquals("signal 64", Probe.explainEnd(Probe.End(null, 64)).second)
    }

    // S23 2026-12-02: a boot ended by the start-up reset (exit 3) is started again, as the Pixel's service does;
    // never a start check, never one the user stopped, never forever
    @Test fun restartAfterStartupReset() {
        assertTrue(Phone.shouldRestart(Phone.Mode.BOOT, "reset", false, 0))
        assertTrue(Phone.shouldRestart(Phone.Mode.BOOT, "reset", false, Phone.MAX_RESTARTS - 1))
        assertFalse(Phone.shouldRestart(Phone.Mode.BOOT, "reset", false, Phone.MAX_RESTARTS))
        assertFalse(Phone.shouldRestart(Phone.Mode.BOOT, "reset", true, 0))
        assertFalse(Phone.shouldRestart(Phone.Mode.PREFLIGHT, "reset", false, 0))
        assertFalse(Phone.shouldRestart(Phone.Mode.BOOT, "signal", false, 0))
        assertFalse(Phone.shouldRestart(Phone.Mode.BOOT, "exit", false, 0))
    }
}
