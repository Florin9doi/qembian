// Probe.kt: the phone program's probe lines and how it ended (src/hosted/nucleus/nu_probe.h; the PC's copy is
// tools/hosted/android/probe.py, both tested on the same cases). Pure Kotlin.
package org.qembian.hosted

data class ProbeLine(val step: Int, val check: String, val status: String, val kv: Map<String, String>)

data class ProbeSummary(
    val lastStep: Int,
    val failure: Triple<Int, String, String>?,   // step, check, code
    val passed: List<String>,
    val lowmaps: List<String>,
    val start: Map<String, String>,
    val milestones: Map<String, Int>,             // name -> kernel ms (wserv, boot, process names)
)

object Probe {
    private val STATUSES = setOf("ok", "fail", "info")

    fun parse(s: String): ProbeLine? {
        val w = s.trim().split(' ')
        if (w.size < 4 || w[0] != "PROBE" || w[1].isEmpty() || !w[1].all { it.isDigit() } || w[3] !in STATUSES) return null
        val kv = LinkedHashMap<String, String>()
        for (x in w.drop(4)) {
            val i = x.indexOf('=')
            if (i <= 0) return null
            kv[x.substring(0, i)] = x.substring(i + 1)
        }
        return ProbeLine(w[1].toInt(), w[2], w[3], kv)
    }

    fun summary(lines: List<String>): ProbeSummary {
        var last = 0
        var failure: Triple<Int, String, String>? = null
        val passed = ArrayList<String>()
        val lowmaps = ArrayList<String>()
        var start: Map<String, String> = emptyMap()
        val milestones = LinkedHashMap<String, Int>()
        for (s in lines) {
            val p = parse(s) ?: continue
            last = maxOf(last, p.step)
            if (p.status == "fail" && failure == null) failure = Triple(p.step, p.check, p.kv["code"] ?: "?")
            else if (p.status == "ok") passed.add(p.check)
            if (p.check == "lowmap") lowmaps.add(p.kv["line"] ?: "")
            if (p.check == "start") start = p.kv
            val ms = p.kv["ms"]?.toIntOrNull()
            if (p.step >= 7 && ms != null) {
                val name = if (p.check == "process") p.kv["name"] ?: "?" else p.check
                milestones.putIfAbsent(name, ms)
            }
        }
        return ProbeSummary(last, failure, passed, lowmaps, start, milestones)
    }

    /** a decoded wait status: exitCode (exited) or signal (killed) */
    data class End(val exitCode: Int?, val signal: Int?)

    fun decodeWaitStatus(st: Int): End = if (st and 0x7f == 0) End((st shr 8) and 0xff, null) else End(null, st and 0x7f)

    private val SIGNALS = mapOf(4 to "SIGILL", 5 to "SIGTRAP", 6 to "SIGABRT", 7 to "SIGBUS", 9 to "SIGKILL",
        11 to "SIGSEGV", 15 to "SIGTERM", 31 to "SIGSYS")

    /** (kind, text): kinds ok, nucleus-check, nucleus, no-rom, signal, exit (the same as probe.py explain_end) */
    /** src/hosted/variant/hmodem.cpp HostPower: the phone asked its modem for a reset (start-up gave up) */
    const val RESET_EXIT = 3
    const val RESET_TEXT = "the phone reset itself during start-up (sysstatemgr asked the modem for a reset)"

    fun explainEnd(end: End): Pair<String, String> {
        end.signal?.let { s ->
            val n = SIGNALS[s] ?: "signal $s"
            return "signal" to when (s) {
                31 -> "$n: a system call is blocked by the app sandbox (seccomp)"
                9 -> "$n: killed (low memory killer or phantom process killer?)"
                else -> n
            }
        }
        val c = end.exitCode
        if (c == 0) return "ok" to "exited normally"
        NucleusCodes.name(c ?: -1)?.let { return "nucleus-check" to it }
        return when (c) {
            127 -> "nucleus" to "the loader stopped (see the log: NUCLEUS: ...)"
            77 -> "no-rom" to "no phone ROM (nk_rom.args missing or incomplete)"
            RESET_EXIT -> "reset" to RESET_TEXT
            else -> "exit" to "exit code $c"
        }
    }
}
