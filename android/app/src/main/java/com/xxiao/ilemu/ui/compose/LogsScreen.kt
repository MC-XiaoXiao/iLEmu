// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.graphics.Typeface
import android.util.TypedValue
import android.view.ViewGroup
import android.widget.TextView
import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.LogScrollView
import com.xxiao.ilemu.LogViewerController
import com.xxiao.ilemu.R
import com.xxiao.ilemu.SessionLogs
import com.xxiao.ilemu.containers.ContainerRepository

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun LogsScreen(
    active: Boolean,
    containerId: String,
    onBack: () -> Unit,
) {
    val context = LocalContext.current
    val resources = LocalResources.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val entry = remember(containerId) {
        ContainerRepository.cached(containerId)
    }
    if (entry == null) {
        LaunchedEffect(containerId) { onBack() }
        return
    }

    val app = context.applicationContext
    var controller by remember { mutableStateOf<LogViewerController?>(null) }
    var logTextView by remember { mutableStateOf<TextView?>(null) }
    var loaded by remember(containerId) { mutableStateOf(false) }
    var hasPaused by remember { mutableStateOf(false) }

    BackHandler(enabled = active, onBack = onBack)

    DisposableEffect(lifecycleOwner, controller, active) {
        val viewer = controller ?: return@DisposableEffect onDispose {}
        if (!active) return@DisposableEffect onDispose {}
        val observer = LifecycleEventObserver { _, event ->
            when (event) {
                Lifecycle.Event.ON_RESUME -> {
                    viewer.start(refreshNow = hasPaused)
                    hasPaused = false
                }
                Lifecycle.Event.ON_PAUSE -> {
                    hasPaused = true
                    viewer.stop()
                }
                else -> Unit
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
            viewer.stop()
        }
    }

    DisposableEffect(containerId) {
        onDispose {
            controller?.close()
            controller = null
            logTextView = null
        }
    }

    val textColorArgb = MaterialTheme.colorScheme.onSurface.toArgb()
    val bgColorArgb = MaterialTheme.colorScheme.background.toArgb()

    DetailLayout(
        topBar = {
            Column {
                TopAppBar(
                    title = {
                        Column {
                            Text(
                                text = stringResource(R.string.logs_title),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = entry.name,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    },
                    navigationIcon = {
                        IconButton(onClick = onBack) {
                            Icon(
                                painter = painterResource(R.drawable.ic_back),
                                contentDescription = stringResource(R.string.action_back),
                            )
                        }
                    },
                    actions = {
                        IconButton(onClick = { controller?.refresh(force = true, scrollToBottom = false) }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_refresh),
                                contentDescription = stringResource(R.string.refresh),
                            )
                        }
                        IconButton(onClick = { controller?.scrollToBottom() }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_scroll_bottom),
                                contentDescription = stringResource(R.string.logs_scroll_to_bottom),
                            )
                        }
                        IconButton(enabled = loaded, onClick = {
                            val content = logTextView?.text?.toString().orEmpty()
                            context.getSystemService(ClipboardManager::class.java)?.setPrimaryClip(
                                ClipData.newPlainText(resources.getString(R.string.logs_clipboard_label, entry.name), content),
                            )
                            Toast.makeText(context, R.string.logs_copied, Toast.LENGTH_SHORT).show()
                        }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_copy),
                                contentDescription = stringResource(R.string.logs_copy_action),
                            )
                        }
                        IconButton(enabled = loaded, onClick = {
                            val shareIntent = Intent(Intent.ACTION_SEND).apply {
                                type = "text/plain"
                                putExtra(Intent.EXTRA_SUBJECT, resources.getString(R.string.logs_share_subject, entry.name))
                                putExtra(Intent.EXTRA_TEXT, logTextView?.text?.toString().orEmpty())
                            }
                            context.startActivity(
                                Intent.createChooser(shareIntent, resources.getString(R.string.logs_share_chooser_title)),
                            )
                        }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_share),
                                contentDescription = stringResource(R.string.logs_share_action),
                            )
                        }
                    },
                    colors = TopAppBarDefaults.topAppBarColors(
                        containerColor = MaterialTheme.colorScheme.surface,
                        scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                    ),
                )
                HorizontalDivider(
                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
                )
            }
        },
    ) {
        AndroidView(
            modifier = Modifier.fillMaxSize(),
            factory = { ctx ->
                val density = ctx.resources.displayMetrics.density
                fun dp(v: Int) = (v * density).toInt()
                val textView = TextView(ctx).apply {
                    layoutParams = ViewGroup.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    )
                    typeface = Typeface.MONOSPACE
                    setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                    setTextColor(textColorArgb)
                    setTextIsSelectable(true)
                    setLineSpacing(0f, 1.2f)
                    setPadding(dp(16), dp(14), dp(16), dp(24))
                }
                val scrollView = LogScrollView(ctx).apply {
                    layoutParams = ViewGroup.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.MATCH_PARENT,
                    )
                    setBackgroundColor(bgColorArgb)
                    isFillViewport = true
                    addView(textView)
                }
                val viewer = LogViewerController(
                    scroll = scrollView,
                    log = textView,
                    file = { SessionLogs.file(app, entry) },
                    maxBytesProvider = { AppSettings(app).logTailBytes },
                    onInitialLoad = { loaded = true },
                )
                viewer.setAutoRefresh(true)
                logTextView = textView
                controller = viewer
                scrollView
            },
            update = { scrollView ->
                scrollView.setBackgroundColor(bgColorArgb)
                (scrollView.getChildAt(0) as? TextView)?.setTextColor(textColorArgb)
            },
        )
    }
}
