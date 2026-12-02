package org.qembian.hosted

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ChecksTest {
    private val MB = 1L shl 20
    private fun facts(
        abis: List<String> = listOf("arm64-v8a", "armeabi-v7a", "armeabi"),
        abis64: List<String> = listOf("arm64-v8a"),
        is64: Boolean = true,
        page: Long = 4096,
        sdk: Int = 35,
        kernel: String = "5.15.153-android14-11-gabcdef",
        lib: LibFacts = LibFacts("/data/app/x/lib/arm64/libsymbian.so", true, true, 11 * MB, "ok", true),
        fw: FirmwareFacts = FirmwareFacts("installed", "nokia-808-rm807", "", 0),
        pathLen: Int = 80,
        free: Long = 20_000 * MB,
        total: Long = 12_000 * MB,
        avail: Long = 5_000 * MB,
        lowRam: Boolean = false,
        powerSave: Boolean = false,
        notify: Boolean = true,
        abis32: List<String> = listOf("armeabi-v7a", "armeabi"),
        arch: String = "aarch64",
    ) = Facts(abis, abis64, arch, is64, page, sdk, "15", kernel, lib, fw, pathLen, free, 1024, total, avail, lowRam,
        powerSave, notify, 8, abis32)

    private fun level(f: Facts, id: String) = Checks.evaluate(f).first { it.id == id }.level

    @Test fun s23LikePhonePasses() {
        val all = Checks.evaluate(facts())
        assertTrue(all.joinToString { "${it.id}:${it.level}" }, all.all { it.level == Level.OK })
        assertTrue(Checks.canBoot(all))
    }

    @Test fun pageSize16kIsAnError() {
        val c = Checks.pageSize(facts(page = 16384))
        assertEquals(Level.ERROR, c.level)
        assertTrue(c.detail.contains("16 KB"))
        assertTrue(c.fix.contains("16 KB page size"))
        assertFalse(Checks.canBoot(Checks.evaluate(facts(page = 16384))))
    }

    @Test fun pageSize64kIsAnError() = assertEquals(Level.ERROR, level(facts(page = 65536), "pagesize"))

    // 2026-12-02 (multi-ABI APK, Android 10+): a 32-bit-only phone runs native ARM32; no ARM at all is still refused
    @Test fun no64BitArm() {
        val c = Checks.cpu(facts(abis = listOf("armeabi-v7a", "armeabi"), abis64 = emptyList(), is64 = false))
        assertEquals(Level.OK, c.level)
        assertTrue(c.detail.contains("native ARM32 only"))
        assertEquals(Level.ERROR, Checks.cpu(facts(abis = listOf("x86"), abis64 = emptyList(), abis32 = listOf("x86"))).level)
    }

    @Test fun thirtyTwoBitKernel() {
        // 2026-12-02: a 32-bit kernel ("armv7l") keeps user space below the 32-bit program's address (0xD0000000):
        // refused before the start; 32-bit Android on an arm64 kernel ("armv8l") runs
        val k32 = Checks.cpu(facts(abis = listOf("armeabi-v7a", "armeabi"), abis64 = emptyList(), is64 = false, arch = "armv7l"))
        assertEquals(Level.ERROR, k32.level)
        assertTrue(k32.detail.contains("32-bit Linux kernel"))
        assertEquals(Level.OK, Checks.cpu(facts(abis = listOf("armeabi-v7a", "armeabi"), abis64 = emptyList(), is64 = false,
            arch = "armv8l")).level)
    }

    @Test fun x86WithNativeBridge() {
        // an x86_64 emulator or Chromebook lists arm64-v8a through its translation layer, but not first
        val c = Checks.cpu(facts(abis = listOf("x86_64", "x86", "arm64-v8a"), abis64 = listOf("x86_64", "arm64-v8a")))
        assertEquals(Level.ERROR, c.level)
        assertTrue(c.detail.contains("native bridge"))
    }

    @Test fun thirtyTwoBitProcess() = assertEquals(Level.ERROR, Checks.cpu(facts(is64 = false)).level)

    @Test fun androidVersions() {
        assertEquals(Level.ERROR, level(facts(sdk = 28), "android"))
        assertEquals(Level.OK, level(facts(sdk = 29), "android"))
        assertEquals(Level.OK, level(facts(sdk = 30), "android"))
        assertEquals(Level.OK, level(facts(sdk = Checks.NEWEST_TESTED_SDK), "android"))
        assertEquals(Level.WARN, level(facts(sdk = Checks.NEWEST_TESTED_SDK + 1), "android"))
    }

    @Test fun kernelVersionParsing() {
        assertEquals(5 to 15, Checks.kernelVersion("5.15.153-android14-11-g1"))
        assertEquals(4 to 9, Checks.kernelVersion("4.9.337"))
        assertEquals(6 to 1, Checks.kernelVersion("6.1"))
        assertEquals(null, Checks.kernelVersion("unknown"))
    }

    @Test fun kernelLimits() {
        // before 4.17: native ARM32 only (hrt_cpu.c emulates MAP_FIXED_NOREPLACE); an arm64-only phone is refused
        assertEquals(Level.OK, level(facts(kernel = "4.14.190-perf"), "kernel"))
        assertEquals(Level.ERROR, level(facts(kernel = "4.14.190-perf", abis32 = emptyList()), "kernel"))
        assertEquals(Level.ERROR, level(facts(kernel = "3.10.84"), "kernel"))
        assertEquals(Level.OK, level(facts(kernel = "3.18.1"), "kernel"))          // memfd since 3.17: native ARM32
        assertEquals(Level.ERROR, level(facts(kernel = "3.18.1", abis32 = emptyList()), "kernel"))
        assertEquals(Level.OK, level(facts(kernel = "4.17.0"), "kernel"))
        assertEquals(Level.OK, level(facts(kernel = "4.19.157"), "kernel"))
        assertEquals(Level.WARN, level(facts(kernel = "weird"), "kernel"))
    }

    @Test fun libProblems() {
        val ok = facts().lib
        assertEquals(Level.ERROR, Checks.lib(facts(lib = ok.copy(exists = false))).level)
        assertTrue(Checks.lib(facts(lib = ok.copy(exists = false))).detail.contains("did not extract"))
        assertEquals(Level.ERROR, Checks.lib(facts(lib = ok.copy(executable = false))).level)
        assertEquals(Level.ERROR, Checks.lib(facts(lib = ok.copy(elf = "not arm64 code (machine 62)"))).level)
        assertTrue(Checks.lib(facts(lib = ok.copy(trailer = false))).detail.contains("kernel image"))
    }

    @Test fun firmwareStates() {
        assertEquals(Level.ERROR, level(facts(fw = FirmwareFacts("missing", "r", "", 0)), "firmware"))
        assertEquals(Level.WARN, level(facts(fw = FirmwareFacts("importable", "r", "/sdcard/x", 500 * MB)), "firmware"))
        assertEquals(Level.ERROR, level(facts(fw = FirmwareFacts("damaged", "r", "seed/nvmemory.img", 0)), "firmware"))
        // a pending import is a warning, not a refusal: the user can import first
        assertTrue(Checks.canBoot(Checks.evaluate(facts(fw = FirmwareFacts("importable", "r", "x", 1)))))
    }

    @Test fun pathLength() {
        assertEquals(Level.OK, level(facts(pathLen = 119), "paths"))
        assertEquals(Level.ERROR, level(facts(pathLen = 120), "paths"))
    }

    @Test fun storage() {
        assertEquals(Level.ERROR, level(facts(free = 100 * MB), "storage"))
        assertEquals(Level.WARN, level(facts(free = 800 * MB), "storage"))
        // the import's bytes count
        assertEquals(Level.ERROR, level(facts(free = 600 * MB, fw = FirmwareFacts("importable", "r", "x", 500 * MB)), "storage"))
        assertEquals(Level.OK, level(facts(free = 5000 * MB), "storage"))
    }

    @Test fun memory() {
        assertEquals(Level.ERROR, level(facts(total = 1500 * MB), "memory"))
        assertEquals(Level.WARN, level(facts(avail = 500 * MB), "memory"))
        assertEquals(Level.WARN, level(facts(lowRam = true), "memory"))
        assertEquals(Level.OK, level(facts(total = 0, avail = 0), "memory"))      // unknown: no verdict
    }

    @Test fun softWarnings() {
        assertEquals(Level.WARN, level(facts(powerSave = true), "power"))
        assertEquals(Level.INFO, level(facts(notify = false), "notify"))
        assertTrue(Checks.canBoot(Checks.evaluate(facts(powerSave = true, notify = false))))
    }

    @Test fun nucleusCodes() {
        assertEquals("pagesize", NucleusCodes.name(101))
        assertEquals("store", NucleusCodes.name(112))
        assertEquals(null, NucleusCodes.name(100))
        assertEquals(null, NucleusCodes.name(113))
        assertEquals(null, NucleusCodes.name(127))
        for (n in NucleusCodes.NAMES.drop(1)) assertFalse(n, NucleusCodes.explain(n).first.startsWith("Unknown"))
    }
}
