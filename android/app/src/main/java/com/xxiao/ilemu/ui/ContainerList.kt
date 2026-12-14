package com.xxiao.ilemu.ui

import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import androidx.recyclerview.widget.DiffUtil
import androidx.recyclerview.widget.RecyclerView
import com.xxiao.ilemu.ContainerActions
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository

/** The library creates card views only as they enter the viewport. */
internal class ContainerList(
    private val ui: ScreenUi,
    private val header: LinearLayout,
    private val actions: ContainerActions,
    private val repository: ContainerRepository
) : RecyclerView.Adapter<ContainerList.Holder>() {
    private data class Row(val container: Container, val presentation: ContainerCard.Presentation,
        val savedState: String)
    // null keeps only the header until the first successful read.
    private var rows: List<Row>? = null

    open class Holder(view: View) : RecyclerView.ViewHolder(view)
    private inner class CardHolder(body: LinearLayout) : Holder(body) {
        val card = ContainerCard(ui, body, actions)
    }

    private fun listSize(items: List<Row>?) = when {
        items == null -> 1
        items.isEmpty() -> 2
        else -> 1 + items.size
    }

    override fun getItemCount() = listSize(rows)
    override fun getItemViewType(position: Int) = when {
        position == 0 -> 0
        rows?.isEmpty() == true -> 1
        else -> 2
    }
    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): Holder {
        val body = if (viewType == 0) header else ui.column()
        body.layoutParams = RecyclerView.LayoutParams(-1, if (viewType == 1) -1 else -2)
        return when (viewType) {
            0 -> Holder(body)
            1 -> Holder(body).also {
                body.gravity = Gravity.CENTER
                body.setPadding(0, 0, 0, ui.dp(64))
                body.addView(ui.text("暂无容器", ScreenUi.Type.BODY, true).apply {
                    gravity = Gravity.CENTER
                }, LinearLayout.LayoutParams(-2, -2))
            }
            else -> CardHolder(body)
        }
    }
    override fun onBindViewHolder(holder: Holder, position: Int) {
        if (holder is CardHolder) {
            val row = checkNotNull(rows)[position - 1]
            holder.card.update(row.container, row.presentation)
        }
    }

    private val attached = mutableSetOf<ContainerCard>()
    override fun onViewAttachedToWindow(holder: Holder) {
        if (holder is CardHolder) attached.add(holder.card)
    }
    override fun onViewDetachedFromWindow(holder: Holder) {
        if (holder is CardHolder) {
            attached.remove(holder.card)
            holder.card.resetWarningTimer()
        }
    }
    fun resetWarningTimers() = attached.forEach { it.resetWarningTimer() }

    fun update(entries: List<Container>) {
        attached.forEach { it.checkWarning(repository) }
        val previous = rows
        val next = entries.map {
            Row(it, ContainerCard.presentation(it, repository), it.json().toString())
        }
        if (previous == null) {
            rows = next
            notifyItemRangeInserted(1, listSize(next) - 1)
            return
        }
        val changes = DiffUtil.calculateDiff(object : DiffUtil.Callback() {
            override fun getOldListSize() = listSize(previous)
            override fun getNewListSize() = listSize(next)
            override fun areItemsTheSame(oldPosition: Int, newPosition: Int): Boolean {
                if (oldPosition == 0 || newPosition == 0) return oldPosition == newPosition
                return previous.getOrNull(oldPosition - 1)?.container?.id ==
                    next.getOrNull(newPosition - 1)?.container?.id
            }
            override fun areContentsTheSame(oldPosition: Int, newPosition: Int): Boolean {
                if (oldPosition == 0) return true
                val old = previous.getOrNull(oldPosition - 1)
                val new = next.getOrNull(newPosition - 1)
                return old?.presentation == new?.presentation && old?.savedState == new?.savedState
            }
        })
        rows = next
        changes.dispatchUpdatesTo(this)
    }
}
