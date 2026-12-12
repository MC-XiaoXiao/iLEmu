package com.xxiao.ilemu

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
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

    // Accessed on the UI thread. SDL owns process-wide Java state until the
    // old Activity has finished onDestroy, even after SDL_main has returned.
    private var activityReserved = false
    private var activeContainerId: String? = null

    fun prepareSession(cacheDirectory: File, containerId: String? = null): Boolean {
        if (activityReserved || !prepare(File(cacheDirectory, "jit-native-v1").path)) return false
        activityReserved = true
        activeContainerId = containerId
        return true
    }

    fun releaseActivity() { activityReserved = false; activeContainerId = null }

    fun ownsRunningSession(id: String): Boolean = activityReserved && activeContainerId == id && isRunning()

    fun releaseSessionMemory() {
        // Invalidating the epoch is constant-time even while a session quits;
        // its store must not refill the pool after this notification.
        suspendNativeSessionRetention()
        ContainerTasks.reclaimNativeSessionMemory()
    }

    external fun observePanel(enabled: Boolean)
    external fun beginAndroidTouchBatch(): Boolean
    external fun annotateAndroidTouchSample(device: Int, finger: Int, action: Int,
        whenNs: Long, x: Float, y: Float)
    external fun endAndroidTouchBatch()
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
