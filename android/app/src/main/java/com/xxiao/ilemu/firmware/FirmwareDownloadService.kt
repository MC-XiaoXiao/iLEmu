// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.SystemClock
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import com.liulishuo.okdownload.DownloadTask
import com.liulishuo.okdownload.OkDownload
import com.liulishuo.okdownload.core.breakpoint.BlockInfo
import com.liulishuo.okdownload.core.breakpoint.BreakpointInfo
import com.liulishuo.okdownload.core.cause.EndCause
import com.liulishuo.okdownload.core.file.FirmwareFileStrategy
import com.liulishuo.okdownload.core.listener.DownloadListener4
import com.liulishuo.okdownload.core.listener.assist.Listener4Assist
import com.xxiao.ilemu.MainActivity
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.*
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException

class FirmwareDownloadService : Service() {
    private var task: DownloadTask? = null
    private var container: Container? = null
    private var lockedFirmware: String? = null
    private lateinit var repository: ContainerRepository
    private lateinit var firmwareStore: DownloadedFirmwareStore
    // Only the worker touches OkDownload, the files and the current reservation.
    // A pause can interrupt verification even while the worker is inside it.
    private val worker = Executors.newSingleThreadExecutor()
    private val main = Handler(Looper.getMainLooper())
    @Volatile private var destroyed = false
    private val requests = DownloadRequests()
    private var activeStart = 0
    private val paused get() = destroyed || activeStart <= requests.pauseThrough
    private var state = DownloadState()
    private var lastStagePublishAt = 0L
    private var handledStart = 0
    private var latestStart = 0

    override fun onCreate() {
        super.onCreate()
        repository = ContainerRepository(this)
        firmwareStore = DownloadedFirmwareStore(this)
        getSystemService(NotificationManager::class.java).createNotificationChannel(
            NotificationChannel(CHANNEL, getString(R.string.download_notification_channel_name), NotificationManager.IMPORTANCE_LOW))
    }
    override fun onBind(intent: Intent?): IBinder? = null
    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        latestStart = startId
        val cancel = intent?.action == PAUSE
        val id = intent?.getStringExtra("id")
        val owner = requests.owner
        if (cancel) requests.pause(startId)
        if (!cancel && owner == null) foreground()
        val start = if (!cancel && id != null) requests.request(id, startId) else null
        val waitingForCancel = requests.pending?.startId == startId
        worker.execute {
            handledStart = startId
            if (destroyed) return@execute
            when {
                cancel -> {
                    try {
                        task?.cancel()
                        if (container == null) stopIfIdle()
                    } catch (error: Exception) {
                        failAndFinish(error)
                    }
                }
                start != null -> begin(start.id, start.startId)
                else -> {
                    if (!waitingForCancel && id != null && id != owner?.id) {
                        runCatching {
                            val waiting = repository.get(id)
                            DownloadState.write(repository, waiting, DownloadState.read(repository, waiting)
                                .copy(phase = DownloadPhase.WAITING, error = getString(R.string.download_another_task_running_error)))
                        }
                        main.post {
                            android.widget.Toast.makeText(applicationContext, R.string.download_another_task_running_toast, android.widget.Toast.LENGTH_SHORT).show()
                        }
                    }
                    if (container == null) stopIfIdle()
                }
            }
        }
        return START_NOT_STICKY
    }

    private fun begin(id: String, startId: Int) {
        activeStart = startId
        try {
            initializeDownloader(applicationContext)
            // Migration skips busy entries. Run it before reserving this one,
            // even if the user has never opened the firmware settings.
            firmwareStore.migrateLegacy()
            val entry = repository.get(id)
            check(ContainerTasks.reserve(id)) { getString(R.string.error_container_in_use) }
            container = entry
            lastStagePublishAt = 0L
            state = DownloadState.read(repository, entry).copy(phase = DownloadPhase.CONNECTING, error = "", warning = "", stagePercent = -1)
            publish()
            if (paused) {
                state = state.copy(phase = DownloadPhase.PAUSED)
                publish()
                finish()
                return
            }
            val release = FirmwareRelease.fromJson(entry.firmware?.json() ?: error(getString(R.string.firmware_not_selected)))
            val firmwareDir = firmwareStore.directory.apply { mkdirs() }
            val filename = DownloadedFirmwareStore.filenameFor(release)
            check(DownloadedFirmwareStore.reserve(filename)) { getString(R.string.firmware_file_in_use_wait) }
            lockedFirmware = filename
            val verified = firmwareStore.firmwareFile(release)
            val partial = firmwareStore.partialFile(release)
            val existingPartial = if (partial.isFile) partial.length() else 0L
            check(verified.isFile || firmwareDir.usableSpace > (release.size - existingPartial).coerceAtLeast(0) + 64L * 1024 * 1024) {
                getString(R.string.error_insufficient_storage)
            }
            if (verified.isFile) {
                finishDownload(entry, release, verified)
            } else {
                task = DownloadTask.Builder(release.url, firmwareDir.path, partial.name)
                    .setConnectionCount(AppSettings(this).downloadThreads).setPreAllocateLength(true).setAutoCallbackToUIThread(false)
                    .setMinIntervalMillisCallbackProcess(1000).setPassIfAlreadyCompleted(true).build()
                task!!.enqueue(listener(entry, release, partial))
            }
        } catch (error: Exception) {
            failAndFinish(error)
        }
    }

    private fun failAndFinish(error: Exception) {
        if (activeStart == 0) return
        if (!paused) runCatching { fail(error) }
        finish()
    }

    private fun enqueueCallback(source: DownloadTask, action: () -> Unit) {
        try {
            worker.execute {
                if (destroyed || source !== task) return@execute
                try {
                    action()
                } catch (error: Exception) {
                    runCatching { source.cancel() }
                    failAndFinish(error)
                }
            }
        } catch (_: RejectedExecutionException) {
            // OkDownload can deliver a final callback after service destruction.
        }
    }

    private fun listener(entry: Container, release: FirmwareRelease, partial: File) = object : DownloadListener4() {
        override fun taskStart(task: DownloadTask) = Unit
        override fun connectStart(task: DownloadTask, blockIndex: Int, headers: MutableMap<String, MutableList<String>>) = Unit
        override fun connectEnd(task: DownloadTask, blockIndex: Int, code: Int, headers: MutableMap<String, MutableList<String>>) = Unit
        override fun infoReady(task: DownloadTask, info: BreakpointInfo, fromBreakpoint: Boolean, model: Listener4Assist.Listener4Model) {
            val offset = info.totalOffset
            val length = info.totalLength
            val blocks = info.blockCount
            enqueueCallback(task) {
                state = state.copy(phase = DownloadPhase.DOWNLOADING, bytes = offset, total = length,
                    connections = blocks, resumed = fromBreakpoint, stagePercent = -1)
                publish()
            }
        }
        override fun progress(task: DownloadTask, currentOffset: Long) = enqueueCallback(task) {
            state = state.copy(bytes = currentOffset)
            publish()
        }
        override fun progressBlock(task: DownloadTask, blockIndex: Int, offset: Long) = Unit
        override fun blockEnd(task: DownloadTask, blockIndex: Int, info: BlockInfo) = Unit
        override fun taskEnd(task: DownloadTask, cause: EndCause, realCause: Exception?, model: Listener4Assist.Listener4Model) {
            enqueueCallback(task) {
                if (cause == EndCause.COMPLETED && !paused) {
                    finishDownload(entry, release, partial)
                } else {
                    val canceled = paused || cause == EndCause.CANCELED
                    state = state.copy(phase = if (canceled) DownloadPhase.PAUSED else DownloadPhase.DOWNLOAD_FAILED,
                        error = if (canceled) "" else realCause?.message ?: "", stagePercent = -1)
                    publish()
                    finish()
                }
            }
        }
    }

    private fun publishStage(phase: DownloadPhase, percent: Int?) {
        val normalized = percent?.coerceIn(0, 100) ?: -1
        val now = SystemClock.elapsedRealtime()
        val phaseChanged = state.phase != phase
        val percentChanged = state.stagePercent != normalized
        if (!phaseChanged && !percentChanged) return
        if (!phaseChanged && normalized != 100 && normalized != 0 && now - lastStagePublishAt < 250L) return
        state = state.copy(phase = phase, error = "", stagePercent = normalized)
        lastStagePublishAt = now
        publish()
    }

    private fun finishDownload(entry: Container, release: FirmwareRelease, file: File) {
        try {
            state = state.copy(phase = DownloadPhase.VERIFYING, bytes = file.length(), total = release.size, stagePercent = 0)
            lastStagePublishAt = SystemClock.elapsedRealtime()
            publish()
            try {
                val warning = FirmwareTransfer.verify(this, file, release, { paused }) { pct -> publishStage(DownloadPhase.VERIFYING, pct) }
                state = state.copy(warning = warning)
            } catch (error: Exception) {
                if (!paused) { file.delete(); task?.let { OkDownload.with().breakpointStore().remove(it.id) } }
                throw error
            }
            val verified = firmwareStore.firmwareFile(release)
            if (file != verified) {
                if (verified.exists()) check(verified.delete()) { getString(R.string.firmware_overwrite_failed) }
                check(file.renameTo(verified)) { getString(R.string.firmware_save_verified_failed) }
            }
            publishStage(DownloadPhase.SAVING_FIRMWARE, null)
            ContainerStorage(this).exportFirmware(entry, verified)
            FirmwarePreparation(this).prepare(repository.get(entry.id), verified, { paused }) { phase, percent ->
                publishStage(phase, percent)
            }
            state = state.copy(phase = DownloadPhase.READY, error = "", stagePercent = -1); publish()
        } catch (error: Exception) {
            if (paused) { state = state.copy(phase = DownloadPhase.PAUSED, stagePercent = -1); publish() } else fail(error)
        } finally { finish() }
    }

    private fun fail(error: Exception) {
        val verified = container?.let { firmwareStore.firmwareFile(it)?.isFile } == true
        state = state.copy(phase = if (verified) DownloadPhase.PREPARATION_FAILED else DownloadPhase.DOWNLOAD_FAILED, error = error.message ?: error.toString(), stagePercent = -1)
        publish()
    }
    private fun publish() {
        val current = container ?: return
        DownloadState.write(repository, current, state)
        if (!destroyed) getSystemService(NotificationManager::class.java).notify(NOTIFICATION, notification(current.name, state))
    }
    private fun notification(
        title: String = getString(R.string.download_notification_channel_name),
        state: DownloadState = DownloadState(DownloadPhase.CONNECTING),
    ): android.app.Notification {
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
        val pause = PendingIntent.getService(this, 0, Intent(this, FirmwareDownloadService::class.java).setAction(PAUSE), PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
        return NotificationCompat.Builder(this, CHANNEL).setSmallIcon(R.drawable.ic_download)
            .setContentTitle(title).setContentText(state.summary(this)).setContentIntent(open)
            .setOnlyAlertOnce(true).setOngoing(true).addAction(0, getString(R.string.download_notification_action_pause), pause)
            .setProgress(100, state.progressPercent ?: 0, state.progressPercent == null).build()
    }
    private fun foreground() {
        if (Build.VERSION.SDK_INT >= 29) startForeground(NOTIFICATION, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        else startForeground(NOTIFICATION, notification())
    }
    private fun finish() {
        if (activeStart == 0) return
        val current = container
        if (current != null && paused) {
            // A destroyed service rejects OkDownload's taskEnd callback. Commit
            // interruption ourselves before making the container available again.
            runCatching {
                val committed = DownloadState.read(repository, current)
                if (committed.phase != DownloadPhase.READY && committed.phase != DownloadPhase.PAUSED) {
                    state = committed.copy(phase = DownloadPhase.PAUSED, error = "", stagePercent = -1)
                    publish()
                }
            }.onFailure {
                android.util.Log.e("FirmwareDownload", "Could not persist paused state", it)
            }
        }
        activeStart = 0
        lockedFirmware?.let {
            DownloadedFirmwareStore.release(it)
            lockedFirmware = null
        }
        container?.let {
            ContainerTasks.release(it.id)
            container = null
        }
        task = null
        if (!destroyed) stopIfIdle()
    }

    private fun stopIfIdle() {
        val completedStart = handledStart
        main.post {
            if (!destroyed && latestStart == completedStart) {
                val next = requests.complete()
                if (next != null) {
                    worker.execute {
                        if (!destroyed) begin(next.id, next.startId)
                    }
                } else if (stopSelfResult(completedStart)) {
                    stopForeground(STOP_FOREGROUND_REMOVE)
                }
            }
        }
    }

    override fun onTimeout(startId: Int, fgsType: Int) {
        interruptDownload()
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun interruptDownload() {
        if (destroyed) return
        destroyed = true
        worker.execute {
            runCatching { task?.cancel() }
            finish()
        }
    }

    override fun onDestroy() {
        interruptDownload()
        worker.shutdown()
        super.onDestroy()
    }

    companion object {
        private const val CHANNEL = "firmware-download"
        private const val NOTIFICATION = 1001
        private const val PAUSE = "com.xxiao.ilemu.PAUSE_DOWNLOAD"
        private var initialized = false
        @Synchronized private fun initializeDownloader(context: Context) {
            if (!initialized) {
                OkDownload.setSingletonInstance(OkDownload.Builder(context)
                    .processFileStrategy(FirmwareFileStrategy()).build())
                initialized = true
            }
        }
        internal fun clearBreakpoint(context: Context, url: String, parentPath: String, filename: String) {
            initializeDownloader(context.applicationContext)
            val task = DownloadTask.Builder(url, parentPath, filename).build()
            OkDownload.with().breakpointStore().remove(task.id)
        }
        fun start(context: Context, id: String) = ContextCompat.startForegroundService(context,
            Intent(context, FirmwareDownloadService::class.java).putExtra("id", id))
        fun pause(context: Context) = context.startService(Intent(context, FirmwareDownloadService::class.java).setAction(PAUSE))
    }
}

// Main-thread command ordering. The worker reads only the cancellation watermark.
internal class DownloadRequests {
    data class Request(val id: String, val startId: Int)

    var owner: Request? = null
        private set
    var pending: Request? = null
        private set
    @Volatile var pauseThrough = 0
        private set

    fun pause(startId: Int) {
        pauseThrough = startId
        pending = null
    }

    fun request(id: String, startId: Int): Request? {
        val request = Request(id, startId)
        val current = owner
        if (current == null) {
            owner = request
            return request
        }
        if (current.startId <= pauseThrough && startId > pauseThrough) pending = request
        return null
    }

    fun complete(): Request? {
        owner = pending?.takeIf { it.startId > pauseThrough }
        pending = null
        return owner
    }
}
