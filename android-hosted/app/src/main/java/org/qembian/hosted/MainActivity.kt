// MainActivity.kt: the start screen. It checks the device (Checks.kt), imports the firmware, runs the phone program's
// own start check (--preflight: the probe's steps 1-7) and boots the phone headless (M1), showing every result in
// words a person can act on, the probe lines and the serial log's tail.
package org.qembian.hosted

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.Button
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView

class MainActivity : Activity() {
    private lateinit var fw: Firmware
    private lateinit var checksView: LinearLayout
    private lateinit var preflightView: LinearLayout
    private lateinit var status: TextView
    private lateinit var probeText: TextView
    private lateinit var logText: TextView
    private lateinit var importBtn: Button
    private lateinit var preflightBtn: Button
    private lateinit var bootBtn: Button
    private lateinit var stopBtn: Button
    private lateinit var screenBtn: Button
    private lateinit var details: ScrollView
    private lateinit var screen: FrameLayout       // the phone's screen (SurfaceView) and its status line
    private lateinit var screenStatus: TextView
    private lateinit var keyStrip: KeyStrip
    private lateinit var aaNote: TextView
    private var keys: List<HwKey> = emptyList()    // the phone's hardware keys (keys.json from the import)
    private var showScreen = true                  // while a boot runs: the screen, unless Details was asked for
    private var screenPid = 0                      // the phone process showScreen belongs to
    private val ui = Handler(Looper.getMainLooper())
    private var checks: List<Check> = emptyList()
    private var engineForce: String? = null      // adb: --es engine native32|xlat64 (this session; over the setting)
    private lateinit var translateBox: CheckBox
    private val translateListener = android.widget.CompoundButton.OnCheckedChangeListener { _, on ->
        enginePrefs().edit().putBoolean("translate", on).apply()
        engineForce = null
        recheck()
    }
    private var engine = EngineChoice(Engine.XLAT64, "", emptyList(), 0)
    private var importing: String? = null
    private var preflightPassed = false
    private var autoPreflight = true

    companion object {
        fun firmware(ctx: Context) = Firmware(ctx.filesDir, ctx.getExternalFilesDir(null),
            bundle = AssetSource(ctx.assets, "nokia-808-rm807"))     // a bundled build's own pack (-PbundleRom)

        /** a probe step's name for people */
        const val TRANSLATE_TEXT = "Translate to arm64 instead (can use the fastest cores; stores translated code, uses more power)"
        val STEP_NAMES = mapOf(
            "start" to "Program started", "host" to "Page size and CPU", "maps" to "Address space read",
            "reserve" to "Low 4 GB reserved", "memfd" to "Shared memory (two views)", "thread" to "Thread started",
            "affinity" to "CPU affinity", "futex" to "Thread wake-up (futex)", "fault-signal" to "Fault signal handled",
            "thread-signal" to "Signal to a thread", "jit-run" to "Generated code runs", "unit-store" to "Code store",
            "jit-chain" to "Code loaded, linked, run on another thread", "image" to "Kernel image loaded",
            "preflight" to "Start check complete", "boot" to "Kernel running", "wserv" to "Window server (WSERV) started",
            "probe" to "Start check", "view" to "Guest view reserved (8 GB)", "jit-map" to "Memory for generated code",
            "layout" to "Memory layout regions free (32-bit)",
        )
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        fw = firmware(this)
        keys = fw.keys()
        val col = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(32, 32, 32, 32) }
        fun text(size: Float, bold: Boolean = false, mono: Boolean = false) = TextView(this).apply {
            textSize = size
            if (bold) setTypeface(typeface, Typeface.BOLD)
            if (mono) typeface = Typeface.MONOSPACE
            col.addView(this)
        }
        text(22f, bold = true).text = "Nokia 808 on the hosted kernel"
        text(12f).text = DeviceFacts.describe()
        text(16f, bold = true).text = "\nThis phone"
        checksView = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(checksView)
        // the user's choice where both engines run: native ARM32 by default; translation uses the fastest (64-bit-only)
        // cores but stores translated code and costs more power (android/hacks.md "Engines")
        translateBox = CheckBox(this).apply {
            text = TRANSLATE_TEXT
            textSize = 13f
            isChecked = enginePrefs().getBoolean("translate", false)
            setOnCheckedChangeListener(translateListener)
        }
        col.addView(translateBox)
        // OpenVG anti-aliasing: the GL server reads it when it starts (once per app process)
        val aaRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        aaRow.addView(TextView(this).apply { text = "Anti-aliasing (OpenVG MSAA)  "; textSize = 13f })
        val aa = android.widget.Spinner(this)
        aa.adapter = android.widget.ArrayAdapter(this, android.R.layout.simple_spinner_dropdown_item,
            GlArgs.MSAA_CHOICES.map { if (it == 0) "off" else "${it}x" })
        aa.setSelection(maxOf(0, GlArgs.MSAA_CHOICES.indexOf(GlArgs.msaa(this))))
        aa.onItemSelectedListener = object : android.widget.AdapterView.OnItemSelectedListener {
            override fun onItemSelected(p: android.widget.AdapterView<*>?, v: View?, pos: Int, id: Long) {
                GlArgs.setMsaa(this@MainActivity, GlArgs.MSAA_CHOICES[pos]); refresh()
            }
            override fun onNothingSelected(p: android.widget.AdapterView<*>?) {}
        }
        aaRow.addView(aa)
        col.addView(aaRow)
        aaNote = text(12f)
        aaNote.setTextColor(Color.rgb(0xc0, 0x80, 0x00))
        aaNote.setOnClickListener { restartApp() }
        val buttons = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        fun button(label: String, f: () -> Unit) = Button(this).apply {
            text = label
            isAllCaps = false
            setOnClickListener { f() }
            buttons.addView(this)
        }
        importBtn = button("Import firmware") { importFirmware() }
        preflightBtn = button("Start check") { startPreflight() }
        bootBtn = button("Boot") { boot() }
        stopBtn = button("Stop") { Phone.stop() }
        screenBtn = button("Screen") { showScreen = true; refresh() }
        col.addView(android.widget.HorizontalScrollView(this).apply { addView(buttons) })   // never cut off at the edge
        text(16f, bold = true).text = "\nStart check (the phone program on this phone)"
        preflightView = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(preflightView)
        status = text(14f)
        text(16f, bold = true).text = "\nProbe lines"
        probeText = text(10f, mono = true)
        text(16f, bold = true).text = "\nSerial log (tail)"
        logText = text(10f, mono = true)
        actionBar?.hide()       // edge to edge (targetSdk 35+): the window is the whole display; no title bar over it
        details = ScrollView(this).apply {
            addView(col)
            setOnApplyWindowInsetsListener { v, ins ->   // the details stay clear of the status and navigation bars
                if (Build.VERSION.SDK_INT >= 30) {
                    val b = ins.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                    v.setPadding(b.left, b.top, b.right, b.bottom)
                } else {        // Android 10: no WindowInsets.Type (the call crashed the app before its first frame)
                    @Suppress("DEPRECATION")
                    v.setPadding(ins.systemWindowInsetLeft, ins.systemWindowInsetTop, ins.systemWindowInsetRight,
                        ins.systemWindowInsetBottom)
                }
                ins
            }
        }
        screen = phoneScreen()
        setContentView(FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
            addView(details)
            addView(screen)
        })
        if (intent?.getStringExtra("action") in setOf("preflight", "boot")) autoPreflight = false   // adb runs it: not twice
        recheck()
        if (fw.bundleNeedsImport()) importFirmware()        // a bundled build's first start (or a new pack in an update)
        handle(intent)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handle(intent)
    }

    /** adb automation (tools/hosted/android/m1.sh): --es action import | preflight | boot | stop */
    private fun handle(i: Intent?) {
        i?.getStringExtra("engine")?.let { engineForce = it; recheck() }
        when (i?.getStringExtra("action")) {
            "import" -> importFirmware()
            "preflight" -> { recheck(); startPreflight() }
            "boot" -> {
                // the boot needs a passed start check: run a fresh one and boot when it ends (Phone.afterCheck), from
                // the check's own end, not this screen's refresh (it never fired on the S23, 2026-12-02)
                autoPreflight = false
                recheck()
                if (Phone.state == Phone.State.RUNNING) { android.util.Log.i(Phone.TAG, "boot action: already running"); return }
                val app = applicationContext
                val e = engine
                Phone.afterCheck = { startForegroundServiceFrom(app, e) }
                startPreflight()
            }
            "stop" -> Phone.stop()
        }
    }

    override fun onResume() {
        super.onResume()
        ui.post(tick)
    }

    override fun onPause() {
        super.onPause()
        ui.removeCallbacks(tick)
    }

    private val tick = object : Runnable {
        override fun run() {
            refresh()
            ui.postDelayed(this, 500)
        }
    }

    private fun recheck() {
        checks = Checks.evaluate(DeviceFacts.gather(this, fw))
        val k = fw.keys()
        if (k != keys) { keys = k; keyStrip.keys = frontKeys(k); keyStrip.invalidate() }
        val ef = DeviceFacts.engineFacts(this)
        val nativeHere = Engines.choose(ef).engine == Engine.NATIVE32
        // always shown; usable only where both engines run (32-bit-only phone: no translator; 64-bit-only CPU: no native)
        translateBox.isEnabled = nativeHere && ef.has64
        translateBox.text = when {
            !ef.has64 -> "Translate to arm64: not available (32-bit-only CPU or Android)"
            !nativeHere -> "Translate to arm64: always on here (this CPU has no 32-bit mode)"
            else -> TRANSLATE_TEXT
        }
        val wantXlat = nativeHere && ef.has64 && enginePrefs().getBoolean("translate", false)
        if (translateBox.isChecked != (wantXlat || (!nativeHere && ef.has64))) {
            translateBox.setOnCheckedChangeListener(null)
            translateBox.isChecked = wantXlat || (!nativeHere && ef.has64)
            translateBox.setOnCheckedChangeListener(translateListener)
        }
        engine = Engines.choose(ef, engineForce ?: if (wantXlat) Engine.XLAT64.id else null)
        checksView.removeAllViews()
        for (c in checks) checksView.addView(row(c.level, c.title, c.detail, c.fix))
        checksView.addView(row(Level.OK, "Engine", "${engine.engine.title}: ${engine.why}", ""))
        if (autoPreflight && Checks.canBoot(checks) && Phone.state != Phone.State.RUNNING) {
            autoPreflight = false
            startPreflight()
        }
        refresh()
    }

    /** the GL server presents into this surface: the phone's screen fitted on the GPU, aspect kept, centred */
    private fun phoneScreen(): FrameLayout {
        val sv = SurfaceView(this)
        // touch: each finger's point in the surface's pixels (the GL server's window) -> the phone's pointer ring, mapped
        // with the same fit as the picture; finger slots 0-7 (the 808 is multitouch). A finger that lands outside the
        // picture (the black bars) is ignored until it lifts.
        val slotOf = HashMap<Int, Int>()             // Android pointer id -> ring slot
        sv.setOnTouchListener { v, e ->
            fun send(i: Int, down: Boolean) =
                Gl.touch(v.width, v.height, e.getX(i).toInt(), e.getY(i).toInt(), down, slotOf[e.getPointerId(i)] ?: 0)
            when (e.actionMasked) {
                android.view.MotionEvent.ACTION_DOWN, android.view.MotionEvent.ACTION_POINTER_DOWN -> {
                    val i = e.actionIndex
                    val free = (0 until 8).firstOrNull { it !in slotOf.values }
                    if (free != null) {
                        slotOf[e.getPointerId(i)] = free
                        if (send(i, true) != 1) {            // outside the picture: not a press
                            send(i, false)
                            slotOf.remove(e.getPointerId(i))
                        }
                    }
                }
                android.view.MotionEvent.ACTION_MOVE ->
                    for (i in 0 until e.pointerCount) if (e.getPointerId(i) in slotOf) send(i, true)
                android.view.MotionEvent.ACTION_UP, android.view.MotionEvent.ACTION_POINTER_UP -> {
                    val i = e.actionIndex
                    if (e.getPointerId(i) in slotOf) { send(i, false); slotOf.remove(e.getPointerId(i)) }
                }
                android.view.MotionEvent.ACTION_CANCEL -> {
                    for (i in 0 until e.pointerCount) if (e.getPointerId(i) in slotOf) send(i, false)
                    slotOf.clear()
                }
            }
            true
        }
        sv.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) { Gl.setWindow(h.surface) }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, hh: Int) { Gl.setWindow(h.surface) }
            override fun surfaceDestroyed(h: SurfaceHolder) { Gl.setWindow(null) }   // returns once the server let go
        })
        screenStatus = TextView(this).apply {
            textSize = 10f
            setTextColor(Color.rgb(0x90, 0x90, 0x90))
            setPadding(16, 4, 16, 4)
        }
        // the picture's area and the front keys under it (Call, Menu, End: the device's keymap, from the import)
        keyStrip = KeyStrip(this, frontKeys(keys))
        val pictureArea = FrameLayout(this).apply {
            addView(sv, FrameLayout.LayoutParams(-1, -1))
            addView(screenStatus, FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM))
        }
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(pictureArea, LinearLayout.LayoutParams(-1, 0, 1f))
            addView(keyStrip, LinearLayout.LayoutParams(-1, (resources.displayMetrics.widthPixels * 0.2f).toInt()))
        }
        return FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
            addView(column, FrameLayout.LayoutParams(-1, -1))
            addView(floatingButton(), FrameLayout.LayoutParams(dp(52), dp(52), Gravity.TOP or Gravity.END).apply {
                topMargin = dp(72); rightMargin = dp(12)
            })
            visibility = View.GONE
        }
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    /** the floating button (as in the QEMU app): semi-transparent, draggable; a tap opens the menu */
    private fun floatingButton(): View {
        val b = TextView(this).apply {
            text = "≡"
            textSize = 22f
            gravity = Gravity.CENTER
            setTextColor(0xCCFFFFFF.toInt())
            background = android.graphics.drawable.GradientDrawable().apply {
                shape = android.graphics.drawable.GradientDrawable.OVAL
                setColor(0x66303030)
            }
            alpha = 0.75f
        }
        var downX = 0f
        var downY = 0f
        var moved = false
        b.setOnTouchListener { v, e ->
            when (e.actionMasked) {
                android.view.MotionEvent.ACTION_DOWN -> { downX = e.rawX - v.x; downY = e.rawY - v.y; moved = false }
                android.view.MotionEvent.ACTION_MOVE -> {
                    val nx = e.rawX - downX
                    val ny = e.rawY - downY
                    if (Math.abs(nx - v.x) + Math.abs(ny - v.y) > 6) moved = true
                    v.x = nx
                    v.y = ny
                }
                android.view.MotionEvent.ACTION_UP -> if (!moved) showMenu(v)
            }
            true
        }
        return b
    }

    /** the menu: the side keys (Lock first: it unlocks the 808), a long Power press (switch-off menu), Details,
     *  Restart, Stop */
    private fun showMenu(anchor: View) {
        val m = android.widget.PopupMenu(this, anchor)
        val side = sideKeys(keys).sortedBy { if (it.key == "lock") 0 else 1 }
        side.forEachIndexed { i, k -> m.menu.add(0, i, i, if (k.key == "lock") "${k.label} (lock / unlock)" else k.label) }
        val power = side.indexOfFirst { it.key == "power" }
        if (power >= 0) m.menu.add(0, 900, 900, "Power (hold: switch-off menu)")
        if (keys.isEmpty()) m.menu.add(0, 901, 901, "No keys: push and import the firmware again").isEnabled = false
        m.menu.add(0, 1000, 1000, "Details")
        m.menu.add(0, 1001, 1001, "Restart the phone")
        m.menu.add(0, 1002, 1002, "Stop the phone")
        m.setOnMenuItemClickListener { item ->
            when (item.itemId) {
                900 -> press(side[power].scan, 1500)
                1000 -> { showScreen = false; refresh() }
                1001 -> restart()
                1002 -> Phone.stop()
                else -> if (item.itemId < side.size) press(side[item.itemId].scan, 150)
            }
            true
        }
        m.show()
    }

    private fun press(scan: Int, ms: Long) {
        Gl.key(scan, true)
        ui.postDelayed({ Gl.key(scan, false) }, ms)
    }

    /** stop, then boot again once the old phone has ended */
    private fun restart() {
        Phone.stop()
        val t0 = System.currentTimeMillis()
        ui.post(object : Runnable {
            override fun run() {
                if (Phone.state == Phone.State.RUNNING && System.currentTimeMillis() - t0 < 8000) { ui.postDelayed(this, 200); return }
                if (Phone.state != Phone.State.RUNNING) boot()
            }
        })
    }

    /** Android's keys while the phone's screen shows: volume -> the 808's volume keys; Back is eaten (a stray edge
     *  swipe must not leave the phone; Details is in the floating menu) */
    override fun dispatchKeyEvent(e: android.view.KeyEvent): Boolean {
        if (screen.visibility != View.VISIBLE) return super.dispatchKeyEvent(e)
        if (e.keyCode == android.view.KeyEvent.KEYCODE_BACK) return true
        val name = when (e.keyCode) {
            android.view.KeyEvent.KEYCODE_VOLUME_UP -> "volup"
            android.view.KeyEvent.KEYCODE_VOLUME_DOWN -> "voldown"
            else -> return super.dispatchKeyEvent(e)
        }
        val k = keys.firstOrNull { it.key == name } ?: return super.dispatchKeyEvent(e)
        if (e.repeatCount == 0 && e.action == android.view.KeyEvent.ACTION_DOWN) Gl.key(k.scan, true)
        if (e.action == android.view.KeyEvent.ACTION_UP) Gl.key(k.scan, false)
        return true
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (screen.visibility == View.VISIBLE) return
        @Suppress("DEPRECATION") super.onBackPressed()
    }

    /** one line over the screen: the run, the last milestone, why there is no picture */
    private fun screenLine(): String {
        val s = Phone.summary()
        val parts = mutableListOf("${Phone.engine.engine.title}, ${Phone.state.name.lowercase()}")
        if (Phone.restarts > 0) parts += "restart ${Phone.restarts}"
        s.milestones["wserv"]?.let { parts += "WSERV at $it ms" }
        Phone.lines.lastOrNull { it.startsWith("PROBE 7 process") }?.let { l ->
            Probe.parse(l)?.kv?.get("name")?.substringBefore('[')?.let { parts += it }
        }
        Phone.glProblem?.let { parts += "no screen: $it" }
        if (Phone.state == Phone.State.ENDED) parts += Phone.endText
        return parts.joinToString(" · ")
    }

    private fun enginePrefs() = getSharedPreferences("engine", Context.MODE_PRIVATE)

    private fun row(level: Level, title: String, detail: String, fix: String): View {
        val (mark, color) = when (level) {
            Level.OK -> "✓" to Color.rgb(0x2e, 0x9e, 0x4f)
            Level.INFO -> "i" to Color.GRAY
            Level.WARN -> "!" to Color.rgb(0xd0, 0x8a, 0x00)
            Level.ERROR -> "✗" to Color.rgb(0xd0, 0x30, 0x30)
        }
        return TextView(this).apply {
            textSize = 13f
            setPadding(0, 8, 0, 8)
            text = "$mark  $title: $detail" + if (fix.isNotEmpty()) "\n     → $fix" else ""
            setTextColor(color)
        }
    }

    private fun importFirmware() {
        if (importing != null) return
        importing = "starting"
        Thread({
            try {
                fw.import { p -> importing = p }
                importing = null
            } catch (e: Exception) {
                importing = "import failed: ${e.message}"
            }
            runOnUiThread { recheck() }
        }, "firmware-import").start()
    }

    /** the GL server reads its settings only at start: a new app process (the phone must not be running) */
    private fun restartApp() {
        if (Phone.state == Phone.State.RUNNING) return
        val i = packageManager.getLaunchIntentForPackage(packageName) ?: return
        startActivity(Intent.makeRestartActivityTask(i.component))
        Runtime.getRuntime().exit(0)
    }

    private fun startPreflight() {
        if (!Checks.canBoot(checks)) return
        preflightPassed = false
        Phone.start(this, fw, Phone.Mode.PREFLIGHT)
    }

    private fun boot() {
        if (!Checks.canBoot(checks) || !preflightPassed) return
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != android.content.pm.PackageManager.PERMISSION_GRANTED)
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 1)
        startForegroundServiceFrom(this, engine)
    }

    private fun startForegroundServiceFrom(c: Context, e: EngineChoice) =
        c.startForegroundService(Intent(c, PhoneService::class.java).setAction(PhoneService.ACTION_BOOT)
            .putExtra(PhoneService.EXTRA_ENGINE, e.engine.id))

    private fun refresh() {
        val running = Phone.state == Phone.State.RUNNING
        val ok = Checks.canBoot(checks)
        val s = Phone.summary()
        if (Phone.mode == Phone.Mode.PREFLIGHT && Phone.state == Phone.State.ENDED)
            preflightPassed = s.failure == null && "preflight" in s.passed && Phone.endKind == "ok"
        importBtn.isEnabled = !running && importing == null && fw.facts().state == "importable"
        val aaPending = Gl.startedMsaa >= 0 && Gl.startedMsaa != GlArgs.msaa(this)
        aaNote.visibility = if (aaPending) View.VISIBLE else View.GONE
        aaNote.text = if (running) "Anti-aliasing changes when the app restarts (stop the phone first)."
                      else "Anti-aliasing changes when the app restarts: tap here to restart it now."
        preflightBtn.isEnabled = ok && !running
        bootBtn.isEnabled = ok && !running && preflightPassed
        stopBtn.isEnabled = running
        val booting = running && Phone.mode == Phone.Mode.BOOT
        // every new phone process (Boot, adb, a restart) shows its screen: Details holds for one run only. Bug
        // 2026-12-02: Details stayed set, and a later Boot showed only the checks and logs
        if (booting && Phone.pid != screenPid) { screenPid = Phone.pid; showScreen = true }
        screenBtn.isEnabled = booting
        val onScreen = booting && showScreen
        if ((screen.visibility == View.VISIBLE) != onScreen) {
            screen.visibility = if (onScreen) View.VISIBLE else View.GONE
            // the phone's screen gets the whole display: system bars hidden (a swipe shows them for a while)
            if (onScreen) window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            else window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            if (android.os.Build.VERSION.SDK_INT < 30) {     // Android 10: the old full-screen flags
                @Suppress("DEPRECATION")
                window.decorView.systemUiVisibility = if (onScreen) (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE) else 0
            } else {
                val ic = window.insetsController
                if (onScreen) {
                    ic?.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                    ic?.hide(WindowInsets.Type.systemBars())
                } else {
                    ic?.show(WindowInsets.Type.systemBars())
                }
            }
        }
        if (onScreen) screenStatus.text = screenLine()

        preflightView.removeAllViews()
        for (l in Phone.lines.mapNotNull { Probe.parse(it) }) {
            if (l.check == "lowmap" || l.check == "process" || l.status == "info") continue
            val name = STEP_NAMES[l.check] ?: l.check
            if (l.status == "fail") {
                val code = l.kv["code"] ?: "?"
                val (what, fix) = NucleusCodes.explain(code)
                preflightView.addView(row(Level.ERROR, name, what, fix))
            } else preflightView.addView(row(Level.OK, name, l.kv.entries.joinToString(" ") { "${it.key}=${it.value}" }, ""))
        }
        if (Phone.state == Phone.State.ENDED && s.failure == null && Phone.endKind != "ok") {
            val where = if (s.lastStep in 1..6) " after step ${s.lastStep} (${Phone.lines.lastOrNull { Probe.parse(it)?.status == "ok" }?.let { Probe.parse(it)?.check } ?: "?"})" else ""
            preflightView.addView(row(Level.ERROR, "Phone program ended", Phone.endText + where,
                if (Phone.endKind == "signal" && Phone.endText.startsWith("SIGSYS")) "Report it: this Android build's app sandbox blocks a call the audit did not expect." else ""))
        }

        val st = StringBuilder()
        importing?.let { st.append("Firmware: ").append(it).append('\n') }
        st.append(when (Phone.state) {
            Phone.State.IDLE -> "Not started."
            Phone.State.RUNNING -> "${Phone.mode.name.lowercase()} running (pid ${Phone.pid}), store ${if (Phone.cold) "cold" else "warm"}" +
                (if (Phone.restarts > 0) ", restarted ${Phone.restarts}x after a start-up reset" else "")
            Phone.State.ENDED -> "${Phone.mode.name.lowercase()} ended: ${Phone.endText}"
        })
        s.milestones["wserv"]?.let { st.append("\nWSERV after $it ms (kernel time)") }
        Phone.reportFile?.let { st.append("\nReport: ").append(it.path) }
        status.text = st
        probeText.text = Phone.lines.filter { !it.contains(" lowmap ") }.takeLast(40).joinToString("\n")
        logText.text = Phone.logTail()
    }
}
