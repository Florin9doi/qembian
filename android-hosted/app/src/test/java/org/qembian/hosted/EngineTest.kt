package org.qembian.hosted

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class EngineTest {
    // the S23 Ultra (SM-S918B), read 2026-12-02: A510 0-2, A715 3-4, A710 5-6, X3 7; aarch32_el0 = 0-2,5-6
    private val s23Freq = mapOf(0 to 2016000L, 1 to 2016000L, 2 to 2016000L, 3 to 2803200L, 4 to 2803200L,
        5 to 2803200L, 6 to 2803200L, 7 to 3360000L)
    private fun facts(abis32: List<String> = listOf("armeabi-v7a", "armeabi"), el0: String? = "0-2,5-6", cpus: Int = 8,
                      freq: Map<Int, Long> = s23Freq, lib32: String = "ok") = EngineFacts(abis32, el0, cpus, freq, lib32)

    @Test fun cpuList() {
        assertEquals(listOf(0, 1, 2, 5, 6), Engines.parseCpuList("0-2,5-6\n"))
        assertEquals(listOf(3), Engines.parseCpuList("3"))
        assertEquals(emptyList<Int>(), Engines.parseCpuList(""))
        assertEquals(listOf(1), Engines.parseCpuList("x,1,4-2"))      // bad parts skipped
    }

    @Test fun s23RunsNative32OnItsA710() {
        val c = Engines.choose(facts())
        assertEquals(Engine.NATIVE32, c.engine)
        assertEquals(listOf(0, 1, 2, 5, 6), c.cpus32)
        assertEquals(6, c.pin)                 // the fastest 32-bit core (A710), never the X3 (cpu 7, 64-bit only)
        assertTrue(c.why.contains("5 of 8"))
    }

    @Test fun xlatPinsTheFastestCore() {
        val c = Engines.choose(facts(), "xlat64")
        assertEquals(Engine.XLAT64, c.engine)
        assertEquals(7, c.pin)
    }

    @Test fun arm64OnlyPhoneTranslates() {
        val c = Engines.choose(facts(abis32 = emptyList(), el0 = null))
        assertEquals(Engine.XLAT64, c.engine)
        assertTrue(c.why.contains("no 32-bit code"))
        // asked for native, still translated, and says why
        assertEquals(Engine.XLAT64, Engines.choose(facts(abis32 = emptyList()), "native32").engine)
    }

    @Test fun noSysfsListMeansEveryCore() {
        val c = Engines.choose(facts(el0 = null, cpus = 4, freq = emptyMap()))
        assertEquals(Engine.NATIVE32, c.engine)
        assertEquals(listOf(0, 1, 2, 3), c.cpus32)
        assertEquals(3, c.pin)                 // no frequencies: the highest number
    }

    @Test fun missing32BitProgram() {
        val c = Engines.choose(facts(lib32 = "missing"))
        assertEquals(Engine.XLAT64, c.engine)
        assertTrue(c.why.contains("missing"))
    }

    @Test fun elf32Header() {
        val h = ByteArray(52)
        h[0] = 0x7f; h[1] = 'E'.code.toByte(); h[2] = 'L'.code.toByte(); h[3] = 'F'.code.toByte()
        h[4] = 1; h[5] = 1; h[16] = 2; h[18] = 40
        assertEquals("ok", ElfCheck.header32(h))
        h[18] = 183.toByte()
        assertTrue(ElfCheck.header32(h).startsWith("not ARM"))
        h[4] = 2
        assertEquals("not a 32-bit ELF", ElfCheck.header32(h))
    }

    @Test fun failedNativeIsRemembered() {
        val c = Engines.choose(facts().copy(native32Failed = "signal SIGILL"))
        assertEquals(Engine.XLAT64, c.engine)
        assertTrue(c.why.contains("SIGILL"))
        assertEquals(7, c.pin)
        // by hand it is tried again
        assertEquals(Engine.NATIVE32, Engines.choose(facts().copy(native32Failed = "x"), "native32").engine)
    }

    @Test fun fallBackOnlyWhenTheKernelNeverRan() {
        assertTrue(Engines.shouldFallBack(Engine.NATIVE32, "signal", kernelRan = false, stopped = false))
        assertTrue(Engines.shouldFallBack(Engine.NATIVE32, "spawn", kernelRan = false, stopped = false))
        assertFalse(Engines.shouldFallBack(Engine.NATIVE32, "reset", kernelRan = true, stopped = false))   // the phone's own end
        assertFalse(Engines.shouldFallBack(Engine.NATIVE32, "signal", kernelRan = false, stopped = true))  // Stop
        assertFalse(Engines.shouldFallBack(Engine.NATIVE32, "ok", kernelRan = false, stopped = false))
        assertFalse(Engines.shouldFallBack(Engine.XLAT64, "signal", kernelRan = false, stopped = false))
    }

    // a 32-bit-only phone (armv7, or 32-bit Android on an arm64 CPU): native, never the translator, no fallback to it
    @Test fun only32BitPhone() {
        val f = EngineFacts(listOf("armeabi-v7a", "armeabi"), null, 4, mapOf(0 to 1_400_000L), "ok", has64 = false)
        assertEquals(Engine.NATIVE32, Engines.choose(f).engine)
        assertEquals(Engine.NATIVE32, Engines.choose(f, "xlat64").engine)
        assertEquals(Engine.NATIVE32, Engines.choose(f.copy(native32Failed = "SIGILL")).engine)
        assertEquals(false, Engines.shouldFallBack(Engine.NATIVE32, "signal", false, false, has64 = false))
    }
}
