// Gl.kt: the board's GL server as a thread of this app (libhostedgl.so: src/hosted/glserver/glserver.c and QEMU's
// syborg_gl.c). The phone program attaches to it through the channel file (GLCHAN); the server composes the phone's
// screen on this phone's GPU and presents it into MainActivity's SurfaceView, fitted with its aspect kept (present=
// window). One server per app process, reset before each new phone.
package org.qembian.hosted

import android.content.Context
import android.util.Log
import android.view.Surface
import java.io.File

/** the GL server's settings without the native library (unit-tested) */
object GlArgs {
    /** OpenVG anti-aliasing (samples; the start screen's setting). Default off: with 4x MSAA every rounded skin frame
     *  had square corners on the S23's Adreno 740 (2026-12-02; android/hacks.md "Square skin-frame corners") */
    val MSAA_CHOICES = listOf(0, 2, 4)
    const val MSAA_DEFAULT = 0
    fun msaa(ctx: Context) = ctx.getSharedPreferences("gl", Context.MODE_PRIVATE).getInt("msaa", MSAA_DEFAULT)
    fun setMsaa(ctx: Context, n: Int) = ctx.getSharedPreferences("gl", Context.MODE_PRIVATE).edit().putInt("msaa", n).apply()
    /** the server's command line: the channel, bells (one kernel), the profile's settings from the firmware import, then
     *  the app's anti-aliasing setting (after the profile's --msaa: the last one wins) */
    fun args(chan: String, profile: List<String>, msaa: Int = MSAA_DEFAULT) =
        arrayOf("--chan", chan, "--same-host") + profile + arrayOf("--msaa", msaa.toString())

}

object Gl {
    init { System.loadLibrary("hostedgl") }
    @JvmStatic external fun start(args: Array<String>, log: String): Int
    @JvmStatic external fun state(): Int
    @JvmStatic external fun setWindow(surface: Surface?): Boolean
    @JvmStatic external fun reset(): Boolean
    @JvmStatic external fun attachShm(path: String, w: Int, h: Int): Int
    @JvmStatic external fun key(scan: Int, down: Boolean): Int
    @JvmStatic external fun touch(viewW: Int, viewH: Int, x: Int, y: Int, down: Boolean, finger: Int): Int

    fun chanFile(ctx: Context) = File(ctx.filesDir, "run/gl.chan")

    /** the samples the running server was started with (-1: none started in this process); it reads them only at start */
    @Volatile var startedMsaa = -1

    /** the server up and reset for a new phone; null, or why the phone boots without a screen */
    @Synchronized
    fun ready(ctx: Context, fw: Firmware): String? {
        if (state() == 1) {
            return if (reset()) null else "the GL server did not answer its reset"
        }
        val profile = fw.glArgLines() ?: return "no GL settings in the imported firmware (push and import it again)"
        val chan = chanFile(ctx)
        chan.parentFile?.mkdirs()
        val log = File(Phone.runDir(ctx), "gl.log")
        val m = GlArgs.msaa(ctx)
        val r = start(GlArgs.args(chan.path, profile, m), log.path)
        if (r >= 0) startedMsaa = m
        Log.i(Phone.TAG, "GL server start: $r, log $log")
        if (r < 0) return "the GL server could not start (errno ${-r})"
        return null
    }
}
