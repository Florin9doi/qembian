// Engine.kt: which phone program runs the 808. NATIVE32: the 32-bit kn_efile (libsymbian32.so), the phone's ARM code
// executed by the CPU itself; only where the kernel runs AArch32 code at EL0 (Build.SUPPORTED_32_BIT_ABIS, and
// /sys/devices/system/cpu/aarch32_el0 on phones where only some cores can: the S23's A510 + A710, not its X3 + A715).
// XLAT64: the a64 kn_efile with the translator (libsymbian.so), for arm64-only phones. The choice and its reason are
// shown on the start screen; adb can force one (--es engine native32|xlat64). Pure (unit-tested): DeviceFacts reads.
package org.qembian.hosted

enum class Engine(val id: String, val lib: String, val title: String) {
    NATIVE32("native32", "libsymbian32.so", "native ARM32"),
    XLAT64("xlat64", "libsymbian.so", "translated to arm64"),
}

data class EngineFacts(
    val abis32: List<String>,        // Build.SUPPORTED_32_BIT_ABIS
    val aarch32El0: String?,         // /sys/devices/system/cpu/aarch32_el0 (null: no file = every core, or no AArch32)
    val cpus: Int,
    val maxFreqKhz: Map<Int, Long>,  // cpuN/cpufreq/cpuinfo_max_freq, the cores that have one
    val lib32: String,               // ElfCheck.header32 of libsymbian32.so: "ok", "missing" or why not
    val native32Failed: String? = null,   // how the 32-bit program died before its kernel ran on this phone (kept)
    val has64: Boolean = true,            // Build.SUPPORTED_64_BIT_ABIS not empty: the translator can run
)

data class EngineChoice(val engine: Engine, val why: String, val cpus32: List<Int>, val pin: Int)

object Engines {
    /** "0-2,5-6" -> [0, 1, 2, 5, 6]; blank or bad parts are skipped */
    fun parseCpuList(s: String): List<Int> = s.trim().split(',').flatMap { part ->
        val p = part.trim()
        val dash = p.indexOf('-')
        when {
            p.isEmpty() -> emptyList()
            dash > 0 -> {
                val a = p.substring(0, dash).toIntOrNull()
                val b = p.substring(dash + 1).toIntOrNull()
                if (a == null || b == null || b < a) emptyList() else (a..b).toList()
            }
            else -> listOfNotNull(p.toIntOrNull())
        }
    }.distinct().sorted()

    /** the cores that run 32-bit code: none without a 32-bit ABI; the sysfs list on asymmetric phones; else all */
    fun cpus32(f: EngineFacts): List<Int> = when {
        f.abis32.none { it == "armeabi-v7a" || it == "armeabi" } -> emptyList()
        f.aarch32El0 != null -> parseCpuList(f.aarch32El0)
        else -> (0 until f.cpus).toList()
    }

    /** the core for the nanothreads (HPIN): the fastest of [cpus] by max frequency, the highest number on a tie */
    fun fastest(cpus: List<Int>, freq: Map<Int, Long>): Int =
        cpus.maxWithOrNull(compareBy<Int>({ freq[it] ?: 0L }, { it })) ?: 0

    /** native ARM32 where the phone can, else the translator; [force] = "native32" / "xlat64" (adb), else automatic */
    fun choose(f: EngineFacts, force: String? = null): EngineChoice {
        val c32 = cpus32(f)
        val all = (0 until f.cpus).toList()
        val x = EngineChoice(Engine.XLAT64, "", c32, fastest(all, f.maxFreqKhz))
        val n = EngineChoice(Engine.NATIVE32, "", c32, fastest(c32, f.maxFreqKhz))
        // a 32-bit-only phone (armv7, or 32-bit Android): no translator, whatever else is asked
        if (!f.has64) return n.copy(why = "32-bit phone: the CPU runs the phone's ARM code itself (no translator here)")
        if (force == Engine.XLAT64.id) return x.copy(why = "chosen by hand")
        val can = when {
            c32.isEmpty() -> "this phone's CPU or Android runs no 32-bit code"
            f.lib32 != "ok" -> "the app has no usable 32-bit phone program (${f.lib32})"
            else -> null
        }
        val failed = f.native32Failed?.let { "native ARM32 failed on this phone ($it)" }
        if (force == Engine.NATIVE32.id)
            return if (can == null) n.copy(why = "chosen by hand") else x.copy(why = "native ARM32 asked for, but $can")
        if (can != null) return x.copy(why = can)
        if (failed != null) return x.copy(why = failed)
        val part = if (c32.size < f.cpus) " (on ${c32.size} of ${f.cpus} cores: ${c32.joinToString(",")})" else ""
        return n.copy(why = "the CPU runs the phone's ARM code itself$part")
    }

    /** a native boot that died before its kernel ran ("PROBE 7 boot"): the 32-bit program cannot run here (exec
     *  refused, SIGILL, a sandbox kill...); the app boots translated instead and remembers it. Not after Stop, not a
     *  failure of the phone itself (the kernel ran), not a start check. */
    fun shouldFallBack(e: Engine, kind: String, kernelRan: Boolean, stopped: Boolean, has64: Boolean = true) =
        e == Engine.NATIVE32 && kind != "ok" && !kernelRan && !stopped && has64
}
