package org.qembian.hosted

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder

// QSPARSE as tools/hosted/android/firmware_pack.py writes it (tests/android_firmware_pack_test.py has the writer's cases)
class FirmwareTest {
    private fun qsp(size: Long, vararg recs: Pair<Long, ByteArray>, end: Long = size, trailing: ByteArray = ByteArray(0)): ByteArray {
        val o = ByteArrayOutputStream()
        fun u64(v: Long) = o.write(ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(v).array())
        o.write("QSPARSE1".toByteArray()); u64(size)
        o.write(ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(65536).array())
        for ((off, b) in recs) { u64(off); u64(b.size.toLong()); o.write(b) }
        u64(end); u64(0)
        o.write(trailing)
        return o.toByteArray()
    }

    private fun decode(b: ByteArray): ByteArray {
        val f = File.createTempFile("qsp", ".img")
        try {
            RandomAccessFile(f, "rw").use { Qsparse.decode(ByteArrayInputStream(b), it) }
            return f.readBytes()
        } finally { f.delete() }
    }

    private fun bad(b: ByteArray) {
        try { decode(b); fail("accepted a bad pack") } catch (e: BadPack) { }
    }

    @Test fun roundTrip() {
        val out = decode(qsp(300000, 0L to "head".toByteArray(), 200000L to ByteArray(70000) { 7 }))
        assertEquals(300000, out.size)
        assertArrayEquals("head".toByteArray(), out.copyOfRange(0, 4))
        assertTrue(out.copyOfRange(4, 200000).all { it == 0.toByte() })
        assertTrue(out.copyOfRange(200000, 270000).all { it == 7.toByte() })
        assertTrue(out.copyOfRange(270000, 300000).all { it == 0.toByte() })
    }

    @Test fun emptyAndAllHoles() {
        assertEquals(0, decode(qsp(0)).size)
        assertEquals(1 shl 20, decode(qsp(1L shl 20)).size)
    }

    @Test fun refusals() {
        bad("NOTSPARS".toByteArray() + ByteArray(12))
        bad(ByteArray(5))
        bad(qsp(100, 0L to ByteArray(10)).copyOf(30))                       // truncated record
        bad(qsp(100, 0L to ByteArray(1)).copyOf(20 + 16 + 1))              // no end record
        bad(qsp(10, 5L to ByteArray(10)))                                   // past the end
        bad(qsp(100, 50L to ByteArray(1), 10L to ByteArray(1)))            // out of order
        bad(qsp(100, end = 99))                                             // end record at the wrong place
        bad(qsp(0, trailing = byteArrayOf(1)))                              // bytes after the end
    }

    private fun hdr(cls: Int = 2, machine: Int = 183, type: Int = 3): ByteArray {
        val h = ByteArray(64)
        h[0] = 0x7f; h[1] = 'E'.code.toByte(); h[2] = 'L'.code.toByte(); h[3] = 'F'.code.toByte()
        h[4] = cls.toByte(); h[5] = 1
        ByteBuffer.wrap(h).order(ByteOrder.LITTLE_ENDIAN).putShort(16, type.toShort()).putShort(18, machine.toShort())
        return h
    }

    @Test fun elfHeader() {
        assertEquals("ok", ElfCheck.header(hdr()))
        assertEquals("not a 64-bit ELF", ElfCheck.header(hdr(cls = 1)))
        assertTrue(ElfCheck.header(hdr(machine = 62)).startsWith("not arm64"))
        assertEquals("not a position-independent executable", ElfCheck.header(hdr(type = 2)))
        assertEquals("not an ELF file", ElfCheck.header(ByteArray(64)))
        assertEquals("too short", ElfCheck.header(ByteArray(10)))
    }

    @Test fun trailer() {
        fun t(magic: String, off: Long) = magic.toByteArray() + ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(off).array()
        assertEquals(4096, ElfCheck.trailer(t("NUIMAGE1", 4096), 100000))
        assertEquals(-1, ElfCheck.trailer(t("NUIMAGE2", 4096), 100000))
        assertEquals(-1, ElfCheck.trailer(t("NUIMAGE1", 99990), 100000))   // inside the trailer itself
        assertEquals(-1, ElfCheck.trailer(t("NUIMAGE1", 0), 100000))
    }

    @Test fun wholeFile() {
        val f = File.createTempFile("lib", ".so")
        try {
            val image = ByteArray(64).also { it[0] = 0x7f; it[1] = 'E'.code.toByte(); it[4] = 1 }
            val tr = "NUIMAGE1".toByteArray() + ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(4096).array()
            f.writeBytes(hdr() + ByteArray(4096 - 64) + image + tr)
            assertEquals("ok" to true, ElfCheck.read(f))
            f.writeBytes(hdr() + ByteArray(4096))                     // stripped: no trailer
            assertEquals("ok" to false, ElfCheck.read(f))
        } finally { f.delete() }
        assertEquals("missing" to false, ElfCheck.read(File("/nonexistent/libsymbian.so")))
    }

    // the GL server's settings at import (firmware_pack.py manifest "gl"): paths into the app's firmware directory
    @Test fun glArgsAndScreen() {
        assertEquals("--identity\n/d/fw/gl/i.txt\n--msaa\n4\n", glArgText(listOf("--identity", "@FW@/gl/i.txt", "--msaa", "4"), "/d/fw"))
        assertEquals(360 to 640, parseScreen("360x640\n"))
        assertEquals(null, parseScreen("0x640"))
        assertEquals(null, parseScreen("360"))
        assertEquals(null, parseScreen("ax640"))
    }

    // the key strip (front keys by column) and the floating menu (the rest); keys.json from the manifest "keys"
    @Test fun frontAndSideKeys() {
        val k = listOf(HwKey("menu", "Menu", 0xb4, "front", "", 1), HwKey("lock", "Lock", 0xb3, "side", "", 0),
                       HwKey("call", "Call", 0xc4, "front", "call", 0), HwKey("end", "End", 0xc5, "front", "end", 2))
        assertEquals(listOf("call", "menu", "end"), frontKeys(k).map { it.key })
        assertEquals(listOf("lock"), sideKeys(k).map { it.key })
        assertEquals(emptyList<HwKey>(), frontKeys(emptyList()))
    }

    // a bundled build (-PbundleRom): the pack inside the app is importable at first start, installed after, and a new
    // pack in an app update replaces the installed one; a pushed pack still comes first and is the only one deleted
    private class MemSource(var text: String?, val files: Map<String, ByteArray>) : PackSource {
        override val where = "inside the app"
        override fun manifest() = text
        override fun open(pack: String) = ByteArrayInputStream(files[pack] ?: throw BadPack("no $pack"))
        override val removable = false
    }

    private fun manifestText(tag: String) = """{"format":1,"rom":"nokia-808-rm807","args":"x @ROM@/a\n","tag":"$tag",
        "files":[{"name":"rom/a.img","size":8,"pack":"rom/a.img.qsp","pack_size":40}],
        "keys":[{"key":"lock","scan":179,"group":"side"}]}"""

    @Test fun bundledPack() {
        val root = java.nio.file.Files.createTempDirectory("fwtest").toFile()
        try {
            val src = MemSource(manifestText("v1"), mapOf("rom/a.img.qsp" to qsp(8, 0L to "12345678".toByteArray())))
            val fw = Firmware(File(root, "files"), File(root, "ext"), bundle = src)
            assertEquals("importable", fw.facts().state)
            assertEquals("inside the app", fw.facts().detail)
            assertTrue(fw.bundleNeedsImport())
            fw.import {}
            assertEquals("installed", fw.facts().state)
            assertEquals(false, fw.bundleNeedsImport())
            assertEquals("12345678", File(fw.dir, "rom/a.img").readText())
            assertEquals(listOf("lock"), fw.keys().map { it.key })
            src.text = manifestText("v2")                       // the app updated with another pack
            assertTrue(fw.bundleNeedsImport())
            fw.import {}
            assertEquals("installed", fw.facts().state)
            File(fw.dir, "rom/a.img").writeText("1")            // damaged: the bundle repairs it
            assertTrue(fw.bundleNeedsImport())
            fw.import {}
            // a pushed pack wins over the bundle and is deleted after its import
            val pushed = File(root, "ext/import/nokia-808-rm807").apply { mkdirs() }
            File(pushed, "manifest.json").writeText(manifestText("pushed"))
            File(pushed, "rom").mkdirs()
            File(pushed, "rom/a.img.qsp").writeBytes(qsp(8, 0L to "ABCDEFGH".toByteArray()))
            assertTrue(fw.source() is DirSource)
            fw.import {}
            assertEquals("ABCDEFGH", File(fw.dir, "rom/a.img").readText())
            assertEquals(false, pushed.exists())
        } finally { root.deleteRecursively() }
    }

    @Test fun msaaArgsLastWins() {
        val a = GlArgs.args("/c", listOf("--msaa", "4"), 2)
        assertEquals(listOf("--chan", "/c", "--same-host", "--msaa", "4", "--msaa", "2"), a.toList())
        assertEquals(0, GlArgs.MSAA_DEFAULT)
    }
}
