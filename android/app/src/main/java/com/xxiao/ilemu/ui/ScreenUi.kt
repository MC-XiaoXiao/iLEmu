// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui

import android.content.Context
import android.view.LayoutInflater
import android.view.View
import android.widget.LinearLayout
import androidx.core.view.ViewCompat
import com.google.android.material.R as MaterialR
import com.google.android.material.color.MaterialColors
import com.google.android.material.textview.MaterialTextView
import com.xxiao.ilemu.databinding.SettingsRowBinding

/** Lightweight Material 3 helpers shared with the View-based emulator chrome. */
internal class ScreenUi(val context: Context) {
    enum class Type(val appearance: Int) {
        BODY(MaterialR.style.TextAppearance_Material3_BodyMedium),
        CAPTION(MaterialR.style.TextAppearance_Material3_BodySmall),
    }

    fun dp(value: Int) = (value * context.resources.displayMetrics.density).toInt()
    val ink get() = MaterialColors.getColor(context, MaterialR.attr.colorOnSurface, 0xff242424.toInt())
    val muted get() = MaterialColors.getColor(context, MaterialR.attr.colorOnSurfaceVariant, 0xff626262.toInt())

    fun column(padding: Int = 0) = LinearLayout(context).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(padding), dp(padding), dp(padding), dp(padding))
    }

    fun text(value: String, type: Type = Type.BODY, secondary: Boolean = false) = MaterialTextView(context).apply {
        setTextAppearance(type.appearance)
        text = value
        setTextColor(if (secondary) muted else ink)
    }

    fun settingsRow(parent: LinearLayout, title: String, summary: String? = null, widget: View? = null): SettingsRowBinding {
        val row = SettingsRowBinding.inflate(LayoutInflater.from(context), parent, true)
        row.settingTitle.text = title
        if (summary != null) {
            row.settingSummary.text = summary
            row.settingSummary.visibility = View.VISIBLE
        }
        if (widget != null) {
            row.settingWidget.addView(widget)
            row.settingWidget.visibility = View.VISIBLE
        }
        ViewCompat.setScreenReaderFocusable(row.root, true)
        return row
    }
}
