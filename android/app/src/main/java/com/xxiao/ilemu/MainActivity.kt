package com.xxiao.ilemu

import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.OnBackPressedCallback
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.ui.AppSettingsContent
import com.xxiao.ilemu.ui.MainNavigation
import com.xxiao.ilemu.ui.ScreenUi
import com.xxiao.ilemu.ui.ContainerList
import org.json.JSONArray

/** Read-only container summaries with independent icon actions. */
class MainActivity : AppCompatActivity() {
    private lateinit var repository: ContainerRepository
    private lateinit var launcher: SessionLauncher
    private lateinit var actions: ContainerActions
    private lateinit var cards: ContainerList
    private lateinit var message: TextView
    private lateinit var count: TextView
    private lateinit var ui: ScreenUi
    private lateinit var navigation: MainNavigation
    private var resumed = false
    private var settingsLoaded = false
    private val handler = Handler(Looper.getMainLooper())
    private val refresh = object : Runnable {
        override fun run() { render(); handler.postDelayed(this, 1000) }
    }
    override fun onCreate(savedInstanceState: Bundle?) {
        AppSettings(this).applyAppearance()
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        launcher = SessionLauncher(this).also { it.restore(savedInstanceState) }
        repository = ContainerRepository(this)
        actions = ContainerActions(this, launcher)
        ui = ScreenUi(this)
        navigation = MainNavigation(this) { startActivity(Intent(this, ContainerActivity::class.java)) }
        val body = navigation.libraryContent
        count = ui.text("", ScreenUi.Type.BODY, true)
        body.addView(count, LinearLayout.LayoutParams(-1, -2).apply { topMargin = ui.dp(16); bottomMargin = ui.dp(12) })
        message = ui.notice(body)
        cards = ContainerList(ui, body, actions, repository)
        navigation.libraryList.adapter = cards
        runCatching { repository.migrateLegacy() }.onFailure { message.text = "已有固件识别失败：${it.message}" }
        val backToLibrary = object : OnBackPressedCallback(false) {
            override fun handleOnBackPressed() { navigation.select(R.id.navigation_emulators) }
        }
        fun loadSettings() {
            if (settingsLoaded) return
            AppSettingsContent(this, navigation.settingsContent) {
                DiagnosticsDialog.show(this) { launcher.launch(SessionSettings.smokeArguments(this)) }
            }
            settingsLoaded = true
        }
        onBackPressedDispatcher.addCallback(this, backToLibrary)
        navigation.onTabChanged = {
            if (!navigation.isLibraryVisible) loadSettings()
            backToLibrary.isEnabled = !navigation.isLibraryVisible
            handler.removeCallbacks(refresh)
            if (resumed && navigation.isLibraryVisible) handler.post(refresh)
        }
        navigation.select(savedInstanceState?.getInt("mainTab") ?: R.id.navigation_emulators)
        if (!navigation.isLibraryVisible) loadSettings()
        if (savedInstanceState == null) handleDebugCommand(intent)
    }
    private fun render() {
        runCatching {
            val entries = repository.list()
            val total = "${entries.size} 个容器"
            if (count.text.toString() != total) count.text = total
            cards.update(entries)
        }.onFailure { message.text = it.message }
    }
    override fun onNewIntent(intent: Intent) { super.onNewIntent(intent); setIntent(intent); handleDebugCommand(intent) }
    private fun handleDebugCommand(intent: Intent) {
        if (BuildConfig.DEBUG) intent.getStringExtra("arguments")?.let { encoded ->
            runCatching {
                require(encoded.length <= 65536)
                val args = JSONArray(encoded); require(args.length() in 1..128)
                launcher.launch(Array(args.length()) { args.getString(it) })
            }.onFailure { message.text = it.message }
        }
    }
    override fun onResume() { super.onResume(); resumed = true; if (navigation.isLibraryVisible) handler.post(refresh) }
    override fun onPause() { resumed = false; handler.removeCallbacks(refresh); super.onPause() }
    override fun onSaveInstanceState(outState: Bundle) { outState.putInt("mainTab", navigation.selectedTab); launcher.save(outState); super.onSaveInstanceState(outState) }
}
