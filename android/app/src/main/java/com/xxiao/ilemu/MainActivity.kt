package com.xxiao.ilemu

import android.content.Intent
import android.content.res.ColorStateList
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.OnBackPressedCallback
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.widget.PopupMenu
import com.google.android.material.button.MaterialButton
import com.google.android.material.snackbar.Snackbar
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerTasks
import com.xxiao.ilemu.ui.AppSettingsContent
import com.xxiao.ilemu.ui.ContainerList
import com.xxiao.ilemu.ui.MainNavigation
import com.xxiao.ilemu.ui.ScreenUi
import org.json.JSONArray

/** Read-only container summaries with prominent launch action and quick controls. */
class MainActivity : AppCompatActivity() {
    private lateinit var repository: ContainerRepository
    private lateinit var launcher: SessionLauncher
    private lateinit var actions: ContainerActions
    private lateinit var cards: ContainerList
    private lateinit var headerRow: LinearLayout
    private lateinit var count: TextView
    private lateinit var sortButton: MaterialButton
    private lateinit var ui: ScreenUi
    private lateinit var navigation: MainNavigation
    private lateinit var settings: AppSettings
    private var resumed = false
    private var settingsContent: AppSettingsContent? = null
    private var lastError: String? = null
    private val handler = Handler(Looper.getMainLooper())
    private val refresh = object : Runnable {
        override fun run() {
            val active = render()
            handler.postDelayed(this, if (active) 400L else 1000L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        settings = AppSettings(this)
        settings.applyAppearance()
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        launcher = SessionLauncher(this).also { it.restore(savedInstanceState) }
        repository = ContainerRepository(this)
        actions = ContainerActions(this, launcher)
        ui = ScreenUi(this)
        navigation = MainNavigation(this) { startActivity(Intent(this, ContainerActivity::class.java)) }
        val body = navigation.libraryContent
        count = ui.text("", ScreenUi.Type.BODY, true)
        sortButton = ui.textButton("").apply {
            setIconResource(R.drawable.ic_sort)
            iconSize = ui.dp(18)
            iconPadding = ui.dp(6)
            iconTint = ColorStateList.valueOf(ui.muted)
            setTextColor(ui.muted)
            minHeight = ui.dp(40)
            minimumHeight = ui.dp(40)
            insetTop = 0
            insetBottom = 0
            setPaddingRelative(ui.dp(10), 0, ui.dp(10), 0)
            visibility = View.GONE
            setOnClickListener { showSortMenu() }
        }
        headerRow = ui.row().apply {
            visibility = View.GONE
            addView(count, LinearLayout.LayoutParams(0, -2, 1f))
            addView(sortButton, LinearLayout.LayoutParams(-2, -2))
        }
        body.addView(headerRow, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = ui.dp(8) })
        updateSortLabel()
        cards = ContainerList(ui, body, actions, repository)
        navigation.libraryList.adapter = cards
        runCatching { repository.migrateLegacy() }.onFailure { showNotice("已有固件识别失败：${it.message}") }
        // Populate containers eagerly so the library page is ready to restore scroll state
        // and slide smoothly even when recreated on the settings tab.
        render()
        settingsContent = AppSettingsContent(this, navigation.settingsContent)
        val backToLibrary = object : OnBackPressedCallback(false) {
            override fun handleOnBackPressed() { navigation.select(R.id.navigation_emulators) }
        }
        onBackPressedDispatcher.addCallback(this, backToLibrary)
        navigation.onTabSelected = {
            backToLibrary.isEnabled = !navigation.isLibraryVisible
            if (!navigation.isLibraryVisible) {
                handler.removeCallbacks(refresh)
                cards.resetWarningTimers()
            }
        }
        navigation.onTabSettled = {
            if (navigation.isLibraryVisible) {
                if (resumed) startRefresh()
            } else {
                settingsContent?.refresh()
            }
        }
        navigation.restoreState(savedInstanceState)
        backToLibrary.isEnabled = !navigation.isLibraryVisible
        if (savedInstanceState == null) handleDebugCommand(intent)
    }

    private fun updateSortLabel() {
        val label = when (settings.containerSortOrder) {
            1 -> "按名称"
            2 -> "按系统"
            else -> "默认排序"
        }
        sortButton.text = label
        sortButton.contentDescription = "容器排序：$label"
    }

    private fun showSortMenu() {
        val popup = PopupMenu(this, sortButton, Gravity.END)
        val options = listOf("默认排序", "按名称", "按系统版本")
        options.forEachIndexed { index, title ->
            popup.menu.add(0, index, index, if (settings.containerSortOrder == index) "✓ $title" else title)
        }
        popup.setOnMenuItemClickListener { item ->
            if (settings.containerSortOrder != item.itemId) {
                settings.containerSortOrder = item.itemId
                updateSortLabel()
                render()
            }
            true
        }
        popup.show()
    }

    private fun sortEntries(entries: List<Container>): List<Container> = when (settings.containerSortOrder) {
        1 -> entries.sortedBy { it.name.lowercase() }
        2 -> entries.sortedWith(compareByDescending<Container> { versionKey(it.version) }.thenBy { it.name.lowercase() })
        else -> entries
    }

    private fun versionKey(version: String): Long {
        val parts = version.split('.').mapNotNull { it.toLongOrNull() }
        var key = 0L
        for (i in 0 until 3) key = key * 1000L + (parts.getOrNull(i) ?: 0L).coerceIn(0L, 999L)
        return key
    }

    private fun showNotice(text: String?) {
        if (text.isNullOrBlank()) return
        if (text == lastError) return
        lastError = text
        navigation.libraryScaffold.post {
            if (!isDestroyed) Snackbar.make(navigation.libraryScaffold, text, Snackbar.LENGTH_LONG).show()
        }
    }

    private fun startRefresh() {
        handler.removeCallbacks(refresh)
        // Populate the list before the first frame, then poll only while visible.
        refresh.run()
    }

    private fun render(): Boolean {
        var active = false
        runCatching {
            val entries = sortEntries(repository.list())
            cards.update(entries)
            lastError = null
            val activeCount = entries.count { ContainerTasks.isBusy(it.id) }
            active = activeCount > 0
            val total = buildString {
                append("${entries.size} 个容器")
                if (activeCount > 0) append("（$activeCount 个进行中）")
            }
            if (count.text.toString() != total) count.text = total
            headerRow.visibility = if (entries.isEmpty()) View.GONE else View.VISIBLE
            sortButton.visibility = if (entries.size > 1) View.VISIBLE else View.GONE
            if (!navigation.libraryList.canScrollVertically(1) && !navigation.libraryList.canScrollVertically(-1))
                navigation.ensureFabVisible()
        }.onFailure { showNotice(it.message) }
        return active
    }

    override fun onNewIntent(intent: Intent) { super.onNewIntent(intent); setIntent(intent); handleDebugCommand(intent) }
    private fun handleDebugCommand(intent: Intent) {
        if (BuildConfig.DEBUG) intent.getStringExtra("arguments")?.let { encoded ->
            runCatching {
                require(encoded.length <= 65536)
                val args = JSONArray(encoded); require(args.length() in 1..128)
                launcher.launch(Array(args.length()) { args.getString(it) })
            }.onFailure { showNotice(it.message) }
        }
    }

    override fun onResume() {
        super.onResume()
        resumed = true
        if (navigation.isLibraryVisible) startRefresh() else settingsContent?.refresh()
    }

    override fun onDestroy() {
        settingsContent?.destroy()
        super.onDestroy()
    }

    override fun onPause() {
        resumed = false
        cards.resetWarningTimers()
        handler.removeCallbacks(refresh)
        super.onPause()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        navigation.saveState(outState)
        launcher.save(outState)
        super.onSaveInstanceState(outState)
    }
}
