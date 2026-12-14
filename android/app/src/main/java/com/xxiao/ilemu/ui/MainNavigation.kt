package com.xxiao.ilemu.ui

import android.os.Bundle
import android.view.View
import android.view.ViewGroup
import android.view.ViewTreeObserver
import android.widget.LinearLayout
import androidx.appcompat.app.AppCompatActivity
import androidx.coordinatorlayout.widget.CoordinatorLayout
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.widget.NestedScrollView
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import androidx.viewpager2.widget.ViewPager2
import com.google.android.material.appbar.AppBarLayout
import com.google.android.material.appbar.CollapsingToolbarLayout
import com.google.android.material.bottomnavigation.BottomNavigationView
import com.google.android.material.floatingactionbutton.ExtendedFloatingActionButton
import com.xxiao.ilemu.R

/** Top-level destinations retain their views and scroll position while switching or swiping. */
internal class MainNavigation(activity: AppCompatActivity, addContainer: () -> Unit) {
    private data class Destination(
        val root: View,
        val scaffold: CoordinatorLayout,
        val appBar: AppBarLayout,
        val content: LinearLayout
    )
    private val ui = ScreenUi(activity)
    private val root = activity.layoutInflater.inflate(R.layout.activity_main, activity.findViewById<ViewGroup>(android.R.id.content), false)
    private val pager = root.findViewById<ViewPager2>(R.id.main_pages)
    private val library = destination(activity, activity.getString(R.string.navigation_emulators), R.id.library_app_bar, R.id.library_scroll)
    private val settings = destination(activity, activity.getString(R.string.navigation_settings), R.id.settings_app_bar, R.id.settings_scroll)
    private val settingsScroll = settings.root.findViewById<NestedScrollView>(R.id.settings_scroll)
    private val navigation = root.findViewById<BottomNavigationView>(R.id.main_navigation)
    private val fab: ExtendedFloatingActionButton
    private var selected = R.id.navigation_emulators
    private var settledTab = R.id.navigation_emulators
    private var syncingNav = false
    private var latestInsets: WindowInsetsCompat? = null
    private var libraryAppBarOffset = 0
    private var settingsAppBarOffset = 0
    private var pendingLibraryPos = RecyclerView.NO_POSITION
    private var pendingLibraryOffset = 0
    private var pendingLibraryAppBarOffset: Int? = null
    private var pendingSettingsScrollY: Int? = null
    private var pendingSettingsAppBarOffset: Int? = null
    val libraryContent get() = library.content
    val libraryScaffold get() = library.scaffold
    val libraryList = RecyclerView(activity).apply {
        val scroll = library.root.findViewById<ViewGroup>(R.id.library_scroll)
        val parent = scroll.parent as ViewGroup
        val index = parent.indexOfChild(scroll)
        scroll.removeView(library.content)
        id = scroll.id
        layoutParams = scroll.layoutParams
        layoutManager = LinearLayoutManager(activity)
        itemAnimator = null
        clipToPadding = false
        setPadding(library.content.paddingLeft, library.content.paddingTop,
            library.content.paddingRight, ui.dp(4))
        library.content.setPadding(0, 0, 0, 0)
        parent.removeViewAt(index)
        parent.addView(this, index)
    }
    val settingsContent get() = settings.content
    val selectedTab get() = selected
    val isLibraryVisible get() = selected == R.id.navigation_emulators
    var onTabSelected: (() -> Unit)? = null
    var onTabSettled: (() -> Unit)? = null

    init {
        library.appBar.addOnOffsetChangedListener { _, verticalOffset -> libraryAppBarOffset = verticalOffset }
        settings.appBar.addOnOffsetChangedListener { _, verticalOffset -> settingsAppBarOffset = verticalOffset }

        fab = activity.layoutInflater.inflate(R.layout.add_container_fab, library.scaffold, false) as ExtendedFloatingActionButton
        fab.setOnClickListener { addContainer() }
        library.scaffold.addView(fab)
        libraryList.addOnScrollListener(object : RecyclerView.OnScrollListener() {
            override fun onScrolled(recyclerView: RecyclerView, dx: Int, dy: Int) {
                when {
                    !recyclerView.canScrollVertically(-1) -> {
                        fab.show()
                        fab.extend()
                    }
                    dy > 12 -> fab.hide()
                    dy < -12 -> {
                        fab.show()
                        fab.shrink()
                    }
                }
            }
        })

        val pages = listOf(library.root, settings.root)
        pager.orientation = ViewPager2.ORIENTATION_HORIZONTAL
        pager.offscreenPageLimit = 1
        // MainNavigation owns page & scroll state restoration to avoid ViewPager2's
        // internal RecyclerView restoring stale offscreen anchor state after recreate().
        pager.isSaveEnabled = false
        (pager.getChildAt(0) as? RecyclerView)?.apply {
            overScrollMode = View.OVER_SCROLL_NEVER
            isSaveEnabled = false
        }
        pager.adapter = object : RecyclerView.Adapter<RecyclerView.ViewHolder>() {
            override fun getItemCount() = pages.size
            override fun getItemViewType(position: Int) = position
            override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): RecyclerView.ViewHolder {
                val page = pages[viewType]
                (page.parent as? ViewGroup)?.removeView(page)
                page.layoutParams = RecyclerView.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT
                )
                return object : RecyclerView.ViewHolder(page) {}
            }
            override fun onBindViewHolder(holder: RecyclerView.ViewHolder, position: Int) {
                latestInsets?.let { dispatchPageInsets(holder.itemView, it) }
            }
        }
        pager.registerOnPageChangeCallback(object : ViewPager2.OnPageChangeCallback() {
            override fun onPageSelected(position: Int) {
                val tab = tabForPosition(position)
                if (selected != tab) {
                    selected = tab
                    syncingNav = true
                    navigation.selectedItemId = tab
                    syncingNav = false
                    onTabSelected?.invoke()
                }
            }

            override fun onPageScrollStateChanged(state: Int) {
                if (state == ViewPager2.SCROLL_STATE_IDLE) {
                    val tab = tabForPosition(pager.currentItem)
                    if (selected != tab) {
                        selected = tab
                        syncingNav = true
                        navigation.selectedItemId = tab
                        syncingNav = false
                        onTabSelected?.invoke()
                    }
                    if (settledTab != selected) {
                        settledTab = selected
                        if (isLibraryVisible) ensureFabVisible()
                        onTabSettled?.invoke()
                    }
                }
            }
        })

        navigation.setOnItemSelectedListener { item ->
            if (syncingNav) return@setOnItemSelectedListener true
            val target = positionForTab(item.itemId)
            val changed = selected != item.itemId
            selected = item.itemId
            val willSlide = pager.currentItem != target
            if (willSlide) {
                pager.setCurrentItem(target, true)
            }
            if (changed) onTabSelected?.invoke()
            if (!willSlide && settledTab != selected) {
                settledTab = selected
                if (isLibraryVisible) ensureFabVisible()
                onTabSettled?.invoke()
            }
            true
        }

        activity.setContentView(root)
        ui.systemBars(activity)
        ViewCompat.setOnApplyWindowInsetsListener(root) { view, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
            // BottomNavigationView applies its own navigation-bar inset.
            // AppBarLayout owns the top inset so its background extends behind the status bar.
            view.setPadding(bars.left, 0, bars.right, 0)
            insets
        }
        ViewCompat.setOnApplyWindowInsetsListener(pager) { _, insets ->
            latestInsets = insets
            pages.forEach { page -> dispatchPageInsets(page, insets) }
            insets
        }
    }

    private fun dispatchPageInsets(page: View, insets: WindowInsetsCompat) {
        ViewCompat.dispatchApplyWindowInsets(page, WindowInsetsCompat.Builder(insets).build())
    }

    private fun positionForTab(tab: Int) = if (tab == R.id.navigation_settings) 1 else 0
    private fun tabForPosition(position: Int) =
        if (position == 1) R.id.navigation_settings else R.id.navigation_emulators

    fun ensureFabVisible() {
        fab.show()
        if (libraryList.canScrollVertically(-1)) fab.shrink() else fab.extend()
    }

    fun saveState(outState: Bundle) {
        outState.putInt(KEY_MAIN_TAB, selected)
        val layoutManager = libraryList.layoutManager as? LinearLayoutManager
        val firstPos = layoutManager?.findFirstVisibleItemPosition() ?: RecyclerView.NO_POSITION
        if (firstPos != RecyclerView.NO_POSITION) {
            val firstView = layoutManager?.findViewByPosition(firstPos)
            val offset = if (firstView != null) layoutManager.getDecoratedTop(firstView) - libraryList.paddingTop else 0
            outState.putInt(KEY_LIBRARY_POS, firstPos)
            outState.putInt(KEY_LIBRARY_OFFSET, offset)
        } else if (pendingLibraryPos != RecyclerView.NO_POSITION) {
            outState.putInt(KEY_LIBRARY_POS, pendingLibraryPos)
            outState.putInt(KEY_LIBRARY_OFFSET, pendingLibraryOffset)
        }
        outState.putInt(KEY_LIBRARY_APPBAR_OFFSET, pendingLibraryAppBarOffset ?: libraryAppBarOffset)
        outState.putInt(KEY_SETTINGS_SCROLL_Y, pendingSettingsScrollY ?: settingsScroll.scrollY)
        outState.putInt(KEY_SETTINGS_APPBAR_OFFSET, pendingSettingsAppBarOffset ?: settingsAppBarOffset)
    }

    fun restoreState(savedInstanceState: Bundle?) {
        val targetTab = savedInstanceState?.getInt(KEY_MAIN_TAB, R.id.navigation_emulators) ?: R.id.navigation_emulators
        select(targetTab, smooth = false)
        if (savedInstanceState == null) return

        val savedLibPos = savedInstanceState.getInt(KEY_LIBRARY_POS, RecyclerView.NO_POSITION)
        val savedLibOffset = savedInstanceState.getInt(KEY_LIBRARY_OFFSET, 0)
        val savedLibAppBar = savedInstanceState.getInt(KEY_LIBRARY_APPBAR_OFFSET, 0)
        if (savedLibPos != RecyclerView.NO_POSITION || savedLibAppBar < 0) {
            pendingLibraryPos = savedLibPos
            pendingLibraryOffset = savedLibOffset
            pendingLibraryAppBarOffset = savedLibAppBar
            if (savedLibPos != RecyclerView.NO_POSITION) {
                (libraryList.layoutManager as? LinearLayoutManager)?.scrollToPositionWithOffset(savedLibPos, savedLibOffset)
            }
            if (savedLibAppBar < 0) {
                library.appBar.setExpanded(false, false)
            }
            restoreOnPreDraw(libraryList) {
                if (libraryList.height <= 0 || library.appBar.totalScrollRange <= 0) return@restoreOnPreDraw false
                if (savedLibAppBar < 0) {
                    applyAppBarOffset(library.appBar, savedLibAppBar)
                }
                val scrolled = libraryList.canScrollVertically(-1)
                library.appBar.setLifted(scrolled)
                if (scrolled) fab.shrink() else fab.extend()
                pendingLibraryPos = RecyclerView.NO_POSITION
                pendingLibraryAppBarOffset = null
                true
            }
        }

        val savedSettingsY = savedInstanceState.getInt(KEY_SETTINGS_SCROLL_Y, 0)
        val savedSettingsAppBar = savedInstanceState.getInt(KEY_SETTINGS_APPBAR_OFFSET, 0)
        if (savedSettingsY > 0 || savedSettingsAppBar < 0) {
            pendingSettingsScrollY = savedSettingsY
            pendingSettingsAppBarOffset = savedSettingsAppBar
            if (savedSettingsAppBar < 0) {
                settings.appBar.setExpanded(false, false)
            }
            restoreOnPreDraw(settingsScroll) {
                val child = settingsScroll.getChildAt(0)
                if (child == null || child.height <= 0 || settingsScroll.height <= 0 || settings.appBar.totalScrollRange <= 0) {
                    return@restoreOnPreDraw false
                }
                if (savedSettingsAppBar < 0) {
                    applyAppBarOffset(settings.appBar, savedSettingsAppBar)
                }
                val maxScroll = (child.height - settingsScroll.height).coerceAtLeast(0)
                settingsScroll.scrollTo(0, savedSettingsY.coerceIn(0, maxScroll))
                settings.appBar.setLifted(settingsScroll.canScrollVertically(-1))
                pendingSettingsScrollY = null
                pendingSettingsAppBarOffset = null
                true
            }
        }
    }

    private fun applyAppBarOffset(appBar: AppBarLayout, offset: Int) {
        val behavior = (appBar.layoutParams as? CoordinatorLayout.LayoutParams)?.behavior as? AppBarLayout.Behavior
        val clamped = offset.coerceIn(-appBar.totalScrollRange, 0)
        if (behavior != null && behavior.topAndBottomOffset != clamped) {
            behavior.topAndBottomOffset = clamped
        }
    }

    private fun restoreOnPreDraw(view: View, apply: () -> Boolean) {
        view.viewTreeObserver.addOnPreDrawListener(object : ViewTreeObserver.OnPreDrawListener {
            override fun onPreDraw(): Boolean {
                if (!apply()) return true
                val vto = view.viewTreeObserver
                if (vto.isAlive) vto.removeOnPreDrawListener(this)
                return true
            }
        })
    }

    private fun destination(activity: AppCompatActivity, title: String, appBarId: Int, scrollId: Int): Destination {
        val view = activity.layoutInflater.inflate(R.layout.main_destination, pager, false)
        val scaffold = view.findViewById<CoordinatorLayout>(R.id.destination_scaffold).apply {
            id = View.NO_ID
        }
        val appBar = view.findViewById<AppBarLayout>(R.id.destination_app_bar).apply {
            id = appBarId
        }
        view.findViewById<CollapsingToolbarLayout>(R.id.destination_title).apply {
            this.title = title
            // Let Material animate the status-bar scrim together with the toolbar scrim.
            statusBarScrim = contentScrim?.constantState?.newDrawable()
            id = View.NO_ID
        }
        view.findViewById<View>(R.id.destination_scroll).id = scrollId
        val content = view.findViewById<LinearLayout>(R.id.destination_content).apply {
            id = View.NO_ID
        }
        return Destination(view, scaffold, appBar, content)
    }

    fun select(tab: Int, smooth: Boolean = true) {
        val targetTab = if (tab == R.id.navigation_settings) R.id.navigation_settings else R.id.navigation_emulators
        val targetPos = positionForTab(targetTab)
        val changed = selected != targetTab
        selected = targetTab
        syncingNav = true
        if (navigation.selectedItemId != targetTab) navigation.selectedItemId = targetTab
        syncingNav = false
        val willSlide = smooth && pager.currentItem != targetPos
        if (pager.currentItem != targetPos) pager.setCurrentItem(targetPos, smooth)
        if (changed) onTabSelected?.invoke()
        if (!willSlide) {
            val settleChanged = settledTab != selected
            settledTab = selected
            if (isLibraryVisible) ensureFabVisible()
            if (settleChanged) onTabSettled?.invoke()
        }
    }

    private companion object {
        const val KEY_MAIN_TAB = "mainTab"
        const val KEY_LIBRARY_POS = "libraryPos"
        const val KEY_LIBRARY_OFFSET = "libraryOffset"
        const val KEY_LIBRARY_APPBAR_OFFSET = "libraryAppBarOffset"
        const val KEY_SETTINGS_SCROLL_Y = "settingsScrollY"
        const val KEY_SETTINGS_APPBAR_OFFSET = "settingsAppBarOffset"
    }
}
