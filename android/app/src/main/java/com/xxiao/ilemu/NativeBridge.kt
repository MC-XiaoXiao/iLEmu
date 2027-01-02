// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.system.Os
import com.xxiao.ilemu.containers.ContainerTasks
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.io.File
import java.security.KeyStore
import javax.crypto.KeyGenerator
import javax.crypto.Mac
import javax.crypto.SecretKey

internal object NativeBridge {
    init {
        System.loadLibrary("SDL2")
        System.loadLibrary("ilemu")
        ILEmuApplication.nativeLibrariesLoaded = true
    }

    // Serialize worker reservations. SDL owns process-wide Java state until the
    // old Activity has finished onDestroy, even after SDL_main has returned.
    data class Session(val owner: String?, val running: Boolean)
    private val session = MutableStateFlow<Session?>(null)
    val sessions = session.asStateFlow()

    @Synchronized fun prepareSession(cacheDirectory: File, containerId: String? = null): Boolean {
        if (session.value != null || !prepare(File(cacheDirectory, "jit-native-v1").path)) return false
        session.value = Session(containerId, running = false)
        return true
    }

    fun executionChanged(id: String?, running: Boolean) {
        val current = session.value ?: return
        if (current.owner == id) session.compareAndSet(current, current.copy(running = running))
    }

    // SDL sessions are exclusive. Keep dyld snapshots with their owner and
    // restore the application directory before another session can start.
    private val appTemp = Os.getenv("ILEMU_SHARED_CACHE_DIR")

    fun useContainerCache(context: Context, directory: File) {
        check(directory.isDirectory || directory.mkdirs()) { context.getString(R.string.error_container_cache_dir_create) }
        setNativeCacheDirectory(directory.absolutePath)
    }

    @Synchronized fun releaseActivity() {
        if (session.value?.owner != null && appTemp != null) setNativeCacheDirectory(appTemp)
        session.value = null
    }

    fun ownsRunningSession(id: String): Boolean = session.value?.owner == id && isRunning()

    fun releaseSessionMemory() {
        // Invalidating the epoch is constant-time even while a session quits;
        // its store must not refill the pool after this notification.
        suspendNativeSessionRetention()
        ContainerTasks.reclaimNativeSessionMemory()
    }

    external fun notifyKeyInput()
    external fun observePanel(enabled: Boolean)
    external fun setSurfaceAvailable(available: Boolean)
    external fun submitAndroidTouchBatch(sdlActivity: Class<*>, samples: IntArray,
        times: LongArray, count: Int)
    external fun isRunning(): Boolean
    external fun installApplication(stagingDirectory: String): Int
    private val nativeCacheKey: SecretKey by lazy {
        val alias = "ilemu.native-cache.hmac.v1"
        val store = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        store.getKey(alias, null) as SecretKey? ?: KeyGenerator.getInstance(
            KeyProperties.KEY_ALGORITHM_HMAC_SHA256, "AndroidKeyStore"
        ).run {
            init(KeyGenParameterSpec.Builder(alias, KeyProperties.PURPOSE_SIGN)
                .setKeySize(256).build())
            generateKey()
        }
    }

    // JNI authenticates a domain-separated digest of the complete cache prefix.
    // The signing key remains in AndroidKeyStore across application restarts.
    @JvmStatic private fun authenticateNativeCache(message: ByteArray): ByteArray =
        Mac.getInstance("HmacSHA256").run {
            init(nativeCacheKey)
            doFinal(message)
        }

    private external fun prepare(cacheDirectory: String): Boolean
    private external fun suspendNativeSessionRetention()
    external fun reclaimNativeSessionRetention()
    external fun command(path: String, command: String, stop: Boolean): Boolean
}
