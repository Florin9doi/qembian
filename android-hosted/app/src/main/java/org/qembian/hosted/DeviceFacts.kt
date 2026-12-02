// DeviceFacts.kt: the Android side of the checks (Checks.kt): reads the device into a Facts value.
package org.qembian.hosted

import android.app.ActivityManager
import android.app.NotificationManager
import android.content.Context
import android.os.Build
import android.os.PowerManager
import android.system.Os
import android.system.OsConstants
import java.io.File

object DeviceFacts {
    const val STORE_MB = 1024L       // XLAT_STORE_MB (docs/hosted-eka2/arm64/store-budget.md)

    fun libFile(ctx: Context, e: Engine = Engine.XLAT64) = File(ctx.applicationInfo.nativeLibraryDir, e.lib)

    private fun readSys(path: String): String? = try { File(path).readText().trim() } catch (e: Exception) { null }

    fun engineFacts(ctx: Context): EngineFacts {
        val cpus = Runtime.getRuntime().availableProcessors()
        val freq = (0 until cpus).mapNotNull { c ->
            readSys("/sys/devices/system/cpu/cpu$c/cpufreq/cpuinfo_max_freq")?.toLongOrNull()?.let { c to it }
        }.toMap()
        return EngineFacts(Build.SUPPORTED_32_BIT_ABIS.toList(), readSys("/sys/devices/system/cpu/aarch32_el0"), cpus, freq,
            try { ElfCheck.read32(libFile(ctx, Engine.NATIVE32)) } catch (e: Exception) { "unreadable: ${e.message}" },
            native32Failed(ctx), has64 = !only32())
    }

    /** kept per installed version: a new APK (a new 32-bit program) tries native again */
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("engine", Context.MODE_PRIVATE)
    private fun versionKey(ctx: Context) = "native32_failed_" + ctx.packageManager.getPackageInfo(ctx.packageName, 0).lastUpdateTime
    fun native32Failed(ctx: Context): String? = prefs(ctx).getString(versionKey(ctx), null)
    fun setNative32Failed(ctx: Context, why: String) { prefs(ctx).edit().putString(versionKey(ctx), why).apply()
    }

    /** a phone with no 64-bit ABI (armv7, or 32-bit Android on an arm64 CPU): native ARM32 only */
    fun only32(): Boolean = Build.SUPPORTED_64_BIT_ABIS.isEmpty()

    fun gather(ctx: Context, fw: Firmware): Facts {
        // the program the checks look at: the a64 one (its nucleus runs the start check), the 32-bit one on 32-bit phones
        val lib = libFile(ctx, if (only32()) Engine.NATIVE32 else Engine.XLAT64)
        val (elf, trailer) = try { if (only32()) ElfCheck.read32(lib) to false else ElfCheck.read(lib) }
                             catch (e: Exception) { "unreadable: ${e.message}" to false }
        val am = ctx.getSystemService(ActivityManager::class.java)
        val mi = ActivityManager.MemoryInfo().also { am.getMemoryInfo(it) }
        val pm = ctx.getSystemService(PowerManager::class.java)
        val nm = ctx.getSystemService(NotificationManager::class.java)
        return Facts(
            supportedAbis = Build.SUPPORTED_ABIS.toList(),
            abis64 = Build.SUPPORTED_64_BIT_ABIS.toList(),
            abis32 = Build.SUPPORTED_32_BIT_ABIS.toList(),
            osArch = System.getProperty("os.arch") ?: "?",
            is64BitProcess = android.os.Process.is64Bit(),
            pageSize = Os.sysconf(OsConstants._SC_PAGESIZE),
            sdkInt = Build.VERSION.SDK_INT,
            androidRelease = Build.VERSION.RELEASE,
            kernelRelease = Os.uname().release,
            lib = LibFacts(lib.path, lib.exists(), lib.canExecute(), lib.length(), elf, trailer),
            firmware = fw.facts(),
            filesDirLength = fw.longestPath(),
            freeBytes = ctx.filesDir.usableSpace,
            storeBudgetMb = STORE_MB,
            totalMem = mi.totalMem,
            availMem = mi.availMem,
            lowRamDevice = am.isLowRamDevice,
            powerSave = pm.isPowerSaveMode,
            notificationsAllowed = nm.areNotificationsEnabled(),
            cpus = Runtime.getRuntime().availableProcessors(),
        )
    }

    /** for the report: the phone, the build, the kernel */
    fun describe(): String = "${Build.MANUFACTURER} ${Build.MODEL} (${Build.DEVICE}), Android ${Build.VERSION.RELEASE} " +
        "(API ${Build.VERSION.SDK_INT}, ${Build.DISPLAY}), kernel ${Os.uname().release}, page size " +
        "${Os.sysconf(OsConstants._SC_PAGESIZE)}, ABIs ${Build.SUPPORTED_ABIS.joinToString(",")}"
}
