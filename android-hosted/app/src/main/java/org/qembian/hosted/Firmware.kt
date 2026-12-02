// Firmware.kt: the 808's firmware in the app's storage, and the phone program's file checks.
// The PC packs it (tools/hosted/android/firmware_pack.py: QSPARSE files + manifest.json) and pushes it with adb to
// <external files>/import/<rom>/; the app imports it into <files>/fw/<rom>/ and writes nk_rom.args with its own paths
// (the phone program reads ROM_ARGS, src/hosted/tests/romload.h). Qsparse and ElfCheck are pure (unit-tested).
package org.qembian.hosted

import java.io.DataInputStream
import java.io.EOFException
import java.io.File
import java.io.InputStream
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder

class BadPack(msg: String) : Exception(msg)

/** QSPARSE reader (firmware_pack.py): "QSPARSE1", u64 size, u32 block, records (u64 off, u64 len, bytes), end record */
object Qsparse {
    private val MAGIC = "QSPARSE1".toByteArray()

    private fun le(b: ByteArray) = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)

    /** decode into out (made sparse: holes stay holes); returns the apparent size; progress(bytes read so far) */
    fun decode(input: InputStream, out: RandomAccessFile, progress: (Long) -> Unit = {}): Long {
        val d = DataInputStream(input.buffered(1 shl 20))
        val h = ByteArray(20)
        try { d.readFully(h) } catch (e: EOFException) { throw BadPack("not a QSPARSE file (too short)") }
        if (!h.copyOfRange(0, 8).contentEquals(MAGIC)) throw BadPack("not a QSPARSE file")
        val size = le(h).getLong(8)
        if (size < 0) throw BadPack("bad size")
        out.setLength(size)
        var last = 0L
        var read = 20L
        val r = ByteArray(16)
        val buf = ByteArray(1 shl 20)
        while (true) {
            try { d.readFully(r) } catch (e: EOFException) { throw BadPack("truncated (no end record)") }
            val b = le(r)
            val off = b.getLong(0)
            val n = b.getLong(8)
            read += 16
            if (n == 0L) {
                if (off != size) throw BadPack("end record at $off, size $size")
                break
            }
            if (off < last || n < 0 || off + n > size) throw BadPack("record $off+$n out of order or past the end")
            out.seek(off)
            var left = n
            while (left > 0) {
                val k = minOf(left, buf.size.toLong()).toInt()
                try { d.readFully(buf, 0, k) } catch (e: EOFException) { throw BadPack("truncated record at $off") }
                out.write(buf, 0, k)
                left -= k
                read += k
            }
            last = off + n
            progress(read)
        }
        if (d.read() != -1) throw BadPack("bytes after the end record")
        return size
    }
}

/** the phone program's file: a 64-bit arm64 ELF (static PIE) with the kernel image appended ("NUIMAGE1" trailer) */
object ElfCheck {
    /** "ok" or why not, from the file's first 64 bytes */
    fun header(h: ByteArray): String {
        if (h.size < 64) return "too short"
        if (!(h[0] == 0x7f.toByte() && h[1] == 'E'.code.toByte() && h[2] == 'L'.code.toByte() && h[3] == 'F'.code.toByte()))
            return "not an ELF file"
        if (h[4].toInt() != 2) return "not a 64-bit ELF"
        if (h[5].toInt() != 1) return "not little endian"
        val b = ByteBuffer.wrap(h).order(ByteOrder.LITTLE_ENDIAN)
        if (b.getShort(18).toInt() != 183) return "not arm64 code (machine ${b.getShort(18)})"
        if (b.getShort(16).toInt() != 3) return "not a position-independent executable"
        return "ok"
    }

    /** "ok" or why not: the 32-bit phone program (libsymbian32.so) is an ARM ELF32 executable, little endian */
    fun header32(h: ByteArray): String {
        if (h.size < 52) return "too short"
        if (!(h[0] == 0x7f.toByte() && h[1] == 'E'.code.toByte() && h[2] == 'L'.code.toByte() && h[3] == 'F'.code.toByte()))
            return "not an ELF file"
        if (h[4].toInt() != 1) return "not a 32-bit ELF"
        if (h[5].toInt() != 1) return "not little endian"
        val b = ByteBuffer.wrap(h).order(ByteOrder.LITTLE_ENDIAN)
        if (b.getShort(18).toInt() != 40) return "not ARM code (machine ${b.getShort(18)})"
        val t = b.getShort(16).toInt()
        if (t != 2 && t != 3) return "not an executable (type $t)"
        return "ok"
    }

    fun read32(f: File): String {
        if (!f.exists()) return "missing"
        if (!f.canExecute()) return "not executable"
        RandomAccessFile(f, "r").use { r ->
            if (r.length() < 52) return "too short"
            val h = ByteArray(52)
            r.readFully(h)
            return header32(h)
        }
    }

    /** the trailer's image offset if the last 16 bytes are "NUIMAGE1" + offset inside the file, else -1 */
    fun trailer(t: ByteArray, size: Long): Long {
        if (t.size != 16 || String(t, 0, 8, Charsets.US_ASCII) != "NUIMAGE1") return -1
        val off = ByteBuffer.wrap(t).order(ByteOrder.LITTLE_ENDIAN).getLong(8)
        return if (off in 64 until size - 16) off else -1
    }

    fun read(f: File): Pair<String, Boolean> {
        if (!f.exists()) return "missing" to false
        RandomAccessFile(f, "r").use { r ->
            val h = ByteArray(64)
            if (r.length() < 64 + 16) return "too short" to false
            r.readFully(h)
            val t = ByteArray(16)
            r.seek(r.length() - 16)
            r.readFully(t)
            val off = trailer(t, r.length())
            var image = false
            if (off > 0) {
                val i = ByteArray(5)
                r.seek(off)
                r.readFully(i)
                image = i[0] == 0x7f.toByte() && i[1] == 'E'.code.toByte() && i[4].toInt() == 1   // an ELF32 image
            }
            return header(h) to image
        }
    }
}

/** one hardware key of the phone (models/<model>/keymap.toml via firmware_pack.py keys_list) */
data class HwKey(val key: String, val label: String, val scan: Int, val group: String, val style: String, val col: Int)

/** the front keys left to right (the strip under the screen) and the others (the floating menu) */
fun frontKeys(k: List<HwKey>) = k.filter { it.group == "front" }.sortedBy { it.col }
fun sideKeys(k: List<HwKey>) = k.filter { it.group != "front" }

/** "360x640" -> (360, 640); null if not two positive numbers */
fun parseScreen(s: String): Pair<Int, Int>? {
    val p = s.trim().split('x')
    if (p.size != 2) return null
    val w = p[0].toIntOrNull() ?: return null
    val h = p[1].toIntOrNull() ?: return null
    return if (w > 0 && h > 0) w to h else null
}

/** the manifest's GL server arguments with @FW@ = the firmware directory, one per line (firmware_pack.py unpack) */
fun glArgText(args: List<String>, dir: String) = args.joinToString("\n") { it.replace("@FW@", dir) } + "\n"

/** where the firmware lives, and its import */
/** where a pack's files come from: the import directory (adb push) or the APK's own assets (a bundled build) */
interface PackSource {
    val where: String
    fun manifest(): String?                     // manifest.json's text, null when there is none
    fun open(pack: String): java.io.InputStream
    val removable: Boolean                      // the pushed pack is deleted after its import; assets stay
}

class DirSource(private val d: File) : PackSource {
    override val where = d.path
    override fun manifest() = File(d, "manifest.json").takeIf { it.exists() }?.readText()
    override fun open(pack: String): java.io.InputStream {
        val f = File(d, pack)
        if (!f.exists()) throw BadPack("${f.name} was not pushed")
        return f.inputStream()
    }
    override val removable = true
}

/** the pack inside the APK (gradle -PbundleRom=DIR: assets/<rom>/...; android-hosted/README.md "APK with the firmware") */
class AssetSource(private val am: android.content.res.AssetManager, private val rom: String) : PackSource {
    override val where = "inside the app"
    override fun manifest() = try { am.open("$rom/manifest.json").bufferedReader().use { it.readText() } } catch (e: java.io.IOException) { null }
    override fun open(pack: String): java.io.InputStream = am.open("$rom/$pack", android.content.res.AssetManager.ACCESS_STREAMING)
    override val removable = false
}

class Firmware(private val files: File, private val external: File?, val rom: String = "nokia-808-rm807",
               private val bundle: PackSource? = null) {
    val dir = File(files, "fw/$rom")
    val args = File(dir, "nk_rom.args")
    val glArgs = File(dir, "gl.args")           // the GL server's settings (manifest "gl"), one argument per line
    val glScreen = File(dir, "gl.screen")       // the phone's screen, WxH (manifest gl.screen)
    val keysFile = File(dir, "keys.json")       // the phone's hardware keys (manifest "keys", the device's keymap)
    private val manifest = File(dir, "manifest.json")
    val importDir: File? = external?.let { File(it, "import/$rom") }

    private fun manifestFiles(text: String): List<Pair<String, Long>> {
        val o = org.json.JSONObject(text)
        val a = o.getJSONArray("files")
        return (0 until a.length()).map { a.getJSONObject(it).let { f -> f.getString("name") to f.getLong("size") } }
    }

    /** the phone's screen size from the import, or 360x640 (the 808) for an import before gl.screen existed */
    fun screenSize(): Pair<Int, Int> = (if (glScreen.exists()) parseScreen(glScreen.readText()) else null) ?: (360 to 640)

    /** the hardware keys from the import (empty for a pack from before keys.json) */
    fun keys(): List<HwKey> = try {
        val a = org.json.JSONArray(keysFile.readText())
        (0 until a.length()).map { a.getJSONObject(it) }.map {
            HwKey(it.getString("key"), it.optString("label", it.getString("key")), it.getInt("scan"),
                it.optString("group"), it.optString("style"), it.optInt("col"))
        }
    } catch (e: Exception) { emptyList() }

    /** gl.args lines, or null when the import had no GL settings */
    fun glArgLines(): List<String>? = if (glArgs.exists()) glArgs.readLines().filter { it.isNotEmpty() } else null

    /** the longest path nk_rom.args will name (romload.h keeps 120 characters) */
    fun longestPath(): Int = File(dir, "rom/gen/isi-replies-hosted.tab.xxxxxxxx").path.length

    /** the pack an import would read: a pushed one first, else the APK's own (a bundled build) */
    fun source(): PackSource? {
        val pushed = importDir?.let { DirSource(it) }
        if (pushed?.manifest() != null) return pushed
        return bundle?.takeIf { it.manifest() != null }
    }

    /** a bundled build whose own pack is not (or not this version) installed: the app imports it by itself */
    fun bundleNeedsImport(): Boolean = facts().state == "importable" && source().let { it != null && it === bundle }

    fun facts(): FirmwareFacts {
        val src = source()
        val importable = src?.let { FirmwareFacts("importable", rom, it.where, packSize(it.manifest())) }
        if (manifest.exists() && args.exists()) {
            val text = manifest.readText()
            // a bundled build updated with another pack: that pack replaces the installed one
            if (src != null && src === bundle && src.manifest() != text) return importable!!
            val missing = try {
                manifestFiles(text).filter { (n, s) -> File(dir, n).length() != s }.map { it.first }
            } catch (e: Exception) { listOf("manifest: ${e.message}") }
            return if (missing.isEmpty()) FirmwareFacts("installed", rom, dir.path, 0)
            else importable?.takeIf { src != null && src === bundle } ?: FirmwareFacts("damaged", rom, missing.joinToString(), 0)
        }
        return importable ?: FirmwareFacts("missing", rom, "", 0)
    }

    private fun packSize(text: String?): Long = try {
        val a = org.json.JSONObject(text ?: "").getJSONArray("files")
        (0 until a.length()).sumOf { a.getJSONObject(it).optLong("pack_size", 0) }
    } catch (e: Exception) { 0L }

    /** the pack (pushed, else bundled) -> dir; writes nk_rom.args last, removes a pushed pack after success */
    fun import(progress: (String) -> Unit) {
        val src = source() ?: throw BadPack("no firmware pack (pushed or in the app)")
        val text = src.manifest() ?: throw BadPack("no manifest")
        val o = org.json.JSONObject(text)
        if (o.optInt("format") != 1) throw BadPack("pack format ${o.optInt("format")}, this app reads 1")
        if (o.optString("rom") != rom) throw BadPack("pack is for ${o.optString("rom")}, not $rom")
        args.delete()
        manifest.delete()
        val a = o.getJSONArray("files")
        for (i in 0 until a.length()) {
            val f = a.getJSONObject(i)
            val name = f.getString("name")
            val out = File(dir, name)
            out.parentFile?.mkdirs()
            val total = f.optLong("pack_size", 0)
            val size = RandomAccessFile(out, "rw").use { r ->
                r.setLength(0)
                src.open(f.getString("pack")).use { Qsparse.decode(it, r) { done -> progress("$name ${done * 100 / maxOf(total, 1)}%") } }
            }
            if (size != f.getLong("size")) throw BadPack("$name: $size bytes, the manifest says ${f.getLong("size")}")
        }
        glArgs.delete()
        glScreen.delete()
        keysFile.delete()
        o.optJSONArray("keys")?.let { keysFile.writeText(it.toString()) }
        o.optJSONObject("gl")?.optString("screen")?.takeIf { parseScreen(it) != null }?.let { glScreen.writeText(it) }
        o.optJSONObject("gl")?.optJSONArray("args")?.let { a ->
            val l = (0 until a.length()).map { a.getString(it) }
            if (l.isNotEmpty()) glArgs.writeText(glArgText(l, dir.path))
        }
        val argText = o.getString("args").replace("@ROM@", File(dir, "rom").path).replace("@SEED@", File(dir, "seed").path)
        args.writeText(argText)
        manifest.writeText(text)
        if (src.removable) importDir?.deleteRecursively()
        progress("imported")
    }
}
