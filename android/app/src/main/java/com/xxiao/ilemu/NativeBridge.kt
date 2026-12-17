package com.xxiao.ilemu

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.system.Os
import com.xxiao.ilemu.containers.ContainerTasks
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
    @Volatile private var activityReserved = false
    @Volatile private var activeContainerId: String? = null

    @Synchronized fun prepareSession(cacheDirectory: File, containerId: String? = null): Boolean {
        if (activityReserved || !prepare(File(cacheDirectory, "jit-native-v1").path)) return false
        activeContainerId = containerId
        activityReserved = true
        return true
    }

    // SDL sessions are exclusive. Keep dyld snapshots with their owner and
    // restore the application directory before another session can start.
    private val appTemp = Os.getenv("TMPDIR")

    fun useContainerCache(directory: File) {
        check(directory.isDirectory || directory.mkdirs()) { "无法创建容器缓存目录" }
        Os.setenv("TMPDIR", directory.absolutePath, true)
    }

    @Synchronized fun releaseActivity() {
        if (activeContainerId != null && appTemp != null) Os.setenv("TMPDIR", appTemp, true)
        activeContainerId = null
        activityReserved = false
    }

    fun ownsRunningSession(id: String): Boolean = activityReserved && activeContainerId == id && isRunning()

    fun releaseSessionMemory() {
        // Invalidating the epoch is constant-time even while a session quits;
        // its store must not refill the pool after this notification.
        suspendNativeSessionRetention()
        ContainerTasks.reclaimNativeSessionMemory()
    }

    external fun observePanel(enabled: Boolean)
    external fun submitAndroidTouchBatch(sdlActivity: Class<*>, samples: IntArray,
        times: LongArray, count: Int)
    external fun isRunning(): Boolean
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
