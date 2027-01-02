// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.containers

import android.app.Application
import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.AndroidViewModel
import com.xxiao.ilemu.R

// Keep writes attached to the editor across configuration changes.
internal class ContainerOperation(application: Application) : AndroidViewModel(application) {
    enum class Kind { SAVE, IMPORT, SYNC_STORAGE, DELETE }

    data class State(
        val working: Boolean = false,
        val completed: Boolean = false,
        val error: Throwable? = null,
        val progress: String? = null,
        val kind: Kind = Kind.SAVE,
    )
    var state by mutableStateOf(State())
        private set
    private val main = Handler(Looper.getMainLooper())

    fun reset() {
        if (!state.working) state = State()
    }

    fun consumeError() {
        if (state.error != null) state = state.copy(error = null)
    }

    fun updateProgress(message: String) {
        main.post {
            val current = state
            if (current.working && current.progress != message) {
                state = current.copy(progress = message)
            }
        }
    }

    fun start(
        id: String,
        operation: () -> Unit,
        onPrepared: (() -> Unit)? = null,
        kind: Kind = Kind.SAVE,
    ) {
        check(!state.working) { getApplication<Application>().getString(R.string.container_operation_wait) }
        state = State(working = true, kind = kind)
        try {
            ContainerTasks.run(getApplication(), id, operation) { error ->
                main.post {
                    val result = error ?: runCatching { onPrepared?.invoke() }.exceptionOrNull()
                    state = State(completed = result == null && onPrepared != null, error = result, kind = kind)
                }
            }
        } catch (error: Exception) {
            state = State(error = error, kind = kind)
        }
    }
}
