package com.xxiao.ilemu.containers

import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.ViewModel

// Keep writes attached to the editor across configuration changes.
internal class ContainerOperation : ViewModel() {
    data class State(val working: Boolean = false, val completed: Boolean = false, val error: Throwable? = null, val progress: String? = null)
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

    fun start(id: String, operation: () -> Unit, onPrepared: (() -> Unit)? = null) {
        check(!state.working)
        state = State(working = true)
        try {
            ContainerTasks.run(id, operation) { error ->
                main.post {
                    val result = error ?: runCatching { onPrepared?.invoke() }.exceptionOrNull()
                    state = State(completed = result == null && onPrepared != null, error = result)
                }
            }
        } catch (error: Exception) {
            state = State(error = error)
        }
    }
}
