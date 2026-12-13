package com.xxiao.ilemu.containers

import android.os.Handler
import android.os.Looper
import androidx.lifecycle.MutableLiveData
import androidx.lifecycle.ViewModel

// Keep writes attached to the editor across configuration changes.
internal class ContainerOperation : ViewModel() {
    data class State(val working: Boolean = false, val completed: Boolean = false, val error: Throwable? = null)
    val state = MutableLiveData(State())

    fun start(id: String, operation: () -> Unit, onPrepared: (() -> Unit)? = null) {
        check(state.value?.working != true)
        state.value = State(working = true)
        try {
            ContainerTasks.run(id, operation) { error ->
                Handler(Looper.getMainLooper()).post {
                    val result = error ?: runCatching { onPrepared?.invoke() }.exceptionOrNull()
                    state.value = State(completed = result == null && onPrepared != null, error = result)
                }
            }
        } catch (error: Exception) {
            state.value = State(error = error)
        }
    }
}
