// Phone.kt: runs the phone program (nativeLibraryDir/libsymbian.so) as a child process and keeps what it reports:
// the probe lines (PROBE_FD=3, src/hosted/nucleus/nu_probe.h), the serial log, how it ended, and a report per run
// (docs/hosted-eka2/android/m1-report.md is made from them). One run at a time.
package org.qembian.hosted

import android.content.Context
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import android.util.Log
import java.io.File
import java.io.RandomAccessFile
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.CopyOnWriteArrayList

object Native {
    init { System.loadLibrary("hostedjni") }
    @JvmStatic external fun spawn(path: String, argv: Array<String>, envp: Array<String>, log: String): LongArray
    @JvmStatic external fun waitExit(pid: Int): Int
    @JvmStatic external fun kill(pid: Int, sig: Int): Int
    @JvmStatic external fun pageSize(): Long
}

object Phone {
    const val TAG = "qembian-hosted"
    enum class Mode { PREFLIGHT, BOOT }
    enum class State { IDLE, RUNNING, ENDED }

    @Volatile var state = State.IDLE; private set
    @Volatile var mode = Mode.PREFLIGHT; private set
    @Volatile var pid = 0; private set
    @Volatile var endKind = ""; private set
    @Volatile var endText = ""; private set
    @Volatile var cold = false; private set
    @Volatile var engine = EngineChoice(Engine.XLAT64, "", emptyList(), 0); private set
    @Volatile var logFile: File? = null; private set
    @Volatile var reportFile: File? = null; private set
    /** boots restarted after a start-up reset (exit 3), as the Pixel's qembian.service does (Restart=on-failure) */
    @Volatile var restarts = 0; private set
    const val MAX_RESTARTS = 3
    @Volatile private var stopRequested = false
    /** adb's boot action: what to run once the start check has passed (set by MainActivity, run when the check ends) */
    @Volatile var afterCheck: (() -> Unit)? = null
    private var lastCtx: Context? = null
    private var lastFw: Firmware? = null
    private var lastEngine: EngineChoice? = null
    val lines = CopyOnWriteArrayList<String>()          // probe lines as received
    val appMs = CopyOnWriteArrayList<Long>()            // app time (ms since spawn) of each line
    private var t0 = 0L
    private lateinit var info: String

    fun runDir(ctx: Context): File = (ctx.getExternalFilesDir("run") ?: File(ctx.filesDir, "run")).also { it.mkdirs() }
    fun storeDir(ctx: Context) = File(ctx.filesDir, "xlat").also { it.mkdirs() }

    fun storeUnits(ctx: Context) = storeDir(ctx).listFiles { f -> f.name.endsWith(".xu") }?.size ?: 0

    fun summary() = Probe.summary(lines)

    /** the child's environment: what the Pixel's run.sh gives it (tools/hosted/device-bundle.py), app paths */
    /** why this boot has no screen (the GL server), or null */
    @Volatile var glProblem: String? = null; private set

    fun environment(ctx: Context, fw: Firmware, e: EngineChoice, gl: Boolean = false): Array<String> {
        val shm = File(ctx.filesDir, "run/phone.shm")
        shm.parentFile?.mkdirs()
        RandomAccessFile(shm, "rw").use { it.setLength(4L shl 20) }
        val common = arrayOf(
            "ROM_ARGS=${fw.args.path}",
            "PROBE_FD=3",
            "HTEST=1",
            "PHONE=${shm.path}",
            "NVPERSIST=1",
            "HPIN=%x".format(e.pin),                   // nanothreads on the fastest core this engine may use
            "PATH=/system/bin",
        ) + (if (gl) arrayOf("GLCHAN=${Gl.chanFile(ctx).path}",
                             "NOMIRROR=1") else emptyArray())   // the GL server shows the screen: no frame buffer copy
        if (e.engine == Engine.NATIVE32) return common
        return common + arrayOf(
            "XLAT_STORE=${storeDir(ctx).path}",
            "XLAT_STORE_MB=${DeviceFacts.STORE_MB}",
            "XLAT_CACHE_MB=128",
            "XLATSTAT_MS=2710",                        // hex: the translator's counters every 10 s
        )
    }

    @Synchronized
    fun start(ctx: Context, fw: Firmware, m: Mode, e: EngineChoice = Engines.choose(DeviceFacts.engineFacts(ctx))): String? {
        if (state == State.RUNNING) return "already running"
        restarts = 0
        stopRequested = false
        // the start check: the nucleus's (the a64 program) where it runs: the app sandbox, memory, generated code for
        // both engines; on a 32-bit-only phone the 32-bit program's own (src/hosted/rt/arm/preflight32.c)
        val pe = if (DeviceFacts.only32()) Engine.NATIVE32 else Engine.XLAT64
        return launch(ctx.applicationContext, fw, m, if (m == Mode.PREFLIGHT) e.copy(engine = pe) else e)
    }

    /** whether a run that ended so is started again: a boot's start-up reset, not asked for, a few times in a row */
    fun shouldRestart(m: Mode, kind: String, stopped: Boolean, done: Int) =
        m == Mode.BOOT && kind == "reset" && !stopped && done < MAX_RESTARTS

    @Synchronized
    private fun launch(ctx: Context, fw: Firmware, m: Mode, e: EngineChoice): String? {
        lastCtx = ctx; lastFw = fw; lastEngine = e
        engine = e
        val lib = DeviceFacts.libFile(ctx, e.engine)
        val dir = runDir(ctx)
        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
        val log = File(dir, if (m == Mode.PREFLIGHT) "preflight-$stamp.log" else "serial-$stamp.log")
        lines.clear(); appMs.clear()
        mode = m
        endKind = ""; endText = ""
        cold = e.engine == Engine.XLAT64 && storeUnits(ctx) == 0
        logFile = log
        reportFile = File(dir, "report-$stamp.txt")
        info = DeviceFacts.describe()
        val argv = if (m == Mode.PREFLIGHT) arrayOf(lib.path, "--preflight") else arrayOf(lib.path)
        t0 = SystemClock.elapsedRealtime()
        // a boot gets the GL server (composition on this phone's GPU, the screen in the app's window)
        glProblem = if (m == Mode.BOOT) Gl.ready(ctx, fw) else null
        val gl = m == Mode.BOOT && glProblem == null
        glProblem?.let { Log.w(TAG, "no screen: $it") }
        if (gl) {
            val (sw, sh) = fw.screenSize()
            val r = Gl.attachShm(File(ctx.filesDir, "run/phone.shm").path, sw, sh)   // touch -> the pointer ring
            if (r < 0) Log.w(TAG, "touch: PHONE file not mapped (errno ${-r})")
        }
        val r = Native.spawn(lib.path, argv, environment(ctx, fw, e, gl), log.path)
        if (r[0] <= 0) {
            val errno = -r[0].toInt()
            Log.w(TAG, "spawn failed: stage ${r[2]} errno $errno")
            state = State.ENDED
            endKind = "spawn"
            endText = spawnError(r[2].toInt(), errno)
            writeReport()
            if (m == Mode.BOOT && Engines.shouldFallBack(e.engine, "spawn", false, stopRequested, !DeviceFacts.only32())) {
                DeviceFacts.setNative32Failed(ctx, endText)
                Log.w(TAG, "native ARM32 could not start ($endText): booting translated")
                return launch(ctx, fw, m, Engines.choose(DeviceFacts.engineFacts(ctx)))
            }
            return endText
        }
        pid = r[0].toInt()
        state = State.RUNNING
        val fd = ParcelFileDescriptor.adoptFd(r[1].toInt())
        Thread({ readProbe(fd) }, "probe-reader").start()
        Thread({ waitEnd(pid) }, "phone-wait").start()
        Log.i(TAG, "started ${m.name.lowercase()} (${e.engine.id}, pin ${e.pin}) pid $pid, log $log")
        return null
    }

    /** a start that failed before the phone program ran (hostedjni.c spawn: stage 0 app, 1 child before exec, 2 exec) */
    fun spawnError(stage: Int, errno: Int): String {
        val what = when (stage) { 0 -> "preparing the start"; 1 -> "setting up the child"; else -> "executing libsymbian.so" }
        val why = when {
            stage == 2 && (errno == 13 || errno == 1) -> ": Android refused to execute the phone program (SELinux / W^X exec policy)"
            stage == 2 && errno == 8 -> ": not an executable this kernel runs (ENOEXEC)"
            stage == 0 && errno == 13 -> ": no permission to write the log"
            else -> ""
        }
        return "could not start the phone program: $what failed, errno $errno$why"
    }

    private fun readProbe(fd: ParcelFileDescriptor) {
        ParcelFileDescriptor.AutoCloseInputStream(fd).bufferedReader().useLines { seq ->
            for (s in seq) {
                lines.add(s)
                appMs.add(SystemClock.elapsedRealtime() - t0)
                if (s.startsWith("PROBE 7 wserv") || s.contains(" fail ")) writeReport()
            }
        }
    }

    private fun waitEnd(p: Int) {
        val st = Native.waitExit(p)
        val (kind, text) = if (st < 0) "wait" to "the end status was lost (errno ${-st})"
        else Probe.explainEnd(Probe.decodeWaitStatus(st))
        endKind = kind
        endText = text
        Log.i(TAG, "pid $p ended: $kind $text")
        val ctx = lastCtx
        val fw = lastFw
        val eng = lastEngine
        val kernelRan = lines.any { it.startsWith("PROBE 7 boot ok") }
        if (ctx != null && fw != null && eng != null && mode == Mode.BOOT &&
            Engines.shouldFallBack(eng.engine, kind, kernelRan, stopRequested, !DeviceFacts.only32())) {
            writeReport()
            DeviceFacts.setNative32Failed(ctx, text)
            Log.w(TAG, "native ARM32 died before its kernel ran ($text): booting translated")
            launch(ctx, fw, mode, Engines.choose(DeviceFacts.engineFacts(ctx)))
            return
        }
        if (ctx != null && fw != null && eng != null && shouldRestart(mode, kind, stopRequested, restarts)) {
            writeReport()                       // this run's report keeps its end; the next run gets its own
            restarts++
            Log.i(TAG, "restarting the boot after a start-up reset ($restarts of $MAX_RESTARTS)")
            launch(ctx, fw, mode, eng)              // a spawn failure ends the state and writes its report there
            return
        }
        state = State.ENDED
        writeReport()
        if (mode == Mode.PREFLIGHT) {
            val next = afterCheck
            afterCheck = null
            val s = summary()
            if (next != null && kind == "ok" && s.failure == null && "preflight" in s.passed) { Log.i(TAG, "start check passed: booting"); next() }
            else if (next != null) Log.i(TAG, "start check did not pass ($kind): no boot")
        }
    }

    fun stop() {
        val p = pid
        if (state != State.RUNNING || p <= 0) return
        stopRequested = true
        Native.kill(p, 15)
        Thread({
            Thread.sleep(3000)
            if (state == State.RUNNING && pid == p) Native.kill(p, 9)
        }, "phone-kill").start()
    }

    /** the last bytes of the serial log */
    fun logTail(max: Int = 6000): String {
        val f = logFile ?: return ""
        if (!f.exists()) return ""
        RandomAccessFile(f, "r").use { r ->
            val n = minOf(r.length(), max.toLong()).toInt()
            r.seek(r.length() - n)
            val b = ByteArray(n)
            r.readFully(b)
            return String(b, Charsets.UTF_8).substringAfter('\n', "")
        }
    }

    private fun xlatLines(): List<String> {
        val f = logFile ?: return emptyList()
        return try { f.useLines { s -> s.filter { it.contains("XLAT") }.toList() } } catch (e: Exception) { emptyList() }
    }

    /** one text file per run: device, mode, cold/warm, every probe line with its app time, XLAT lines, the end */
    @Synchronized
    fun writeReport() {
        val f = reportFile ?: return
        val sb = StringBuilder()
        sb.append("device: ").append(info).append('\n')
        sb.append("mode: ").append(mode.name.lowercase()).append(", engine: ").append(engine.engine.id).append(" (")
            .append(engine.why).append("), pin cpu ").append(engine.pin)
        if (engine.engine == Engine.XLAT64) sb.append(", store: ").append(if (cold) "cold (no units)" else "warm")
        sb.append('\n')
        if (mode == Mode.BOOT) sb.append("screen: ").append(glProblem ?: "GL server (gl.log)").append('\n')
        val s = summary()
        s.milestones["wserv"]?.let { ms ->
            val i = lines.indexOfFirst { it.startsWith("PROBE 7 wserv") }
            sb.append("wserv: kernel ").append(ms).append(" ms, app ").append(if (i >= 0) appMs[i] else -1).append(" ms after spawn\n")
        }
        sb.append("end: ").append(if (endKind.isNotEmpty()) "$endKind: $endText" else "running").append('\n')
        if (restarts > 0) sb.append("restart: ").append(restarts).append(" after a start-up reset\n")
        sb.append("\n# probe (app ms, line)\n")
        for (i in lines.indices) sb.append(appMs.getOrElse(i) { -1 }).append('\t').append(lines[i]).append('\n')
        sb.append("\n# XLAT lines of the serial log\n")
        xlatLines().forEach { sb.append(it).append('\n') }
        try { f.writeText(sb.toString()) } catch (e: Exception) { Log.w(TAG, "report: $e") }
    }
}
