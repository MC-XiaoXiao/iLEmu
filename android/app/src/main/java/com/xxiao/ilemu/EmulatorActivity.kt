// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.Manifest
import android.annotation.SuppressLint
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.content.res.Configuration
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.hardware.display.DisplayManager
import android.net.ConnectivityManager
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.Display
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.KeyEvent
import android.view.MenuItem
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.Toast
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import androidx.appcompat.app.AlertDialog
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import com.google.android.material.appbar.MaterialToolbar
import com.google.android.material.bottomsheet.BottomSheetDialog
import com.google.android.material.button.MaterialButton
import com.google.android.material.color.MaterialColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.xxiao.ilemu.containers.ContainerTasks
import com.xxiao.ilemu.ui.DeviceChassis
import com.xxiao.ilemu.ui.PhoneFrame
import com.xxiao.ilemu.ui.ScreenUi
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import org.libsdl.app.SDLActivity
import org.libsdl.app.SDLSurface
import java.io.File
import java.net.Inet4Address

/** SDL remains the display/input host; Android chrome only sends public control commands. */
class EmulatorActivity : SDLActivity() {
    private companion object {
        const val PICK_IPA = 101
    }

    private var hostCamera: HostCamera? = null
    private var hostSensors: HostSensors? = null
    private var hostBattery: HostBattery? = null
    private var frame: PhoneFrame? = null
    private var chassis: DeviceChassis? = null
    private var screenshots: SessionScreenshots? = null
    private val controls by lazy { SessionControls(::sendCommand) }
    private var stopDialog: AlertDialog? = null
    private var logDialog: AlertDialog? = null
    private var sheetDialog: BottomSheetDialog? = null
    private var installDialog: AlertDialog? = null
    private var pickingIpa = false
    private val installScope = CoroutineScope(Dispatchers.Main.immediate)
    private var modeMenuItem: MenuItem? = null
    private var borderlessBar: LinearLayout? = null
    private var borderlessRingerBtn: MaterialButton? = null
    private val borderlessKeyReleasers = mutableListOf<() -> Unit>()
    private val heldVolumeKeys = mutableSetOf<String>()
    private var edgeToEdgeConfigured = false
    private val containerId get() = intent.getStringExtra("containerId")
    private val booting get() = intent.getStringArrayExtra("arguments")?.firstOrNull() == "boot"
    private val density get() = resources.displayMetrics.density
    private val stageColor = 0xff12151a.toInt()
    private val barColor = 0xff1a1e25.toInt()
    private val chromeTitleColor = 0xffeef0f8.toInt()
    private val chromeMutedColor = 0xffb8c0cf.toInt()

    override fun getLibraries(): Array<String> = arrayOf("SDL2", "ilemu")
    override fun createSDLSurface(context: Context): SDLSurface =
        TimedTouchSurface(context, intent.getStringExtra("device"))

    override fun getArguments(): Array<String> {
        val arguments = intent.getStringArrayExtra("arguments") ?: arrayOf("help")
        if (SessionExecutor.fromArguments(arguments) == SessionExecutor.NATIVE_A32) {
            nativeSetenv("ILEMU_NATIVE_A32_RUNNER", SessionExecutor.nativeRunner(this).path)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S_V2) {
                // Android checks Settings.Global before the developer-option
                // property. An empty value lets the native side check the latter.
                val monitor = try {
                    Settings.Global.getString(contentResolver, "settings_enable_monitor_phantom_procs")
                } catch (_: SecurityException) {
                    "true"
                }
                nativeSetenv("ILEMU_ANDROID_MONITOR_PHANTOM_PROCS", monitor.orEmpty())
            }
        }
        val delimiter = if (arguments.firstOrNull() == "boot") arguments.indexOf("--") else -1
        val hostEnd = if (delimiter >= 0) delimiter else arguments.size
        if (arguments.firstOrNull() == "boot") {
            val network = arguments.indexOf("--network")
            val resolver = if (network >= 0 && network + 1 < hostEnd && arguments[network + 1] == "host") {
                val connectivity = getSystemService(ConnectivityManager::class.java)
                connectivity?.activeNetwork?.let { connectivity.getLinkProperties(it) }
                    ?.dnsServers?.firstOrNull { it is Inet4Address }?.hostAddress
            } else null
            nativeSetenv("ILEMU_ANDROID_DNS_IPV4", resolver.orEmpty())
        }
        val log = SessionLogs.file(this, containerId).also { it.parentFile?.mkdirs() }
        // SDLMain obtains the arguments immediately before entering nativeRunMain.
        NativeBridge.executionChanged(containerId, running = true)
        val options = arguments.take(hostEnd).toMutableList()
        if (arguments.firstOrNull() == "boot") {
            // Apply the same policy to container launches and debug intents.
            options.removeAll { it == "--microphone" }
            if (AppSettings(this).useHostMicrophone &&
                checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED)
                options.add("--microphone")
        }
        return options.toTypedArray() + arrayOf("--output", log.path) + arguments.drop(hostEnd).toTypedArray()
    }

    override fun attachBaseContext(newBase: Context) {
        val nightMode = when (AppSettings(newBase).appearance) {
            1 -> Configuration.UI_MODE_NIGHT_NO
            2 -> Configuration.UI_MODE_NIGHT_YES
            else -> null
        }
        val themed = nightMode?.let {
            val configuration = Configuration(newBase.resources.configuration)
            configuration.uiMode = (configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK.inv()) or it
            newBase.createConfigurationContext(configuration)
        } ?: newBase
        super.attachBaseContext(themed)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (mBrokenLibraries) return
        edgeToEdgeConfigured = true
        applyEdgeToEdge()
        val settings = AppSettings(this)
        if (booting && settings.syncHostBattery) hostBattery = HostBattery(this).also { it.start() }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU)
            onBackInvokedDispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT, backCallback)
        val keepAwake = settings.keepAwake
        // SDL disables the screensaver during video initialization by default.
        // Apply the host preference through its public hint before SDL_main starts.
        nativeSetenv("SDL_VIDEO_ALLOW_SCREENSAVER", if (keepAwake) "0" else "1")
        if (keepAwake) window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val device = intent.getStringExtra("device")
        val aspect = intent.getFloatExtra("aspect", 2f / 3f)
        val deviceChassis = DeviceChassis.forDevice(device).also { chassis = it }

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(stageColor)
        }
        screenshots = SessionScreenshots(this, ::sendCommand)
        val toolbar = MaterialToolbar(this).apply {
            title = intent.getStringExtra("title") ?: getString(R.string.app_name)
            subtitle = intent.getStringExtra("subtitle")?.takeIf { it.isNotEmpty() }
            setTitleTextColor(chromeTitleColor)
            setSubtitleTextColor(chromeMutedColor)
            setNavigationIcon(R.drawable.ic_close)
            setNavigationIconTint(chromeMutedColor)
            navigationContentDescription = getString(R.string.emulator_close)
            setNavigationOnClickListener { confirmStop() }

            fun addAction(icon: Int, label: String, action: () -> Unit): MenuItem =
                menu.add(label).apply {
                    this.icon = ContextCompat.getDrawable(this@EmulatorActivity, icon)?.mutate()?.apply {
                        setTint(chromeMutedColor)
                    }
                    contentDescription = label
                    tooltipText = label
                    setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
                    setOnMenuItemClickListener { action(); true }
                }

            modeMenuItem = addAction(
                if (settings.emulatorBorderless) R.drawable.ic_fullscreen_exit else R.drawable.ic_fullscreen,
                getString(if (settings.emulatorBorderless) R.string.emulator_mode_classic else R.string.emulator_mode_borderless),
                ::toggleDisplayMode
            )
            addAction(R.drawable.ic_camera, getString(R.string.emulator_screenshot)) {
                screenshots?.capture { result ->
                    if (!isFinishing && !isDestroyed) Toast.makeText(
                        this@EmulatorActivity,
                        result.getOrElse { getString(R.string.emulator_screenshot_failed, it.message) },
                        Toast.LENGTH_LONG
                    ).show()
                }
            }
            addAction(R.drawable.ic_more, getString(R.string.emulator_more_actions), ::showMenu)
        }
        root.addView(toolbar, LinearLayout.LayoutParams(-1, resources.getDimensionPixelSize(com.google.android.material.R.dimen.m3_appbar_size_compact)))

        (mSurface.parent as ViewGroup).removeView(mSurface)
        val phoneFrame = PhoneFrame(this, mSurface, aspect, controls, deviceChassis,
            edgeGestures = intent.getBooleanExtra("edgeGestures", false)).apply {
            borderless = settings.emulatorBorderless
        }
        frame = phoneFrame
        val frameRingerListener = controls.onRingerChanged
        controls.onRingerChanged = { silent ->
            frameRingerListener?.invoke(silent)
            updateRingerButtons(silent)
        }
        root.addView(phoneFrame, LinearLayout.LayoutParams(-1, 0, 1f))

        val quickBar = buildBorderlessBar(deviceChassis).also {
            it.visibility = if (settings.emulatorBorderless) View.VISIBLE else View.GONE
            borderlessBar = it
        }
        root.addView(quickBar, LinearLayout.LayoutParams(-1, -2))
        updateRingerButtons(controls.ringerSilent)

        // Keep SDL's root and surface references intact for its IME/lifecycle callbacks.
        mLayout.addView(root, android.widget.RelativeLayout.LayoutParams(-1, -1))
        ViewCompat.setOnApplyWindowInsetsListener(root) { view, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            insets
        }
        root.requestApplyInsets()
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun bindHoldKey(button: MaterialButton, key: String, registry: MutableList<() -> Unit>) {
        var down = false
        val release = {
            if (down) {
                down = false
                controls.command("button $key up")
            }
            button.isPressed = false
        }
        registry.add(release)
        // Accessibility and keyboard activation inject a complete firmware press.
        button.setOnClickListener {
            if (AppSettings(this).haptics)
                button.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
            sendKeyPress(key)
        }
        button.setOnTouchListener { view, event ->
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    if (!view.isEnabled) return@setOnTouchListener false
                    if (!controls.command("button $key down")) {
                        Toast.makeText(this, R.string.emulator_not_ready, Toast.LENGTH_SHORT).show()
                        return@setOnTouchListener true
                    }
                    down = true
                    view.drawableHotspotChanged(event.x, event.y)
                    view.isPressed = true
                    if (AppSettings(this).haptics)
                        view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                    view.parent?.requestDisallowInterceptTouchEvent(true)
                    true
                }
                MotionEvent.ACTION_MOVE -> {
                    if (down) {
                        view.drawableHotspotChanged(event.x, event.y)
                        if (event.x < 0 || event.y < 0 || event.x > view.width || event.y > view.height) {
                            release()
                        }
                    }
                    true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    release()
                    true
                }
                else -> true
            }
        }
        button.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) = Unit
            override fun onViewDetachedFromWindow(v: View) = release()
        })
    }

    private fun buildBorderlessBar(deviceChassis: DeviceChassis): LinearLayout {
        borderlessKeyReleasers.clear()
        val bar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            isMotionEventSplittingEnabled = true
            setBackgroundColor(barColor)
            setPadding(dp(8), dp(4), dp(8), dp(4))
        }
        fun createBarButton(icon: Int, label: String, prominent: Boolean = false): MaterialButton =
            MaterialButton(this, null, R.attr.ilemuIconButtonStyle).apply {
                setIconResource(icon)
                iconTint = ColorStateList.valueOf(chromeTitleColor)
                iconSize = dp(if (prominent) 24 else 22)
                iconGravity = MaterialButton.ICON_GRAVITY_TEXT_START
                iconPadding = 0
                gravity = Gravity.CENTER
                setPadding(0, 0, 0, 0)
                rippleColor = ColorStateList.valueOf(0x33eef0f8.toInt())
                contentDescription = label
                if (prominent) {
                    backgroundTintList = ColorStateList.valueOf(0xff272d38.toInt())
                    cornerRadius = dp(20)
                    insetTop = dp(4)
                    insetBottom = dp(4)
                } else {
                    insetTop = 0
                    insetBottom = 0
                }
            }

        val leftViews = mutableListOf<View>()
        if (deviceChassis.volumeDown != null) {
            leftViews += createBarButton(R.drawable.ic_volume_down, getString(R.string.hardware_key_volume_down)).also {
                bindHoldKey(it, "volume-down", borderlessKeyReleasers)
            }
        }
        if (deviceChassis.volumeUp != null) {
            leftViews += createBarButton(R.drawable.ic_volume_up, getString(R.string.hardware_key_volume_up)).also {
                bindHoldKey(it, "volume-up", borderlessKeyReleasers)
            }
        }

        val homeBtn = createBarButton(R.drawable.ic_home, getString(R.string.hardware_key_home), prominent = true).also {
            bindHoldKey(it, "home", borderlessKeyReleasers)
        }

        val rightViews = mutableListOf<View>()
        if (deviceChassis.ringer != null) {
            val ringerLabel = getString(R.string.hardware_key_ringer_switch)
            borderlessRingerBtn = createBarButton(R.drawable.ic_ring, ringerLabel).apply {
                tooltipText = ringerLabel
                setOnClickListener {
                    if (AppSettings(this@EmulatorActivity).haptics)
                        performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                    if (!controls.toggleRinger()) Toast.makeText(this@EmulatorActivity, R.string.emulator_not_ready, Toast.LENGTH_SHORT).show()
                }
            }.also { rightViews += it }
        }
        rightViews += createBarButton(R.drawable.ic_lock, getString(R.string.hardware_key_power)).also {
            bindHoldKey(it, "lock", borderlessKeyReleasers)
        }

        val sideSlots = maxOf(leftViews.size, rightViews.size)
        fun addSpacer() = bar.addView(View(this), LinearLayout.LayoutParams(0, dp(48), 1f))
        fun addSlot(view: View, horizontalMargin: Int = 0) {
            bar.addView(view, LinearLayout.LayoutParams(0, dp(48), 1f).apply {
                marginStart = horizontalMargin
                marginEnd = horizontalMargin
            })
        }

        repeat(sideSlots - leftViews.size) { addSpacer() }
        leftViews.forEach { addSlot(it) }
        addSlot(homeBtn, horizontalMargin = dp(4))
        repeat(sideSlots - rightViews.size) { addSpacer() }
        rightViews.forEach { addSlot(it) }
        return bar
    }

    private fun updateRingerButtons(silent: Boolean) {
        val icon = if (silent) R.drawable.ic_mute else R.drawable.ic_ring
        val label = getString(if (silent) R.string.audio_mute else R.string.audio_ring)
        val tint = ContextCompat.getColor(this, if (silent) R.color.ringer_silent else R.color.ringer_ring)
        borderlessRingerBtn?.apply {
            setIconResource(icon)
            iconTint = ColorStateList.valueOf(tint)
            contentDescription = getString(R.string.hardware_key_ringer_switch_state, label)
            tooltipText = label
        }
    }

    private fun sendKeyPress(key: String) {
        if (!controls.command(key)) {
            Toast.makeText(this, R.string.emulator_not_ready, Toast.LENGTH_SHORT).show()
        }
    }

    private fun toggleDisplayMode() {
        releaseAllControls()
        val settings = AppSettings(this)
        val next = !settings.emulatorBorderless
        settings.emulatorBorderless = next
        frame?.borderless = next
        borderlessBar?.visibility = if (next) View.VISIBLE else View.GONE
        modeMenuItem?.apply {
            val iconRes = if (next) R.drawable.ic_fullscreen_exit else R.drawable.ic_fullscreen
            val label = getString(if (next) R.string.emulator_mode_classic else R.string.emulator_mode_borderless)
            icon = ContextCompat.getDrawable(this@EmulatorActivity, iconRes)?.mutate()?.apply {
                setTint(chromeMutedColor)
            }
            contentDescription = label
            tooltipText = label
        }
    }

    private fun dp(value: Int) = (value * density).toInt()
    private fun sendCommand(command: String): Boolean = NativeBridge.command(File(filesDir, "control.fifo").path, command, command == "quit")

    private fun showMenu() {
        if (sheetDialog?.isShowing == true) return
        val ui = ScreenUi(this)
        val sheet = BottomSheetDialog(this)
        val container = ui.column().apply {
            setPadding(0, dp(10), 0, dp(16))
        }
        val handle = View(this).apply {
            background = GradientDrawable().apply {
                setColor(MaterialColors.getColor(this@EmulatorActivity, com.google.android.material.R.attr.colorOutlineVariant, ui.muted))
                cornerRadius = dp(2).toFloat()
            }
        }
        container.addView(handle, LinearLayout.LayoutParams(dp(36), dp(4)).apply {
            gravity = Gravity.CENTER_HORIZONTAL
            bottomMargin = dp(8)
        })

        if (booting) ui.settingsRow(container, getString(R.string.emulator_install_ipa)).root.setOnClickListener {
            sheet.dismiss()
            pickIpa()
        }
        ui.settingsRow(container, getString(R.string.emulator_view_logs)).root.setOnClickListener {
            sheet.dismiss()
            showLog()
        }

        val stopRow = ui.settingsRow(container, getString(R.string.emulator_close))
        val errorColor = MaterialColors.getColor(this, androidx.appcompat.R.attr.colorError, 0xffba1a1a.toInt())
        stopRow.settingTitle.setTextColor(errorColor)
        stopRow.root.setOnClickListener {
            sheet.dismiss()
            confirmStop()
        }

        sheet.setContentView(container)
        sheet.setOnDismissListener { sheetDialog = null }
        sheetDialog = sheet
        sheet.show()
    }

    @Suppress("DEPRECATION") // SDLActivity extends the platform Activity.
    private fun pickIpa() {
        if (pickingIpa || installDialog != null) return
        if (!NativeBridge.isRunning()) {
            Toast.makeText(this, R.string.emulator_not_ready, Toast.LENGTH_SHORT).show()
            return
        }
        val picker = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            // Providers disagree on the MIME type of .ipa (ZIP, octet-stream or unknown).
            type = "*/*"
        }
        pickingIpa = true
        try {
            startActivityForResult(picker, PICK_IPA)
        } catch (_: ActivityNotFoundException) {
            pickingIpa = false
            Toast.makeText(this, R.string.ipa_picker_unavailable, Toast.LENGTH_LONG).show()
        }
    }

    @Deprecated("SDLActivity uses the platform activity result API")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != PICK_IPA || !pickingIpa) return
        pickingIpa = false
        val uri = data?.data ?: return
        if (resultCode != RESULT_OK || isFinishing || isDestroyed || !NativeBridge.isRunning()) return
        val progress = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            isIndeterminate = true
            setPadding(dp(24), dp(12), dp(24), dp(16))
        }
        val dialog = MaterialAlertDialogBuilder(this)
            .setTitle(R.string.ipa_installing)
            .setView(progress)
            .setCancelable(false)
            .setNegativeButton(android.R.string.cancel, null)
            .show()
        installDialog = dialog
        val job = installScope.launch {
            try {
                val message = IpaInstaller.install(applicationContext, uri) {
                    // Only extraction is cancellable. Publishing must finish or roll back.
                    dialog.getButton(AlertDialog.BUTTON_NEGATIVE).isEnabled = false
                    dialog.setTitle(R.string.ipa_registering)
                }
                Toast.makeText(this@EmulatorActivity, message, Toast.LENGTH_LONG).show()
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (error: Exception) {
                Toast.makeText(this@EmulatorActivity,
                    getString(R.string.ipa_install_failed, error.message), Toast.LENGTH_LONG).show()
            } finally {
                dialog.dismiss()
                installDialog = null
            }
        }
        dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setOnClickListener { job.cancel() }
    }

    private fun showLog() {
        if (logDialog?.isShowing == true) return
        val ui = ScreenUi(this)
        val app = applicationContext
        val id = containerId
        val log = ui.text("", ScreenUi.Type.CAPTION).apply {
            typeface = Typeface.MONOSPACE
            setTextIsSelectable(true)
            setLineSpacing(0f, 1.2f)
            setPadding(dp(20), dp(12), dp(20), dp(12))
        }
        val scroll = LogScrollView(this).apply {
            minimumHeight = dp(180)
            isVerticalScrollBarEnabled = true
            addView(log, FrameLayout.LayoutParams(-1, -2))
        }

        val controller = LogViewerController(
            scroll = scroll,
            log = log,
            file = { SessionLogs.file(app, id) },
            maxBytesProvider = { AppSettings(app).logTailBytes }
        )
        controller.setAutoRefresh(true)

        val dialog = MaterialAlertDialogBuilder(this)
            .setTitle(R.string.logs_title)
            .setView(scroll)
            .setPositiveButton(R.string.action_close, null)
            .setNegativeButton(R.string.logs_scroll_to_bottom, null)
            .setNeutralButton(R.string.action_refresh, null)
            .create()
        dialog.setOnShowListener {
            controller.start(refreshNow = false)
            dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener {
                controller.refresh(force = true, scrollToBottom = false)
            }
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setOnClickListener {
                controller.scrollToBottom()
            }
        }
        dialog.setOnDismissListener {
            controller.close()
            if (logDialog === dialog) logDialog = null
        }
        logDialog = dialog
        dialog.show()
    }

    private fun releaseHeldVolumeKeys() {
        heldVolumeKeys.toList().forEach { key ->
            sendCommand("button $key up")
        }
        heldVolumeKeys.clear()
    }

    private fun releaseAllControls() {
        frame?.releaseButtons()
        borderlessKeyReleasers.forEach { it() }
        releaseHeldVolumeKeys()
    }

    private fun confirmStop() {
        if (stopDialog?.isShowing == true) return
        releaseAllControls()
        stopDialog = MaterialAlertDialogBuilder(this)
            .setTitle(R.string.emulator_stop_dialog_title)
            .setMessage(R.string.emulator_stop_dialog_message)
            .setNegativeButton(R.string.emulator_continue_running, null)
            .setPositiveButton(R.string.action_close) { _, _ -> sendCommand("quit") }
            .show().also { dialog ->
                dialog.getButton(AlertDialog.BUTTON_POSITIVE)?.setTextColor(
                    MaterialColors.getColor(this, androidx.appcompat.R.attr.colorError, 0xffba1a1a.toInt())
                )
            }
    }

    private var panelManager: DisplayManager? = null
    private var observedMode: Int? = null
    private val panelListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) = updatePanel()
        override fun onDisplayRemoved(displayId: Int) = updatePanel()
        override fun onDisplayChanged(displayId: Int) = updatePanel()
    }

    private fun updatePanel() {
        val manager = panelManager ?: return
        // A callback on this looper cannot disambiguate multiple displays.
        val mode = runCatching {
            manager.displays.singleOrNull()?.takeIf {
                it.displayId == Display.DEFAULT_DISPLAY && it.state == Display.STATE_ON &&
                    it.refreshRate in 58f..62.5f && it.mode.refreshRate in 58f..62.5f
            }?.mode?.modeId
        }.getOrNull()
        if (observedMode == mode) return
        if (observedMode != null) NativeBridge.observePanel(false)
        observedMode = mode
        if (mode != null) NativeBridge.observePanel(true)
    }

    private fun applyEdgeToEdge() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        @Suppress("DEPRECATION")
        run {
            window.statusBarColor = stageColor
            window.navigationBarColor = stageColor
        }
        WindowCompat.getInsetsController(window, window.decorView).apply {
            isAppearanceLightStatusBars = false
            isAppearanceLightNavigationBars = false
        }
    }

    @Suppress("DEPRECATION")
    private fun restoreEdgeToEdgeIfNeeded() {
        if (!edgeToEdgeConfigured || Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) return
        val currentWindow = window ?: return
        if ((currentWindow.attributes.flags and WindowManager.LayoutParams.FLAG_FULLSCREEN) != 0) return
        val decor = currentWindow.decorView
        val required = View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
            View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
            View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
        if ((decor.systemUiVisibility and required) != required) {
            // SDLActivity.COMMAND_CHANGE_WINDOW_STYLE resets systemUiVisibility on API 28-29,
            // undoing WindowCompat.setDecorFitsSystemWindows(window, false) and causing double insets.
            WindowCompat.setDecorFitsSystemWindows(currentWindow, false)
            WindowCompat.getInsetsController(currentWindow, decor).apply {
                isAppearanceLightStatusBars = false
                isAppearanceLightNavigationBars = false
            }
            decor.requestApplyInsets()
        }
    }

    override fun onWindowAttributesChanged(params: WindowManager.LayoutParams) {
        super.onWindowAttributesChanged(params)
        restoreEdgeToEdgeIfNeeded()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) restoreEdgeToEdgeIfNeeded()
    }

    override fun onResume() {
        super.onResume()
        if (mBrokenLibraries || !booting) return
        if (AppSettings(this).useHostCamera) hostCamera = HostCamera(this).also { it.start() }
        hostSensors = HostSensors(this) {
            // Replace SDLSurface's accelerometer-driven orientation polling.
            val orientation = SDLActivity.getCurrentOrientation()
            if (orientation != mCurrentOrientation) {
                mCurrentOrientation = orientation
                SDLActivity.onNativeOrientationChanged(orientation)
            }
        }.also { it.start() }
        val args = intent.getStringArrayExtra("arguments").orEmpty()
        if (SessionExecutor.fromArguments(args) != SessionExecutor.NATIVE_A32) return
        val manager = getSystemService(DisplayManager::class.java) ?: return
        panelManager = manager
        manager.registerDisplayListener(panelListener, null)
        updatePanel()
    }

    override fun onPause() {
        releaseAllControls()
        // The document picker temporarily covers our SDL surface. Keep this boot alive.
        if (!mBrokenLibraries && !pickingIpa) sendCommand("quit")
        hostCamera?.stop()
        hostCamera = null
        panelManager?.let {
            it.unregisterDisplayListener(panelListener)
            panelManager = null
            observedMode = null
            NativeBridge.observePanel(false)
        }
        hostSensors?.stop()
        hostSensors = null
        super.onPause()
    }

    private val backCallback by lazy { OnBackInvokedCallback { confirmStop() } }

    @SuppressLint("GestureBackNavigation")
    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.keyCode == KeyEvent.KEYCODE_BACK) {
            if (event.action == KeyEvent.ACTION_UP && !event.isCanceled) confirmStop()
            return true
        }
        val guestVolumeKey = if (AppSettings(this).bindVolumeKeys) {
            when (event.keyCode) {
                KeyEvent.KEYCODE_VOLUME_UP -> if (chassis?.volumeUp != null) "volume-up" else null
                KeyEvent.KEYCODE_VOLUME_DOWN -> if (chassis?.volumeDown != null) "volume-down" else null
                else -> null
            }
        } else null
        if (guestVolumeKey != null) {
            when (event.action) {
                KeyEvent.ACTION_DOWN -> if (event.repeatCount == 0 && !heldVolumeKeys.contains(guestVolumeKey)) {
                    if (sendCommand("button $guestVolumeKey down")) heldVolumeKeys.add(guestVolumeKey)
                }
                KeyEvent.ACTION_UP -> if (heldVolumeKeys.remove(guestVolumeKey)) {
                    sendCommand("button $guestVolumeKey up")
                }
            }
            return true
        }
        val handled = super.dispatchKeyEvent(event)
        if (handled && NativeBridge.isRunning()) NativeBridge.notifyKeyInput()
        return handled
    }

    override fun finish() {
        // SDLMain calls finish on return, before the Activity releases its reservation.
        if (!mBrokenLibraries && !NativeBridge.isRunning()) {
            NativeBridge.executionChanged(containerId, running = false)
        }
        super.finish()
    }

    override fun onDestroy() {
        installScope.cancel()
        installDialog?.dismiss()
        if (pickingIpa && !mBrokenLibraries) sendCommand("quit")
        logDialog?.dismiss()
        sheetDialog?.dismiss()
        hostCamera?.stop()
        releaseAllControls()
        hostSensors?.stop(); screenshots?.close()
        hostBattery?.stop()
        hostBattery = null
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && !mBrokenLibraries)
            onBackInvokedDispatcher.unregisterOnBackInvokedCallback(backCallback)
        try { super.onDestroy() } finally {
            NativeBridge.releaseActivity()
            containerId?.let { ContainerTasks.sessionEnded(applicationContext, it) }
        }
    }

    @SuppressLint("GestureBackNavigation")
    @Deprecated("Legacy Android back navigation")
    override fun onBackPressed() { confirmStop() }
}
