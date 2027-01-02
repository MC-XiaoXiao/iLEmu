// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.containers

import android.content.Context
import com.xxiao.ilemu.NativeBridge
import com.xxiao.ilemu.R
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.util.concurrent.Executors

// Host file work never runs on the Android UI or emulator execution threads.
internal object ContainerTasks {
    private val busy = MutableStateFlow<Set<String>>(emptySet())
    val activeIds = busy.asStateFlow()
    private val executor = Executors.newSingleThreadExecutor()

    fun isBusy(id: String) = id in busy.value

    @Synchronized fun reserve(id: String): Boolean {
        if (isBusy(id)) return false
        busy.value = busy.value + id
        return true
    }

    @Synchronized fun release(id: String) { busy.value = busy.value - id }

    fun reclaimNativeSessionMemory() {
        executor.execute { NativeBridge.reclaimNativeSessionRetention() }
    }

    fun run(context: Context, id: String, operation: () -> Unit, completed: (Throwable?) -> Unit) {
        check(reserve(id)) { context.getString(R.string.error_container_in_use) }
        executor.execute {
            val result = runCatching(operation)
            release(id)
            completed(result.exceptionOrNull())
        }
    }

    fun sessionEnded(context: Context, id: String) {
        // Activity destruction can precede SDL_main returning. Keep ownership
        // until the native guest has stopped writing its data.
        executor.execute {
            try {
                while (NativeBridge.isRunning()) Thread.sleep(100)
                val repository = ContainerRepository(context)
                val container = repository.get(id)
                if (container.storageTree.isNotEmpty()) {
                    ContainerStorage(context).checkpoint(container, dataOnly = true)
                    repository.update(id) { it.copy(dirty = false, error = "") }
                }
            } catch (error: Exception) {
                runCatching {
                    ContainerRepository(context).update(id) {
                        it.copy(error = context.getString(R.string.error_directory_sync_failed, error.message))
                    }
                }
            } finally { release(id) }
        }
    }
}
