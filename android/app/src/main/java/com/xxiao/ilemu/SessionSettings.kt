package com.xxiao.ilemu

import android.content.Context
import android.os.Build
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import androidx.annotation.StringRes
import com.xxiao.ilemu.containers.*
import java.io.File

internal enum class SessionExecutor(val argument: String, @get:StringRes val label: Int) {
    JIT("jit", R.string.session_executor_jit),
    NATIVE_A32("native-a32", R.string.session_executor_native_a32);

    fun commandOptions(container: Container): Array<String> = when (this) {
        JIT -> arrayOf(
            "--cores", container.cores.toString(), "--jit-cache-mib", container.jitCacheMiB.toString(),
            "--jit-artifact-disk-mib", "256"
        )
        NATIVE_A32 -> arrayOf(FLAG, argument)
    }

    companion object {
        private const val FLAG = "--executor"

        fun fromArguments(arguments: Array<out String>): SessionExecutor {
            val end = arguments.indexOf("--").takeIf { it >= 0 } ?: arguments.size
            val index = arguments.indexOf(FLAG)
            return if (index >= 0 && index + 1 < end && arguments[index + 1] == NATIVE_A32.argument) {
                NATIVE_A32
            } else {
                JIT
            }
        }

        fun nativeRunner(context: Context): File =
            File(context.applicationInfo.nativeLibraryDir, "libilemu_native_a32_runner.so")

        fun nativeUnavailableReason(context: Context): String? {
            // Android's ELF backcompat mode leaves the kernel mapping granule unchanged.
            val pageSize = try {
                Os.sysconf(OsConstants._SC_PAGESIZE)
            } catch (_: ErrnoException) {
                0L
            }
            return when {
                "armeabi-v7a" !in Build.SUPPORTED_32_BIT_ABIS ->
                    context.getString(
                        if ("arm64-v8a" in Build.SUPPORTED_64_BIT_ABIS)
                            R.string.session_executor_native_a32_arm64_only
                        else
                            R.string.session_executor_native_a32_unsupported
                    )
                pageSize != 4096L ->
                    context.getString(R.string.session_executor_native_a32_page_size, pageSize / 1024L)
                !nativeRunner(context).canExecute() ->
                    context.getString(R.string.session_executor_native_a32_missing)
                else -> null
            }
        }

        fun nativeStatusDescription(context: Context): String =
            nativeUnavailableReason(context) ?: context.getString(R.string.session_executor_native_a32_supported)
    }
}

internal data class SessionSettings(val container: Container) {
    fun bootArguments(context: Context): Array<String> {
        val settings = AppSettings(context)
        val repository = ContainerRepository(context)
        val logo = ContainerLogo(repository.home(container)).active
        return arrayOf(
            "boot", "--rootfs", repository.rootfs(container).path,
            "--device", container.device,
            "--host-cache", repository.cache(container).path,
            "--activation", "activated",
            "--network", if (settings.networkAccess) "host" else "isolated",
            "--gles-backend", "vulkan", "--display", if (container.headless) "headless" else "sdl",
            *settings.sessionExecutor.commandOptions(container),
            "--control-stdin",
            *(if (settings.simulateScreenBrightness)
                emptyArray() else arrayOf("--disable-simulated-brightness"))
        ) + (logo?.let { arrayOf("--boot-logo", it.path) } ?: emptyArray())
    }
}
