package com.xxiao.ilemu

import android.content.Context
import android.os.Build
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import androidx.annotation.StringRes
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import java.io.File

internal enum class SessionExecutor(val argument: String, @get:StringRes val label: Int) {
    JIT("jit", R.string.session_executor_jit),
    NATIVE_A32("native-a32", R.string.session_executor_native_a32);

    fun commandOptions(): Array<String> = when (this) {
        JIT -> emptyArray()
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
                pageSize > 0L && pageSize != 4096L ->
                    context.getString(R.string.session_executor_native_a32_page_size, pageSize / 1024L)
                "armeabi-v7a" !in Build.SUPPORTED_32_BIT_ABIS ->
                    context.getString(R.string.session_executor_native_a32_unsupported)
                !nativeRunner(context).canExecute() ->
                    context.getString(R.string.session_executor_native_a32_missing)
                else -> null
            }
        }
    }
}

internal data class SessionSettings(val container: Container) {
    fun bootArguments(context: Context): Array<String> = arrayOf(
        "boot", "--rootfs", ContainerRepository(context).rootfs(container).path,
        "--device", container.device,
        "--host-cache", ContainerRepository(context).cache(container).path,
        "--activation", "activated", "--network", "isolated",
        "--gles-backend", "vulkan", "--display", if (container.headless) "headless" else "sdl",
        "--cores", container.cores.toString(), "--jit-cache-mib", container.jitCacheMiB.toString(),
        "--jit-artifact-disk-mib", "128",
        *AppSettings(context).sessionExecutor.commandOptions(),
        "--control-stdin"
    )

    companion object {
        fun smokeArguments(context: Context): Array<String> {
            val executor = AppSettings(context).sessionExecutor
            return if (executor == SessionExecutor.NATIVE_A32) {
                arrayOf("smoke", "--cores", "1", *executor.commandOptions())
            } else {
                arrayOf("smoke", "--cores", "2", "--jit-cache-mib", "16")
            }
        }
    }
}
