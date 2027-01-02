// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import androidx.core.content.ContextCompat

internal class HostBattery(private val context: Context) {
    private data class Snapshot(
        val percent: Int,
        val externalConnected: Boolean,
        val externalChargeCapable: Boolean,
        val isCharging: Boolean,
        val fullyCharged: Boolean,
    )

    private var last: Snapshot? = null
    private var registered = false
    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) = handle(intent)
    }

    fun start() {
        if (registered) return
        val intent = ContextCompat.registerReceiver(
            context, receiver, IntentFilter(Intent.ACTION_BATTERY_CHANGED), ContextCompat.RECEIVER_NOT_EXPORTED
        )
        registered = true
        if (intent != null) handle(intent)
    }

    private fun handle(intent: Intent) {
        val level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
        val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, -1)
        if (level < 0 || scale <= 0) return
        val percent = ((level * 100) / scale).coerceIn(0, 100)
        val plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0
        val status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN)
        val isCharging = status == BatteryManager.BATTERY_STATUS_CHARGING
        val externalConnected = plugged || isCharging
        val fullyCharged = status == BatteryManager.BATTERY_STATUS_FULL && (externalConnected || percent == 100)
        val externalChargeCapable = externalConnected &&
            (isCharging || fullyCharged || status != BatteryManager.BATTERY_STATUS_NOT_CHARGING)
        val snapshot = Snapshot(percent, externalConnected, externalChargeCapable, isCharging, fullyCharged)
        if (snapshot == last) return
        last = snapshot
        update(percent, externalConnected, externalChargeCapable, isCharging, fullyCharged)
    }

    fun stop() {
        if (!registered) return
        context.unregisterReceiver(receiver)
        registered = false
        last = null
        clear()
    }

    private external fun update(percent: Int, externalConnected: Boolean, externalChargeCapable: Boolean,
        isCharging: Boolean, fullyCharged: Boolean)
    private external fun clear()
}
