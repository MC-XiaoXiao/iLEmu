package com.xxiao.ilemu.ui

import android.app.Activity
import android.content.Context
import android.view.Gravity
import android.view.LayoutInflater
import android.view.accessibility.AccessibilityNodeInfo
import android.view.View
import android.widget.*
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.view.ContextThemeWrapper
import androidx.core.widget.doAfterTextChanged
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowCompat
import com.google.android.material.appbar.MaterialToolbar
import com.google.android.material.button.MaterialButton
import com.google.android.material.card.MaterialCardView
import com.google.android.material.color.MaterialColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout
import com.google.android.material.textview.MaterialTextView
import com.google.android.material.materialswitch.MaterialSwitch
import com.xxiao.ilemu.databinding.SettingsRowBinding
import com.xxiao.ilemu.R
import com.google.android.material.R as MaterialR

/** Shared Material 3 components for the host application's screens. */
internal class ScreenUi(val context: Context) {
    enum class Type(val appearance: Int) {
        TITLE(MaterialR.style.TextAppearance_Material3_TitleLarge),
        SUBTITLE(MaterialR.style.TextAppearance_Material3_TitleMedium),
        SECTION(MaterialR.style.TextAppearance_Material3_TitleSmall),
        BODY(MaterialR.style.TextAppearance_Material3_BodyMedium),
        CAPTION(MaterialR.style.TextAppearance_Material3_BodySmall)
    }
    fun dp(value: Int) = (value * context.resources.displayMetrics.density).toInt()
    val ink get() = MaterialColors.getColor(context, MaterialR.attr.colorOnSurface, 0xff242424.toInt())
    val muted get() = MaterialColors.getColor(context, MaterialR.attr.colorOnSurfaceVariant, 0xff626262.toInt())
    fun column(padding: Int = 0) = LinearLayout(context).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(padding), dp(padding), dp(padding), dp(padding))
    }
    fun row() = LinearLayout(context).apply { gravity = Gravity.CENTER_VERTICAL }
    fun text(value: String, type: Type = Type.BODY, secondary: Boolean = false) = MaterialTextView(context).apply {
        setTextAppearance(type.appearance)
        text = value; setTextColor(if (secondary) muted else ink)
    }
    fun heading(value: String, type: Type = Type.TITLE) = text(value, type)
    fun textButton(label: String) = MaterialButton(context, null, androidx.appcompat.R.attr.borderlessButtonStyle).apply {
        text = label
        minHeight = dp(48)
    }
    fun button(label: String, primary: Boolean = false, action: () -> Unit) = MaterialButton(
        context, null, if (primary) MaterialR.attr.materialButtonStyle else MaterialR.attr.materialButtonOutlinedStyle
    ).apply {
        text = label; minHeight = dp(48)
        setOnClickListener { action() }
    }
    fun tonalButton(label: String, action: () -> Unit) = MaterialButton(
        context, null, R.attr.ilemuTonalButtonStyle
    ).apply {
        text = label; minHeight = dp(48)
        setOnClickListener { action() }
    }
    fun iconButton(resource: Int, label: String, action: () -> Unit) = MaterialButton(context, null, R.attr.ilemuIconButtonStyle).apply {
        setIconResource(resource); contentDescription = label; tooltipText = label
        setOnClickListener { action() }
    }
    fun group(parent: LinearLayout) = column().also { parent.addView(it, LinearLayout.LayoutParams(-1, -2)) }
    val settingsInset = context.resources.getDimensionPixelSize(R.dimen.settings_inset)

    fun settingsBody(body: LinearLayout) = body.apply {
        setPadding(0, paddingTop, 0, paddingBottom)
    }

    fun inset(parent: LinearLayout, view: View, vertical: Int = 0) {
        parent.addView(view, LinearLayout.LayoutParams(-1, -2).apply {
            setMargins(settingsInset, dp(vertical), settingsInset, dp(vertical))
        })
    }

    fun section(parent: LinearLayout, label: String): LinearLayout {
        val isFirst = parent.childCount == 0
        parent.addView(text(label, Type.SECTION).apply {
            ViewCompat.setAccessibilityHeading(this, true)
            setTextColor(MaterialColors.getColor(context, MaterialR.attr.colorPrimary, ink))
        }, LinearLayout.LayoutParams(-1, -2).apply {
            setMargins(settingsInset, if (isFirst) dp(4) else dp(20), settingsInset, dp(4))
        })
        return group(parent)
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

    fun preference(parent: LinearLayout, title: String, summary: String, action: ((MaterialTextView) -> Unit)? = null): MaterialTextView {
        val row = settingsRow(parent, title, summary)
        if (action != null) row.root.setOnClickListener { action(row.settingSummary) }
        return row.settingSummary
    }

    fun switchPreference(parent: LinearLayout, title: String, summary: String?, checked: Boolean, change: (Boolean) -> Unit): MaterialSwitch {
        val toggle = MaterialSwitch(context).apply {
            isChecked = checked
            isFocusable = false
            importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
            setOnCheckedChangeListener { _, value -> change(value) }
        }
        val row = settingsRow(parent, title, summary, toggle).root
        row.setOnClickListener { toggle.performClick() }
        row.accessibilityDelegate = object : View.AccessibilityDelegate() {
            override fun onInitializeAccessibilityNodeInfo(host: View, info: AccessibilityNodeInfo) {
                super.onInitializeAccessibilityNodeInfo(host, info)
                info.className = "android.widget.Switch"
                info.isCheckable = true
                info.isChecked = toggle.isChecked
            }
        }
        return toggle
    }

    fun numberPreference(parent: LinearLayout, label: String, items: List<Int>, current: Int, unit: String = "", save: (Int) -> Unit): MaterialTextView {
        val labels = items.map { "$it$unit" }.toTypedArray()
        return preference(parent, label, "$current$unit") { summary ->
            MaterialAlertDialogBuilder(context).setTitle(label)
                .setSingleChoiceItems(labels, labels.indexOf(summary.text.toString())) { dialog, which ->
                    dialog.dismiss()
                    if (summary.text != labels[which]) {
                        summary.text = labels[which]
                        save(items[which])
                    }
                }.setNegativeButton("取消", null).show()
        }
    }
    fun card(parent: LinearLayout): LinearLayout {
        val content = column(16)
        parent.addView(MaterialCardView(context).apply { addView(content) },
            LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(12) })
        return content
    }
    fun label(parent: LinearLayout, title: String, description: String = "") {
        parent.addView(heading(title, Type.SUBTITLE))
        if (description.isNotEmpty()) parent.addView(text(description, Type.BODY, true), LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(4) })
    }
    fun field(parent: LinearLayout, label: String, view: View): View {
        val field = when (view) {
            is TextInputEditText -> TextInputLayout(context).apply {
                placeholderText = view.hint; view.hint = null
                addView(view, LinearLayout.LayoutParams(-1, -2))
            }
            else -> view
        }
        if (field is TextInputLayout) field.hint = label
        parent.addView(field, LinearLayout.LayoutParams(-1, -2).apply {
            marginStart = settingsInset
            marginEnd = settingsInset
            topMargin = if (parent.childCount == 0) 0 else dp(12)
            bottomMargin = dp(4)
        })
        return field
    }
    fun choices() = ChoiceField(context)
    fun edit(hint: String, max: Int) = TextInputEditText(
        ContextThemeWrapper(context, MaterialR.style.ThemeOverlay_Material3_TextInputEditText_OutlinedBox)
    ).apply {
        this.hint = hint; isSingleLine = true
        filters = arrayOf(android.text.InputFilter.LengthFilter(max))
        importantForAutofill = View.IMPORTANT_FOR_AUTOFILL_NO
    }
    fun systemBars(activity: Activity) {
        val light = MaterialColors.isColorLight(MaterialColors.getColor(context, MaterialR.attr.colorSurface, 0))
        WindowCompat.getInsetsController(activity.window, activity.window.decorView).apply {
            isAppearanceLightStatusBars = light
            isAppearanceLightNavigationBars = light
        }
    }
    fun screen(activity: AppCompatActivity, title: String, subtitle: String = ""): LinearLayout {
        activity.setContentView(R.layout.host_screen)
        systemBars(activity)
        val root = activity.findViewById<View>(R.id.host_root)
        val appBar = activity.findViewById<View>(R.id.host_app_bar)
        activity.findViewById<MaterialToolbar>(R.id.host_toolbar).apply {
            this.title = title
            setNavigationIcon(R.drawable.ic_back)
            setNavigationIconTint(ink)
            navigationContentDescription = "返回"
            setNavigationOnClickListener { activity.onBackPressedDispatcher.onBackPressed() }
        }
        val content = activity.findViewById<LinearLayout>(R.id.host_content)
        if (subtitle.isNotEmpty()) content.addView(text(subtitle, Type.BODY, true), LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(24) })
        ViewCompat.setOnApplyWindowInsetsListener(root) { view, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or
                WindowInsetsCompat.Type.displayCutout() or WindowInsetsCompat.Type.ime())
            // Keep the status bar inside the app bar's animated surface.
            appBar.setPadding(0, bars.top, 0, 0)
            view.setPadding(bars.left, 0, bars.right, bars.bottom)
            insets
        }
        return content
    }
    fun notice(parent: LinearLayout) = text("", Type.BODY, true).apply {
        accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        visibility = View.GONE
        doAfterTextChanged { visibility = if (it.isNullOrEmpty()) View.GONE else View.VISIBLE }
        setTextIsSelectable(true); parent.addView(this)
    }
}
