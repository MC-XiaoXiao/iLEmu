package com.xxiao.ilemu.ui

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.view.View
import android.view.ViewGroup
import com.xxiao.ilemu.SessionControls
import kotlin.math.abs
import kotlin.math.min

/** Model-specific vector front panel (with optional borderless full-fit mode) around SDL surface. */
@SuppressLint("ViewConstructor")
internal class PhoneFrame(context: Context, private val surface: View, private val aspect: Float,
    private val controls: SessionControls, private val chassis: DeviceChassis) : ViewGroup(context) {
    private val renderer = ChassisRenderer(chassis)
    private val borderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        color = 0xff2a303a.toInt()
    }
    private val shell = RectF()
    private val screen = RectF()
    private val density = resources.displayMetrics.density
    private val home = HardwareButton(context, "Home 键", "home", controls::command, KeyShape.Home)
    private val lock = HardwareButton(context, "电源 / 锁屏键", "lock", controls::command, KeyShape.Top)
    private val up = HardwareButton(context, "音量增加键", "volume-up", controls::command, chassis.volumeUp?.shape ?: KeyShape.Side,
        if ((chassis.volumeUp?.x ?: 0f) > .5f) -1f else 1f)
    private val down = HardwareButton(context, "音量减小键", "volume-down", controls::command, chassis.volumeDown?.shape ?: KeyShape.Side,
        if ((chassis.volumeDown?.x ?: 0f) > .5f) -1f else 1f)
    private val ringer = RingerSwitch(context, controls, (chassis.ringer?.x ?: 0f) > .5f)
    private val buttons = arrayOf(home, lock, up, down)
    private val outerButtons = arrayOf<View>(lock, up, down, ringer)
    private val sideKeys = arrayOf(chassis.ringer, chassis.volumeUp, chassis.volumeDown)

    var borderless: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            if (value) releaseButtons()
            updateChromeVisibility()
            requestLayout()
            invalidate()
        }

    init {
        setWillNotDraw(false)
        addView(surface); buttons.forEach(::addView); addView(ringer)
        updateChromeVisibility()
        controls.onRingerChanged = ringer::update
        controls.onRingerChanged?.invoke(controls.ringerSilent)
    }

    private fun updateChromeVisibility() {
        val showChrome = !borderless
        home.visibility = if (showChrome) VISIBLE else GONE
        lock.visibility = if (showChrome) VISIBLE else GONE
        up.visibility = if (showChrome && chassis.volumeUp != null) VISIBLE else GONE
        down.visibility = if (showChrome && chassis.volumeDown != null) VISIBLE else GONE
        ringer.visibility = if (showChrome && chassis.ringer != null) VISIBLE else GONE
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec); val h = MeasureSpec.getSize(heightMeasureSpec)
        setMeasuredDimension(w, h)
        if (borderless) {
            val pad = 6 * density
            val availableWidth = (w - pad * 2).coerceAtLeast(1f)
            val availableHeight = (h - pad * 2).coerceAtLeast(1f)
            val sw = min(availableWidth, availableHeight * aspect)
            val sh = sw / aspect
            screen.set((w - sw) / 2, (h - sh) / 2, (w + sw) / 2, (h + sh) / 2)
            shell.set(screen)
            surface.measure(exact(screen.width().toInt()), exact(screen.height().toInt()))
            return
        }
        val availableWidth = (w - 32 * density).coerceAtLeast(1f)
        val availableHeight = (h - 24 * density).coerceAtLeast(1f)
        val bodyWidth = min(availableWidth, availableHeight / chassis.height)
        val bodyHeight = bodyWidth * chassis.height
        val sw = bodyWidth * chassis.screenWidth
        val sh = sw / aspect
        shell.set((w - bodyWidth) / 2, (h - bodyHeight) / 2, (w + bodyWidth) / 2, (h + bodyHeight) / 2)
        screen.set((w - sw) / 2, shell.top + bodyWidth * chassis.screenTop,
            (w + sw) / 2, shell.top + bodyWidth * chassis.screenTop + sh)
        surface.measure(exact(screen.width().toInt()), exact(screen.height().toInt()))
        fun targetHeight(key: ChassisKey): Int {
            var nearest = Float.MAX_VALUE
            for (other in sideKeys) {
                if (other != null && other !== key && abs(other.x - key.x) < .1f) {
                    nearest = min(nearest, abs(other.y - key.y) * bodyWidth)
                }
            }
            // Adjacent parts of a rocker must not steal each other's touch events.
            return min(maxOf(48 * density, bodyWidth * key.height + 8 * density), nearest).toInt()
        }
        fun key(view: HardwareButton, artworkWidth: Float, artworkHeight: Float, height: Int = -1) {
            view.setArtworkSize(artworkWidth, artworkHeight)
            view.measure(exact(maxOf(48 * density, artworkWidth + 8 * density).toInt()),
                exact(if (height >= 0) height else maxOf(48 * density, artworkHeight + 8 * density).toInt()))
        }
        key(home, bodyWidth * chassis.homeDiameter, bodyWidth * chassis.homeDiameter)
        key(lock, bodyWidth * chassis.power.width, bodyWidth * chassis.power.height)
        chassis.volumeUp?.let { key(up, bodyWidth * it.width, bodyWidth * it.height, targetHeight(it)) }
        chassis.volumeDown?.let { key(down, bodyWidth * it.width, bodyWidth * it.height, targetHeight(it)) }
        chassis.ringer?.let {
            ringer.setArtworkSize(bodyWidth * it.width, bodyWidth * it.height)
            ringer.measure(exact((48 * density).toInt()), exact(targetHeight(it)))
        }
    }

    private fun exact(value: Int) = MeasureSpec.makeMeasureSpec(value.coerceAtLeast(1), MeasureSpec.EXACTLY)

    override fun onLayout(changed: Boolean, left: Int, top: Int, right: Int, bottom: Int) {
        surface.layout(screen.left.toInt(), screen.top.toInt(), screen.right.toInt(), screen.bottom.toInt())
        if (borderless) return
        place(home, shell.centerX(), (screen.bottom + shell.bottom) / 2)
        fun position(view: View, key: ChassisKey) = place(view,
            shell.left + shell.width() * key.x, shell.top + shell.width() * key.y)
        position(lock, chassis.power)
        chassis.volumeUp?.let { position(up, it) }
        chassis.volumeDown?.let { position(down, it) }
        chassis.ringer?.let { position(ringer, it) }
    }

    private fun place(view: View, cx: Float, cy: Float) {
        val l = (cx - view.measuredWidth / 2).toInt(); val t = (cy - view.measuredHeight / 2).toInt()
        view.layout(l, t, l + view.measuredWidth, t + view.measuredHeight)
    }

    override fun dispatchDraw(canvas: Canvas) {
        val time = drawingTime
        if (borderless) {
            drawSurface(canvas, time)
            borderPaint.strokeWidth = density
            canvas.drawRect(screen, borderPaint)
            return
        }
        // The enclosure masks the inner halves, giving side/top keys a straight root.
        outerButtons.forEach { if (it.visibility == VISIBLE) drawChild(canvas, it, time) }
        renderer.draw(canvas, shell, screen)
        drawSurface(canvas, time)
        drawChild(canvas, home, time)
    }

    private fun drawSurface(canvas: Canvas, time: Long) {
        // On Android 9-10 (API 28-29), SurfaceView punches its window hole via an unbounded
        // PorterDuff.Mode.CLEAR, so keep its draw strictly clipped to its own bounds.
        val saved = canvas.save()
        canvas.clipRect(surface.left, surface.top, surface.right, surface.bottom)
        drawChild(canvas, surface, time)
        canvas.restoreToCount(saved)
    }

    fun releaseButtons() { buttons.forEach { it.release() } }
}
