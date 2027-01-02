// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.MediumTopAppBar
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.material3.TopAppBarState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun LibraryPage(
    cards: List<ContainerCardModel>,
    loaded: Boolean,
    sortOrder: Int,
    listState: LazyListState,
    topBarState: TopAppBarState,
    isScreenActive: Boolean,
    onScrollDirectionChanged: (scrollingDown: Boolean) -> Unit,
    onSortOrderChange: (Int) -> Unit,
    onPrimary: (Container) -> Unit,
    onLogs: (Container) -> Unit,
    onSettings: (Container) -> Unit,
    onDelete: (Container) -> Unit,
    onClearWarning: (Container, String) -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior(topBarState)
    val thresholdPx = with(LocalDensity.current) { 12.dp.toPx() }
    val fabScrollConnection = remember(thresholdPx, onScrollDirectionChanged) {
        object : NestedScrollConnection {
            private var accumulatedDy = 0f

            override fun onPreScroll(available: Offset, source: NestedScrollSource): Offset {
                val dy = available.y
                if (dy == 0f) return Offset.Zero
                if (accumulatedDy * dy < 0f) accumulatedDy = 0f
                accumulatedDy += dy
                if (accumulatedDy <= -thresholdPx) {
                    onScrollDirectionChanged(true)
                    accumulatedDy = 0f
                } else if (accumulatedDy >= thresholdPx) {
                    onScrollDirectionChanged(false)
                    accumulatedDy = 0f
                }
                return Offset.Zero
            }
        }
    }
    var sortMenuExpanded by remember { mutableStateOf(false) }

    val sortLabel = stringResource(
        when (sortOrder) {
            1 -> R.string.library_sort_name
            2 -> R.string.library_sort_os
            else -> R.string.library_sort_default
        },
    )
    val activeCount = cards.count { it.busy }
    val countText = if (activeCount > 0) {
        stringResource(R.string.library_container_count_with_active, cards.size, activeCount)
    } else {
        stringResource(R.string.library_container_count, cards.size)
    }

    Scaffold(
        modifier = Modifier
            .fillMaxSize()
            .nestedScroll(fabScrollConnection)
            .nestedScroll(scrollBehavior.nestedScrollConnection),
        contentWindowInsets = WindowInsets.statusBars,
        topBar = {
            MediumTopAppBar(
                title = { Text(text = stringResource(R.string.navigation_emulators)) },
                scrollBehavior = scrollBehavior,
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
                ),
            )
        },
    ) { innerPadding ->
        if (!loaded) return@Scaffold
        if (cards.isEmpty()) {
            Box(
                contentAlignment = Alignment.Center,
                modifier = Modifier
                    .fillMaxSize()
                    .padding(innerPadding)
                    .padding(horizontal = 24.dp),
            ) {
                Text(
                    text = stringResource(R.string.library_empty),
                    style = MaterialTheme.typography.bodyLarge,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        } else {
            LazyColumn(
                state = listState,
                contentPadding = PaddingValues(
                    start = 16.dp,
                    end = 16.dp,
                    top = 8.dp,
                    bottom = 24.dp,
                ),
                verticalArrangement = Arrangement.spacedBy(12.dp),
                modifier = Modifier
                    .fillMaxSize()
                    .padding(innerPadding),
            ) {
                item(key = "library_header", contentType = "library_header") {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(bottom = 2.dp),
                    ) {
                        Text(
                            text = countText,
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.weight(1f),
                        )
                        if (cards.size > 1) {
                            val sortContentDescription = stringResource(R.string.library_sort_content_description, sortLabel)
                            Box {
                                TextButton(
                                    onClick = { sortMenuExpanded = true },
                                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 0.dp),
                                    modifier = Modifier
                                        .height(40.dp)
                                        .semantics { contentDescription = sortContentDescription },
                                ) {
                                    Icon(
                                        painter = painterResource(R.drawable.ic_sort),
                                        contentDescription = null,
                                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                        modifier = Modifier.size(18.dp),
                                    )
                                    Spacer(modifier = Modifier.width(6.dp))
                                    Text(
                                        text = sortLabel,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    )
                                }
                                DropdownMenu(
                                    expanded = sortMenuExpanded,
                                    onDismissRequest = { sortMenuExpanded = false },
                                ) {
                                    val options = listOf(
                                        stringResource(R.string.library_sort_default),
                                        stringResource(R.string.library_sort_name),
                                        stringResource(R.string.library_sort_os),
                                    )
                                    options.forEachIndexed { index, title ->
                                        DropdownMenuItem(
                                            text = {
                                                Text(if (sortOrder == index) "✓ $title" else title)
                                            },
                                            onClick = {
                                                sortMenuExpanded = false
                                                if (sortOrder != index) onSortOrderChange(index)
                                            },
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
                items(
                    items = cards,
                    key = { it.container.id },
                    contentType = { "container" },
                ) { model ->
                    ContainerCardItem(
                        model = model,
                        isScreenActive = model.showingWarning && isScreenActive,
                        onPrimary = { onPrimary(model.container) },
                        onLogs = { onLogs(model.container) },
                        onSettings = { onSettings(model.container) },
                        onDelete = { onDelete(model.container) },
                        onClearWarning = { expected -> onClearWarning(model.container, expected) },
                    )
                }
            }
        }
    }
}
