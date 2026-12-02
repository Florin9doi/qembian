// Checks.kt: what the app checks before it starts the phone, and what the phone program's own refusals mean
// (project android-app; docs/hosted-eka2/android/plan.md). Pure Kotlin (no Android types): DeviceFacts.kt gathers the
// facts, ChecksTest.kt tests the rules. The nucleus's codes mirror src/hosted/nucleus/nu_check.{h,c}
// (tests/android_hosted_app_test.py keeps them in step).
package org.qembian.hosted

enum class Level { OK, INFO, WARN, ERROR }

data class Check(val id: String, val title: String, val level: Level, val detail: String, val fix: String = "")

/** everything the checks look at, gathered once (DeviceFacts.gather) */
data class Facts(
    val supportedAbis: List<String>,      // Build.SUPPORTED_ABIS, preferred first
    val abis64: List<String>,             // Build.SUPPORTED_64_BIT_ABIS
    val osArch: String,                   // System.getProperty("os.arch")
    val is64BitProcess: Boolean,          // android.os.Process.is64Bit()
    val pageSize: Long,                   // Os.sysconf(_SC_PAGESIZE)
    val sdkInt: Int,
    val androidRelease: String,
    val kernelRelease: String,            // Os.uname().release
    val lib: LibFacts,
    val firmware: FirmwareFacts,
    val filesDirLength: Int,              // length of the longest path the arguments file will name
    val freeBytes: Long,                  // usable bytes in the app's files dir
    val storeBudgetMb: Long,
    val totalMem: Long,
    val availMem: Long,
    val lowRamDevice: Boolean,
    val powerSave: Boolean,
    val notificationsAllowed: Boolean,
    val cpus: Int,
    val abis32: List<String> = emptyList(),   // Build.SUPPORTED_32_BIT_ABIS
)

data class LibFacts(
    val path: String,
    val exists: Boolean,
    val executable: Boolean,
    val size: Long,
    val elf: String,          // "ok" or why not (ElfCheck.read)
    val trailer: Boolean,     // the kernel image is appended ("NUIMAGE1" trailer)
)

data class FirmwareFacts(
    val state: String,        // "installed", "importable", "missing", "damaged"
    val rom: String,
    val detail: String,       // what is missing or damaged; the import's source
    val bytesNeeded: Long,    // for "importable": what the import writes
)

object Checks {
    const val NEWEST_TESTED_SDK = 36
    const val MIN_KERNEL_MAJOR = 4
    const val MIN_KERNEL_MINOR = 17      // MAP_FIXED_NOREPLACE (the nucleus's reservation: the translator)
    const val MIN_KERNEL32_MAJOR = 3
    const val MIN_KERNEL32_MINOR = 17    // memfd_create (native ARM32; hrt_cpu.c emulates MAP_FIXED_NOREPLACE before 4.17)
    const val MIN_SDK = 29
    const val MAX_PATH = 119             // romload.h keeps 120 characters per path
    const val MB = 1L shl 20

    fun evaluate(f: Facts): List<Check> = listOf(
        cpu(f), pageSize(f), android(f), kernel(f), lib(f), firmware(f), paths(f), storage(f), memory(f), power(f),
        notifications(f),
    )

    fun canBoot(list: List<Check>) = list.none { it.level == Level.ERROR }

    fun cpu(f: Facts): Check {
        val id = "cpu"
        val t = "CPU architecture"
        val has64 = "arm64-v8a" in f.abis64
        val primary = f.supportedAbis.firstOrNull() ?: "?"
        return when {
            // a 32-bit-only phone (an armv7 CPU, or 32-bit Android on an arm64 CPU): the 808's code runs natively
            // a 32-bit Linux kernel (uname "armv7l"; an arm64 kernel says "aarch64" or "armv8l", S23 2026-12-02) keeps user space
            // below 0xC0000000, the 32-bit program is linked at 0xD0000000 [inferred: android/hacks.md "32-bit phones"]
            !has64 && primary == "armeabi-v7a" && f.osArch == "armv7l" -> Check(id, t, Level.ERROR,
                "32-bit Linux kernel ($primary, ${f.osArch}): its user space ends below where the phone program runs.",
                "Not supported yet; a phone with a 64-bit kernel (even with 32-bit Android) works.")
            !has64 && primary == "armeabi-v7a" -> Check(id, t, Level.OK,
                "32-bit ARM (armeabi-v7a, ${f.osArch}), ${f.cpus} CPUs: native ARM32 only (no translator)")
            !has64 -> Check(id, t, Level.ERROR,
                "This device has no ARM support the app can use (ABIs: ${f.supportedAbis.joinToString()}).",
                "Use a phone with an ARM CPU (arm64-v8a or armeabi-v7a).")
            primary != "arm64-v8a" -> Check(id, t, Level.ERROR,
                "The device's own CPU is $primary; arm64 code would run through a translation layer " +
                    "(native bridge), which cannot run the Symbian kernel's memory layout.",
                "Use a phone with an ARM CPU (not an x86 emulator or Chromebook).")
            !f.is64BitProcess -> Check(id, t, Level.ERROR,
                "The app runs as a 32-bit process although the device has arm64-v8a.",
                "Reinstall the app (it ships arm64-v8a code only).")
            else -> Check(id, t, Level.OK, "arm64-v8a (${f.osArch}), ${f.cpus} CPUs")
        }
    }

    fun pageSize(f: Facts): Check = when (f.pageSize) {
        4096L -> Check("pagesize", "Memory page size", Level.OK, "4 KB")
        else -> Check("pagesize", "Memory page size", Level.ERROR,
            "This phone's Linux kernel uses ${f.pageSize / 1024} KB memory pages. The Symbian kernel and the " +
                "translator protect memory in 4 KB pages (guard pages, page rights, code that changes), so they " +
                "cannot run on it.",
            "If the phone has a developer option \"Boot with 16 KB page size\", turn it off and restart. " +
                "Otherwise this phone is not supported.")
    }

    fun android(f: Facts): Check = when {
        f.sdkInt < MIN_SDK -> Check("android", "Android version", Level.ERROR,
            "Android ${f.androidRelease} (API ${f.sdkInt}) is older than Android 10.", "Android 10 or newer is needed.")
        f.sdkInt > NEWEST_TESTED_SDK -> Check("android", "Android version", Level.WARN,
            "Android ${f.androidRelease} (API ${f.sdkInt}) is newer than the newest tested (API $NEWEST_TESTED_SDK): " +
                "its app sandbox may refuse a system call (the start check below will tell).")
        else -> Check("android", "Android version", Level.OK, "Android ${f.androidRelease} (API ${f.sdkInt})")
    }

    /** "5.15.123-android14-11-g..." -> (5, 15); null if it does not start with two numbers */
    fun kernelVersion(release: String): Pair<Int, Int>? {
        val m = Regex("""^(\d+)\.(\d+)""").find(release) ?: return null
        return m.groupValues[1].toInt() to m.groupValues[2].toInt()
    }

    fun kernel(f: Facts): Check {
        val v = kernelVersion(f.kernelRelease)
        fun below(maj: Int, min: Int) = v != null && (v.first < maj || (v.first == maj && v.second < min))
        val old = below(MIN_KERNEL_MAJOR, MIN_KERNEL_MINOR)
        val can32 = f.abis32.any { it == "armeabi-v7a" }
        return when {
            v == null -> Check("kernel", "Linux kernel", Level.WARN,
                "Unknown kernel version \"${f.kernelRelease}\"; the start check will tell if it works.")
            below(MIN_KERNEL32_MAJOR, MIN_KERNEL32_MINOR) -> Check("kernel", "Linux kernel", Level.ERROR,
                "Linux ${v!!.first}.${v.second} is older than 3.17 (no memfd_create).", "A phone with a newer kernel is needed.")
            old && can32 -> Check("kernel", "Linux kernel", Level.OK,
                "${f.kernelRelease} (older than 4.17: native ARM32 only, no translator)")
            old -> Check("kernel", "Linux kernel", Level.ERROR,
                "Linux ${v.first}.${v.second} is older than 4.17: it cannot reserve memory at a fixed place " +
                    "without replacing what is there (MAP_FIXED_NOREPLACE).",
                "A phone with a newer kernel (Android 11+ phones usually have 4.19 or newer) is needed.")
            else -> Check("kernel", "Linux kernel", Level.OK, f.kernelRelease)
        }
    }

    fun lib(f: Facts): Check {
        val l = f.lib
        val t = "Phone program (${java.io.File(l.path).name})"
        return when {
            !l.exists -> Check("lib", t, Level.ERROR,
                "The phone program is not in ${l.path}: the installer did not extract the app's native libraries.",
                "Reinstall the APK (it asks for extracted libraries: extractNativeLibs=true). Installs through an " +
                    "app store that repacks APKs may drop this.")
            !l.executable -> Check("lib", t, Level.ERROR,
                "The phone program in ${l.path} is not executable.", "Reinstall the app.")
            l.elf != "ok" -> Check("lib", t, Level.ERROR,
                "The phone program is damaged: ${l.elf}.", "Reinstall the app.")
            !l.trailer && !l.path.endsWith("libsymbian32.so") -> Check("lib", t, Level.ERROR,
                "The phone program has lost its kernel image (the installer stripped it?).",
                "Reinstall the APK built from this project (debug symbols are kept on purpose).")
            else -> Check("lib", t, Level.OK, "${l.size / MB} MB, extracted and executable")
        }
    }

    fun firmware(f: Facts): Check {
        val fw = f.firmware
        val t = "Nokia 808 firmware"
        return when (fw.state) {
            "installed" -> Check("firmware", t, Level.OK, "${fw.rom}: ROM, ROFS, drives")
            "importable" -> if (fw.detail == "inside the app") Check("firmware", t, Level.WARN,
                "The firmware inside this app is being unpacked (first start: a minute or two).", "Wait; the phone can boot after it.")
            else Check("firmware", t, Level.WARN,
                "A firmware pack is waiting to be imported (${fw.detail}).", "Tap \"Import firmware\".")
            "damaged" -> Check("firmware", t, Level.ERROR, "The imported firmware is incomplete: ${fw.detail}.",
                "Push the pack again (tools/hosted/android/firmware_pack.py --push) and import it.")
            else -> Check("firmware", t, Level.ERROR,
                "No 808 firmware. The app never contains it: you provide your own phone's ROM and drives.",
                "On the PC: python3 tools/hosted/android/firmware_pack.py --push, then \"Import firmware\".")
        }
    }

    fun paths(f: Facts): Check = if (f.filesDirLength <= MAX_PATH)
        Check("paths", "File paths", Level.OK, "longest ${f.filesDirLength} characters")
    else Check("paths", "File paths", Level.ERROR,
        "The app's storage path is ${f.filesDirLength} characters long; the phone program keeps $MAX_PATH.",
        "Install the app for the main user (secondary users and work profiles have longer paths).")

    fun storage(f: Facts): Check {
        val need = (if (f.firmware.state == "importable") f.firmware.bytesNeeded else 0) + 200 * MB
        val want = need + f.storeBudgetMb * MB
        return when {
            f.freeBytes < need -> Check("storage", "Free storage", Level.ERROR,
                "${f.freeBytes / MB} MB free; at least ${need / MB} MB are needed (firmware and the first run).",
                "Free some storage on the phone.")
            f.freeBytes < want -> Check("storage", "Free storage", Level.WARN,
                "${f.freeBytes / MB} MB free: the translation store (up to ${f.storeBudgetMb} MB) will be cut " +
                    "short, so later starts translate more.")
            else -> Check("storage", "Free storage", Level.OK, "${f.freeBytes / MB} MB free")
        }
    }

    fun memory(f: Facts): Check = when {
        f.totalMem in 1 until 2048 * MB -> Check("memory", "Memory", Level.ERROR,
            "${f.totalMem / MB} MB of RAM; the 808 needs about 1 GB on top of Android.", "Use a phone with 3 GB or more.")
        f.lowRamDevice || f.availMem in 1 until 1024 * MB -> Check("memory", "Memory", Level.WARN,
            "${f.availMem / MB} MB available now: Android may stop the phone program to free memory.",
            "Close other apps.")
        else -> Check("memory", "Memory", Level.OK, "${f.totalMem / MB} MB, ${f.availMem / MB} MB available")
    }

    fun power(f: Facts): Check = if (f.powerSave)
        Check("power", "Battery saver", Level.WARN, "Battery saver is on: the phone program runs slower and may be stopped in the background.")
    else Check("power", "Battery saver", Level.OK, "off")

    fun notifications(f: Facts): Check = if (f.notificationsAllowed)
        Check("notify", "Notifications", Level.OK, "allowed (the running phone shows one)")
    else Check("notify", "Notifications", Level.INFO,
        "Not allowed: the phone still runs, but its \"running\" notification is hidden.")
}

/** the nucleus's refusals: exit status = EXIT_BASE + index (src/hosted/nucleus/nu_check.h, NU_CHECK_*) */
object NucleusCodes {
    const val EXIT_BASE = 100
    val NAMES = arrayOf(
        "ok", "pagesize", "no-pagesz", "no-fp", "reserve", "view", "memfd", "image", "execmem", "thread", "signal", "jit",
        "store",
    )

    fun name(exit: Int): String? = (exit - EXIT_BASE).takeIf { it in 1 until NAMES.size }?.let { NAMES[it] }

    /** what a person reads for a refusal, and what they can do */
    fun explain(name: String): Pair<String, String> = when (name) {
        "pagesize" -> "The phone's kernel does not use 4 KB memory pages." to
            "Turn off a \"16 KB page size\" developer option if there is one; otherwise this phone is not supported."
        "no-pagesz" -> "The phone program was not started normally (no page size from Linux)." to "Reinstall the app."
        "no-fp" -> "The CPU has no floating point / SIMD unit." to "This phone is not supported."
        "reserve" -> "The low 4 GB of the program's address space are not free after it starts." to
            "Something (a security tool, a hooking framework) loads into every program; disable it, or report the " +
            "probe's address list."
        "view" -> "There is not enough virtual address space (8 GB) for the guest view." to
            "Report it with the probe lines (the kernel may use a small address space)."
        "memfd" -> "Android refused the shared memory (memfd) the phone's memory lives in." to
            "Report it with the probe lines: this Android build's sandbox differs from AOSP."
        "image" -> "The phone program has no kernel image (damaged install)." to "Reinstall the app."
        "execmem" -> "Android refused memory that is written and then run (the translator needs it)." to
            "This Android build forbids JIT for helper programs; report it with the probe lines."
        "thread" -> "A thread could not be started or synchronised." to "Report it with the probe lines."
        "signal" -> "Signals (fault handling, thread interrupts) did not work as Linux defines them." to
            "Report it with the probe lines."
        "jit" -> "Generated code did not run as written (instruction cache)." to "Report it with the probe lines."
        "store" -> "The translation store directory is not writable." to "Clear the app's storage and try again."
        else -> "Unknown refusal \"$name\"." to "Report it with the probe lines."
    }
}
