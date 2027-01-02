// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.Intent
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.lifecycleScope
import com.xxiao.ilemu.containers.ContainerOperation
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.firmware.FirmwareMetadata
import com.xxiao.ilemu.ui.compose.ILEmuApp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONArray

/** Single-Activity Jetpack Compose host for container management and app settings. */
class MainActivity : ComponentActivity() {
    private lateinit var launcher: SessionLauncher
    private lateinit var containerOperation: ContainerOperation
    private var ready by mutableStateOf(false)
    private var notice by mutableStateOf<String?>(null)

    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        launcher = SessionLauncher(this).also { it.restore(savedInstanceState) }
        containerOperation = ViewModelProvider(this)[ContainerOperation::class.java]
        val initialIntent = intent
        setContent {
            ILEmuApp(
                launcher = launcher,
                containerOperation = containerOperation,
                initialNotice = notice,
                ready = ready,
            )
        }
        val app = applicationContext
        lifecycleScope.launch {
            val migration = withContext(Dispatchers.IO) {
                val repository = ContainerRepository(app)
                val result = runCatching { repository.migrateLegacy() }
                runCatching { repository.list() }
                FirmwareMetadata.models()
                result
            }
            migration.onFailure { notice = getString(R.string.error_legacy_firmware_migration_failed, it.message) }
            ready = true
            if (savedInstanceState == null || intent !== initialIntent) handleDebugCommand(intent)
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (ready) handleDebugCommand(intent)
    }

    private fun handleDebugCommand(intent: Intent) {
        if (BuildConfig.DEBUG) intent.getStringExtra("arguments")?.let { encoded ->
            runCatching {
                require(encoded.length <= 65536)
                val args = JSONArray(encoded)
                require(args.length() in 1..128)
                launcher.launch(Array(args.length()) { args.getString(it) })
            }.onFailure { notice = it.message }
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        launcher.save(outState)
        super.onSaveInstanceState(outState)
    }
}
