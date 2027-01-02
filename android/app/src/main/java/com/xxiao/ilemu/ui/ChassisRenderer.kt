// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui

import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Shader

/** Vector-only enclosure decoration. Display and controls are independent child views. */
internal class ChassisRenderer(private val chassis: DeviceChassis) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rimPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val glass = RectF()
    private val shadow = RectF()
    private val lastBody = RectF()

    private fun ensureRimShader(body: RectF) {
        if (lastBody == body && rimPaint.shader != null) return
        lastBody.set(body)
        val colors = when (chassis.finish) {
            ChassisFinish.Light -> intArrayOf(0xffb4babf.toInt(), 0xff8d9398.toInt(), 0xffa6acb1.toInt(), 0xff757b80.toInt())
            ChassisFinish.Neutral -> intArrayOf(0xff90969b.toInt(), 0xff6e7378.toInt(), 0xff858b90.toInt(), 0xff5a5f64.toInt())
            ChassisFinish.Dark -> intArrayOf(0xff596066.toInt(), 0xff3d4247.toInt(), 0xff4e545a.toInt(), 0xff2f3438.toInt())
        }
        rimPaint.shader = LinearGradient(
            body.left, body.top, body.right, body.bottom,
            colors, floatArrayOf(0f, 0.38f, 0.72f, 1f), Shader.TileMode.CLAMP
        )
    }

    fun draw(canvas: Canvas, body: RectF, screen: RectF) {
        val unit = body.width()
        val radius = unit * chassis.corner
        val edge = unit * chassis.rim

        // Layered soft drop shadow for studio depth without requiring software layer.
        paint.style = Paint.Style.FILL
        paint.shader = null
        for (layer in 3 downTo 1) {
            val spread = unit * (0.011f * layer)
            val offsetY = unit * (0.008f * layer)
            shadow.set(body.left - spread * 0.6f, body.top + offsetY * 0.4f,
                body.right + spread * 0.6f, body.bottom + spread + offsetY)
            paint.color = Color.argb(if (layer == 1) 46 else if (layer == 2) 28 else 14, 0, 0, 0)
            canvas.drawRoundRect(shadow, radius + spread * 0.5f, radius + spread * 0.5f, paint)
        }

        ensureRimShader(body)
        rimPaint.style = Paint.Style.FILL
        canvas.drawRoundRect(body, radius, radius, rimPaint)

        // Subtle metallic outer rim highlight.
        paint.style = Paint.Style.STROKE
        paint.strokeWidth = (unit * 0.003f).coerceAtLeast(1f)
        paint.color = 0x38ffffff
        canvas.drawRoundRect(body, radius, radius, paint)

        glass.set(body); glass.inset(edge, edge)
        val innerRadius = (radius - edge).coerceAtLeast(0f)
        paint.style = Paint.Style.FILL
        paint.color = 0xff080a0b.toInt()
        canvas.drawRoundRect(glass, innerRadius, innerRadius, paint)

        paint.style = Paint.Style.STROKE
        paint.strokeWidth = unit * .0025f
        paint.color = 0xffa5b0b4.toInt()
        canvas.drawRoundRect(glass, innerRadius, innerRadius, paint)

        paint.style = Paint.Style.FILL
        chassis.speakerY?.let { y ->
            val cy = body.top + unit * y
            paint.color = 0xff22272a.toInt()
            canvas.drawRoundRect(body.centerX() - unit * .095f, cy - unit * .019f,
                body.centerX() + unit * .095f, cy + unit * .019f, unit * .019f, unit * .019f, paint)
            paint.color = 0xff07090a.toInt()
            canvas.drawRoundRect(body.centerX() - unit * .085f, cy - unit * .009f,
                body.centerX() + unit * .085f, cy + unit * .009f, unit * .009f, unit * .009f, paint)
        }
        chassis.camera?.let { camera ->
            val x = body.left + unit * camera.x; val y = body.top + unit * camera.y
            val r = unit * camera.diameter / 2
            paint.color = 0xff1e2730.toInt(); canvas.drawCircle(x, y, r, paint)
            paint.color = 0xff0e151d.toInt(); canvas.drawCircle(x, y, r * 0.68f, paint)
            paint.color = 0x554c7aa8; canvas.drawCircle(x - r * 0.18f, y - r * 0.18f, r * 0.24f, paint)
        }
        paint.color = 0xff363c3f.toInt()
        paint.style = Paint.Style.STROKE; paint.strokeWidth = unit * .006f
        canvas.drawRect(screen, paint)
        paint.color = Color.BLACK; paint.strokeWidth = unit * .005f
        chassis.antennaY.forEach { y ->
            val cy = body.top + unit * y
            canvas.drawLine(body.left, cy, body.left + edge, cy, paint)
            canvas.drawLine(body.right - edge, cy, body.right, cy, paint)
        }
    }
}
