// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import android.content.Context
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.firmware.DownloadPhase
import com.xxiao.ilemu.firmware.DownloadState
import kotlinx.coroutines.delay

internal enum class ContainerBadgeKind { NONE, RUNNING, PREPARING, SYNCING, PENDING, ERROR }

@Immutable
internal data class ContainerCardModel(
    val container: Container,
    val metadata: String,
    val cardDescription: String,
    val primaryDescription: String,
    val logsDescription: String,
    val settingsDescription: String,
    val deleteDescription: String,
    val specs: String,
    val ready: Boolean,
    val canPrepare: Boolean,
    val busy: Boolean,
    val running: Boolean,
    val status: String,
    val detailText: String,
    val progress: Int?,
    val badgeLabel: String,
    val badgeKind: ContainerBadgeKind,
    val showingWarning: Boolean,
    val hasError: Boolean,
) {
    companion object {
        fun from(
            context: Context,
            value: Container,
            repository: ContainerRepository,
            models: Map<String, String>,
            busy: Boolean,
            runningId: String?,
        ): ContainerCardModel {
            val running = value.ready && busy && runningId == value.id
            val download = if (!value.ready || value.firmware != null) DownloadState.read(repository, value) else null
            val downloadError = !value.ready && !busy && download?.error?.isNotEmpty() == true
            val hasError = value.error.isNotEmpty() || downloadError
            val warning = if (value.ready) download?.warning.orEmpty() else ""
            val state = when {
                busy -> if (value.ready) {
                    context.getString(if (running) R.string.container_status_running else R.string.container_status_syncing)
                } else {
                    download!!.summary(context)
                }
                value.error.isNotEmpty() -> value.error
                value.dirty -> context.getString(R.string.container_status_sync_pending)
                value.ready -> warning
                else -> download!!.summary(context)
            }
            val (badgeLabel, badgeKind) = when {
                running -> context.getString(R.string.container_status_running) to ContainerBadgeKind.RUNNING
                busy && !value.ready -> context.getString(R.string.container_badge_preparing) to ContainerBadgeKind.PREPARING
                busy && value.ready -> context.getString(R.string.container_badge_syncing) to ContainerBadgeKind.SYNCING
                hasError -> context.getString(R.string.container_badge_error) to ContainerBadgeKind.ERROR
                value.dirty -> context.getString(R.string.container_badge_pending_sync) to ContainerBadgeKind.SYNCING
                !value.ready -> context.getString(R.string.container_badge_pending_prepare) to ContainerBadgeKind.PENDING
                else -> "" to ContainerBadgeKind.NONE
            }
            val modelLabel = models[value.device]?.let { "$it (${value.device})" } ?: value.device
            val osLabel = if (value.version.isNotEmpty() || value.build.isNotEmpty()) {
                "iOS ${value.version.ifEmpty { "—" }}" + value.build.takeIf { it.isNotEmpty() }?.let { " ($it)" }.orEmpty()
            } else ""
            val specParts = buildList {
                if (value.headless) add(context.getString(R.string.container_spec_headless))
                if (value.storageTree.isNotEmpty()) add(context.getString(R.string.container_spec_external_storage))
            }
            val waitingDownload = !value.ready && !busy && value.error.isEmpty() && !value.dirty &&
                download?.phase == DownloadPhase.WAITING && download.error.isEmpty()
            val detailText = when {
                running -> ""
                waitingDownload -> context.getString(R.string.container_status_waiting_download)
                else -> state
            }
            val metadata = if (osLabel.isNotEmpty()) "$modelLabel\n$osLabel" else modelLabel
            val separator = context.getString(R.string.list_separator)
            val description = listOf(value.name, metadata.replace("\n", separator), badgeLabel, detailText)
                .filter { it.isNotEmpty() }.joinToString(separator)
            val primaryLabel = context.getString(
                when {
                    running -> R.string.action_close
                    value.ready -> R.string.container_action_start
                    busy -> R.string.container_action_pause_prepare
                    else -> R.string.container_action_resume_prepare
                },
            )
            return ContainerCardModel(
                container = value,
                metadata = metadata,
                cardDescription = description,
                primaryDescription = context.getString(R.string.container_action_primary_description, primaryLabel, value.name),
                logsDescription = context.getString(R.string.container_action_logs_description, value.name),
                settingsDescription = context.getString(R.string.container_action_settings_description, value.name),
                deleteDescription = context.getString(R.string.container_action_delete_description, value.name),
                specs = specParts.joinToString(separator),
                ready = value.ready,
                canPrepare = value.firmware != null,
                busy = busy,
                running = running,
                status = state,
                detailText = detailText,
                progress = download?.progressPercent,
                badgeLabel = badgeLabel,
                badgeKind = badgeKind,
                showingWarning = value.ready && !busy && value.error.isEmpty() && !value.dirty && warning.isNotEmpty(),
                hasError = hasError,
            )
        }
    }
}

@Composable
internal fun ContainerCardItem(
    model: ContainerCardModel,
    isScreenActive: Boolean,
    onPrimary: () -> Unit,
    onLogs: () -> Unit,
    onSettings: () -> Unit,
    onDelete: () -> Unit,
    onClearWarning: (String) -> Unit,
    modifier: Modifier = Modifier,
) {
    // Auto-clear transient preparation warnings after being visible for 6 seconds.
    if (model.showingWarning && isScreenActive) {
        LaunchedEffect(model.container.id, model.status) {
            delay(6000L)
            onClearWarning(model.status)
        }
    }

    val primaryIcon: Int
    val primaryBg = when {
        model.running -> {
            primaryIcon = R.drawable.ic_stop
            MaterialTheme.colorScheme.errorContainer
        }
        model.ready -> {
            primaryIcon = R.drawable.ic_play
            MaterialTheme.colorScheme.primary
        }
        model.busy -> {
            primaryIcon = R.drawable.ic_pause
            MaterialTheme.colorScheme.primaryContainer
        }
        else -> {
            primaryIcon = R.drawable.ic_download
            MaterialTheme.colorScheme.primaryContainer
        }
    }
    val primaryFg = when {
        model.running -> MaterialTheme.colorScheme.onErrorContainer
        model.ready -> MaterialTheme.colorScheme.onPrimary
        else -> MaterialTheme.colorScheme.onPrimaryContainer
    }
    val primaryEnabled = if (model.ready) !model.busy || model.running else model.busy || model.canPrepare

    Card(
        onClick = { if (!model.busy) onSettings() },
        shape = RoundedCornerShape(28.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainer,
        ),
        modifier = modifier
            .fillMaxWidth()
            .semantics { contentDescription = model.cardDescription },
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = 16.dp, top = 14.dp, end = 12.dp, bottom = 6.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .padding(end = 12.dp),
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = model.container.name,
                            style = MaterialTheme.typography.titleMedium.copy(
                                fontSize = 17.sp,
                                fontWeight = FontWeight.Medium,
                            ),
                            color = MaterialTheme.colorScheme.onSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f, fill = false),
                        )
                        if (model.badgeKind != ContainerBadgeKind.NONE && model.badgeLabel.isNotEmpty()) {
                            Spacer(modifier = Modifier.width(8.dp))
                            ContainerStatusBadge(label = model.badgeLabel, kind = model.badgeKind)
                        }
                    }
                    Spacer(modifier = Modifier.height(3.dp))
                    Text(
                        text = model.metadata,
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }

                FilledIconButton(
                    onClick = onPrimary,
                    enabled = primaryEnabled,
                    shape = CircleShape,
                    colors = IconButtonDefaults.filledIconButtonColors(
                        containerColor = primaryBg,
                        contentColor = primaryFg,
                        disabledContainerColor = primaryBg.copy(alpha = 0.35f),
                        disabledContentColor = primaryFg.copy(alpha = 0.35f),
                    ),
                    modifier = Modifier
                        .padding(end = 4.dp)
                        .size(48.dp),
                ) {
                    Icon(
                        painter = painterResource(primaryIcon),
                        contentDescription = model.primaryDescription,
                        modifier = Modifier.size(if (primaryIcon == R.drawable.ic_play) 26.dp else 22.dp),
                    )
                }
            }

            if (model.detailText.isNotEmpty()) {
                Spacer(modifier = Modifier.height(8.dp))
                val detailColor = when {
                    model.hasError -> MaterialTheme.colorScheme.error
                    model.showingWarning -> MaterialTheme.colorScheme.tertiary
                    else -> MaterialTheme.colorScheme.onSurfaceVariant
                }
                Text(
                    text = model.detailText,
                    style = MaterialTheme.typography.bodySmall,
                    color = detailColor,
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(end = 4.dp),
                )
            }

            if (model.busy && !model.ready) {
                Spacer(modifier = Modifier.height(8.dp))
                val pct = model.progress
                if (pct == null) {
                    LinearProgressIndicator(
                        strokeCap = StrokeCap.Round,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(end = 4.dp)
                            .semantics { contentDescription = model.status },
                    )
                } else {
                    val animatedProgress by animateFloatAsState(
                        targetValue = (pct / 100f).coerceIn(0f, 1f),
                        animationSpec = tween(durationMillis = 240),
                        label = "firmwareProgress",
                    )
                    LinearProgressIndicator(
                        progress = { animatedProgress },
                        strokeCap = StrokeCap.Round,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(end = 4.dp)
                            .semantics { contentDescription = model.status },
                    )
                }
            }

            Spacer(modifier = Modifier.height(2.dp))
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = model.specs,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier
                        .weight(1f)
                        .padding(end = 8.dp),
                )
                IconButton(onClick = onLogs, modifier = Modifier.size(48.dp)) {
                    Icon(
                        painter = painterResource(R.drawable.ic_logs),
                        contentDescription = model.logsDescription,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(20.dp),
                    )
                }
                IconButton(
                    onClick = onSettings,
                    enabled = !model.busy,
                    modifier = Modifier
                        .size(48.dp)
                        .alpha(if (model.busy) 0.35f else 1f),
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_settings),
                        contentDescription = model.settingsDescription,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(20.dp),
                    )
                }
                IconButton(
                    onClick = onDelete,
                    enabled = !model.busy,
                    modifier = Modifier
                        .size(48.dp)
                        .alpha(if (model.busy) 0.35f else 1f),
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_delete),
                        contentDescription = model.deleteDescription,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(20.dp),
                    )
                }
            }
        }
    }
}

@Composable
private fun ContainerStatusBadge(
    label: String,
    kind: ContainerBadgeKind,
) {
    val (bg, fg) = when (kind) {
        ContainerBadgeKind.RUNNING,
        ContainerBadgeKind.PREPARING,
        -> MaterialTheme.colorScheme.primaryContainer to MaterialTheme.colorScheme.onPrimaryContainer
        ContainerBadgeKind.SYNCING ->
            MaterialTheme.colorScheme.secondaryContainer to MaterialTheme.colorScheme.onSecondaryContainer
        ContainerBadgeKind.ERROR ->
            MaterialTheme.colorScheme.errorContainer to MaterialTheme.colorScheme.onErrorContainer
        ContainerBadgeKind.PENDING ->
            MaterialTheme.colorScheme.surfaceContainerHighest to MaterialTheme.colorScheme.onSurfaceVariant
        ContainerBadgeKind.NONE -> return
    }
    Surface(
        color = bg,
        contentColor = fg,
        shape = RoundedCornerShape(10.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            maxLines = 1,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 2.dp),
        )
    }
}
