package com.xxiao.ilemu.ui.compose

import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.MutableTransitionState
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.xxiao.ilemu.R
import com.xxiao.ilemu.firmware.DownloadedFirmware
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore.Companion.formatSize
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

@OptIn(ExperimentalMaterial3Api::class, ExperimentalFoundationApi::class)
@Composable
internal fun FirmwareManagerScreen(
    active: Boolean,
    onBack: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val store = remember(context) { DownloadedFirmwareStore(context.applicationContext) }

    var loaded by remember { mutableStateOf(false) }
    var directoryPath by remember { mutableStateOf("") }
    var items by remember { mutableStateOf<List<DownloadedFirmware>>(emptyList()) }
    var managing by rememberSaveable { mutableStateOf(false) }
    var selectedIds by rememberSaveable { mutableStateOf<List<String>>(emptyList()) }
    var deleting by remember { mutableStateOf(false) }
    var pendingDeleteTargets by remember { mutableStateOf<List<DownloadedFirmware>?>(null) }

    suspend fun reload() {
        val (dir, list) = withContext(Dispatchers.IO) {
            store.directory.path to store.list()
        }
        directoryPath = dir
        items = list
        loaded = true
        val availableIds = list.filterNot { it.busy }.map { it.id }.toSet()
        selectedIds = selectedIds.filter { it in availableIds }
        if (availableIds.isEmpty()) managing = false
    }

    LaunchedEffect(Unit) {
        reload()
    }

    val available = remember(items) { items.filterNot { it.busy } }
    val selectedSet = remember(selectedIds) { selectedIds.toSet() }
    val selectedItems = remember(items, selectedSet) { items.filter { it.id in selectedSet } }

    fun handleBack() {
        when {
            deleting -> Toast.makeText(context, "正在删除，请稍候", Toast.LENGTH_SHORT).show()
            managing -> {
                managing = false
                selectedIds = emptyList()
            }
            else -> onBack()
        }
    }

    BackHandler(enabled = active) { handleBack() }

    val summaryText = when {
        !loaded -> "正在读取…"
        items.isEmpty() -> "暂无已下载固件"
        else -> "共 ${items.size} 个固件（${formatSize(items.sumOf { it.sizeBytes })}）"
    }

    val bar = remember { MutableTransitionState(managing) }
    bar.targetState = managing
    DetailLayout(
        hasBottomBar = managing || bar.currentState,
        topBar = {
            TopAppBar(
                title = {
                    Text(if (managing) "已选 ${selectedIds.size} 项" else "固件管理")
                },
                navigationIcon = {
                    IconButton(onClick = ::handleBack) {
                        Icon(
                            painter = painterResource(if (managing) R.drawable.ic_close else R.drawable.ic_back),
                            contentDescription = if (managing) "退出管理" else "返回",
                        )
                    }
                },
                actions = {
                    if (!managing && available.isNotEmpty()) {
                        IconButton(
                            onClick = {
                                managing = true
                                selectedIds = emptyList()
                            },
                            enabled = !deleting,
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_checklist),
                                contentDescription = "批量选择",
                            )
                        }
                    } else if (managing && available.isNotEmpty()) {
                        TextButton(
                            onClick = {
                                selectedIds = if (selectedIds.size == available.size) {
                                    emptyList()
                                } else {
                                    available.map { it.id }
                                }
                            },
                            enabled = !deleting,
                        ) {
                            Text(if (selectedIds.size == available.size) "取消全选" else "全选")
                        }
                    }
                },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                ),
            )
        },
        bottomBar = {
            AnimatedVisibility(
                visibleState = bar,
                enter = slideInVertically { it },
                exit = slideOutVertically { it },
            ) {
                Surface(
                    color = MaterialTheme.colorScheme.surfaceContainerHigh,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier
                            .fillMaxWidth()
                            .navigationBarsPadding()
                            .padding(horizontal = SettingsHorizontalInset, vertical = 12.dp),
                    ) {
                        Text(
                            text = "已选 ${selectedItems.size} 项（${formatSize(selectedItems.sumOf { it.sizeBytes })}）",
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.weight(1f),
                        )
                        Spacer(modifier = Modifier.width(12.dp))
                        Button(
                            onClick = { pendingDeleteTargets = selectedItems },
                            enabled = selectedItems.isNotEmpty() && !deleting,
                            colors = ButtonDefaults.buttonColors(
                                containerColor = MaterialTheme.colorScheme.error,
                                contentColor = MaterialTheme.colorScheme.onError,
                            ),
                        ) {
                            Text("删除")
                        }
                    }
                }
            }
        },
    ) {
        LazyColumn(
            contentPadding = PaddingValues(bottom = 24.dp),
            modifier = Modifier.fillMaxSize(),
        ) {
            item(key = "firmware_header", contentType = "firmware_header") {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(
                            start = SettingsHorizontalInset,
                            end = SettingsHorizontalInset,
                            top = 12.dp,
                            bottom = 10.dp,
                        ),
                ) {
                    Text(
                        text = summaryText,
                        style = MaterialTheme.typography.titleSmall,
                        color = MaterialTheme.colorScheme.primary,
                    )
                    if (directoryPath.isNotEmpty()) {
                        Spacer(modifier = Modifier.height(4.dp))
                        Text(
                            text = "存放目录：$directoryPath",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }

            if (loaded && items.isEmpty()) {
                item(key = "firmware_empty", contentType = "firmware_empty") {
                    Text(
                        text = "暂无已下载固件",
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(horizontal = SettingsHorizontalInset, vertical = 16.dp),
                    )
                }
            } else {
                items(items = items, key = { it.id }, contentType = { "firmware" }) { item ->
                    val enabled = !item.busy && !deleting
                    val checked = item.id in selectedSet
                    val statusInfo = when {
                        item.partial && item.busy -> "下载中" to MaterialTheme.colorScheme.primary
                        item.busy -> "使用中" to MaterialTheme.colorScheme.primary
                        item.partial -> "未完成下载" to MaterialTheme.colorScheme.onSurfaceVariant
                        else -> null
                    }

                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(min = 64.dp)
                            .combinedClickable(
                                enabled = enabled,
                                onClick = {
                                    if (managing) {
                                        selectedIds = if (checked) {
                                            selectedIds - item.id
                                        } else {
                                            selectedIds + item.id
                                        }
                                    }
                                },
                                onLongClick = {
                                    if (!managing) {
                                        managing = true
                                        selectedIds = listOf(item.id)
                                    }
                                },
                            )
                            .padding(
                                start = SettingsHorizontalInset,
                                end = if (managing) 16.dp else 12.dp,
                                top = 14.dp,
                                bottom = 14.dp,
                            ),
                    ) {
                        Column(
                            modifier = Modifier
                                .weight(1f)
                                .padding(end = 12.dp),
                        ) {
                            Text(
                                text = item.filename,
                                style = MaterialTheme.typography.bodyLarge,
                                color = MaterialTheme.colorScheme.onSurface,
                                maxLines = 2,
                                overflow = TextOverflow.MiddleEllipsis,
                            )
                            Spacer(modifier = Modifier.height(2.dp))
                            Text(
                                text = formatSize(item.sizeBytes),
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            if (statusInfo != null) {
                                Spacer(modifier = Modifier.height(2.dp))
                                Text(
                                    text = statusInfo.first,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = statusInfo.second,
                                )
                            }
                        }

                        if (managing) {
                            Checkbox(
                                checked = checked,
                                onCheckedChange = null,
                                enabled = enabled,
                            )
                        } else {
                            IconButton(
                                onClick = { pendingDeleteTargets = listOf(item) },
                                enabled = enabled,
                                modifier = Modifier.alpha(if (enabled) 1f else 0.3f),
                            ) {
                                Icon(
                                    painter = painterResource(R.drawable.ic_delete),
                                    contentDescription = "删除 ${item.filename}",
                                    tint = MaterialTheme.colorScheme.error,
                                )
                            }
                        }
                    }
                }
            }
        }
    }

    pendingDeleteTargets?.let { targets ->
        val size = formatSize(targets.sumOf { it.sizeBytes })
        val single = targets.singleOrNull()
        ConfirmDialog(
            title = if (single != null) "删除固件？" else "删除 ${targets.size} 个固件？",
            message = if (single != null) {
                "将删除 ${single.filename}，释放 $size。"
            } else {
                "将删除所选 ${targets.size} 个固件文件，共释放 $size。"
            },
            confirmText = "删除",
            isDestructive = true,
            onConfirm = {
                if (deleting) return@ConfirmDialog
                deleting = true
                scope.launch {
                    val (removed, bytes, error) = withContext(Dispatchers.IO) {
                        var count = 0
                        var freed = 0L
                        var firstError: String? = null
                        for (item in targets) {
                            try {
                                store.delete(item)
                                count++
                                freed += item.sizeBytes
                            } catch (failure: Exception) {
                                if (firstError == null) firstError = failure.message ?: "无法删除固件文件"
                            }
                        }
                        Triple(count, freed, firstError)
                    }
                    deleting = false
                    managing = false
                    selectedIds = emptyList()
                    Toast.makeText(
                        context,
                        if (error == null) "已删除 $removed 个固件，释放 ${formatSize(bytes)}"
                        else "已删除 $removed 个，${targets.size - removed} 个失败：$error",
                        Toast.LENGTH_SHORT,
                    ).show()
                    reload()
                }
            },
            onDismiss = { pendingDeleteTargets = null },
        )
    }
}
