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
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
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
import androidx.compose.ui.res.painterResource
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
    containerId: String,
    onBack: () -> Unit,
) {
    val context = LocalContext.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val entry = remember(containerId) {
        runCatching { ContainerRepository(context).get(containerId) }.getOrNull()
    }
    if (entry == null) {
        LaunchedEffect(containerId) { onBack() }
        return
    }

    val logFile = remember(containerId) { SessionLogs.file(context, containerId) }
    var controller by remember { mutableStateOf<LogViewerController?>(null) }
    var logTextView by remember { mutableStateOf<TextView?>(null) }
    var hasPaused by remember { mutableStateOf(false) }

    BackHandler(onBack = onBack)

    DisposableEffect(lifecycleOwner, controller) {
        val viewer = controller ?: return@DisposableEffect onDispose {}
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
        if (lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) {
            viewer.start(refreshNow = false)
        }
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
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

    Scaffold(
        modifier = Modifier.fillMaxSize(),
        topBar = {
            Column {
                TopAppBar(
                    title = {
                        Column {
                            Text(
                                text = "运行日志",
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
                                contentDescription = "返回",
                            )
                        }
                    },
                    actions = {
                        IconButton(onClick = { controller?.refresh(force = true, scrollToBottom = false) }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_refresh),
                                contentDescription = "刷新日志",
                            )
                        }
                        IconButton(onClick = { controller?.scrollToBottom() }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_scroll_bottom),
                                contentDescription = "滚到底部",
                            )
                        }
                        IconButton(onClick = {
                            val content = logTextView?.text?.toString().orEmpty()
                            context.getSystemService(ClipboardManager::class.java)?.setPrimaryClip(
                                ClipData.newPlainText("${entry.name} 运行日志", content),
                            )
                            Toast.makeText(context, "已复制日志到剪贴板", Toast.LENGTH_SHORT).show()
                        }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_copy),
                                contentDescription = "复制日志",
                            )
                        }
                        IconButton(onClick = {
                            val shareIntent = Intent(Intent.ACTION_SEND).apply {
                                type = "text/plain"
                                putExtra(Intent.EXTRA_SUBJECT, "iLEmu 运行日志 - ${entry.name}")
                                putExtra(Intent.EXTRA_TEXT, logTextView?.text?.toString().orEmpty())
                            }
                            context.startActivity(Intent.createChooser(shareIntent, "分享运行日志"))
                        }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_share),
                                contentDescription = "分享日志",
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
    ) { innerPadding ->
        AndroidView(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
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
                    file = logFile,
                    maxBytesProvider = { AppSettings(ctx).logTailBytes },
                )
                viewer.loadInitial()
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
