// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.ui.res.stringResource
import android.os.Build
import android.os.Bundle
import android.util.Log
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.BackHandler
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.animation.slideOutVertically
import androidx.compose.animation.togetherWith
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsFocusedAsState
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollDispatcher
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.Velocity
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.repeatOnLifecycle
import com.kyant.backdrop.Backdrop
import com.kyant.backdrop.backdrops.layerBackdrop
import com.kyant.backdrop.backdrops.rememberLayerBackdrop
import com.kyant.backdrop.catalog.components.LiquidBottomTab
import com.kyant.backdrop.catalog.components.LiquidBottomTabs
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlin.time.Duration.Companion.milliseconds
import kotlin.time.TimeMark
import kotlin.time.TimeSource

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            splashScreen.setOnExitAnimationListener { it.remove() }
        }
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.light(android.graphics.Color.TRANSPARENT, 0xFF252D31.toInt()),
            navigationBarStyle = SystemBarStyle.light(android.graphics.Color.TRANSPARENT, 0xFF252D31.toInt()),
        )
        setContent { IsolView(lifecycle) }
    }
}

private val Background = Color(0xFFF4F7F6)
private val SurfaceColor = Color.White
private val Border = Color(0xFFD8E2DF)
private val Ink = Color(0xFF192B28)
private val Muted = Color(0xFF4D625E)
private val Mint = Color(0xFF16634D)
private val MintSurface = Color(0xFFD7EFE5)
private val Amber = Color(0xFF7C4C12)
private val Rose = Color(0xFF9D344F)
private val Outline = Color(0xFF6F827C)
private val LayoutColors = lightColorScheme(
    primary = Mint, onPrimary = Color.White, primaryContainer = MintSurface, onPrimaryContainer = Ink,
    secondary = Mint, onSecondary = Color.White, secondaryContainer = MintSurface, onSecondaryContainer = Ink,
    background = Background, onBackground = Ink, surface = SurfaceColor, onSurface = Ink,
    surfaceVariant = Color(0xFFE5EEEB), onSurfaceVariant = Muted, surfaceTint = Mint,
    surfaceContainerLow = Color(0xFFF8FAF9), surfaceContainer = Color(0xFFEDF3F0),
    surfaceContainerHigh = Color(0xFFE6EFEB), surfaceContainerHighest = Color(0xFFDDE9E4),
    outline = Outline, outlineVariant = Border, error = Rose, onError = Color.White,
)
private val Panel = RoundedCornerShape(22.dp)

private enum class Tab(val label: Int, val icon: Glyph) {
    Home(R.string.iv_home, Glyph.Home), Views(R.string.iv_views, Glyph.Grid), Diagnostics(R.string.iv_diagnostics, Glyph.Pulse)
}

private enum class Glyph { Home, Cube, Grid, Pulse, Arrow, Add }

private data class EditorSession(val plan: AssemblyPlan, val isNew: Boolean, val duplicate: Boolean = false)
private data class InitialPlans(val store: AssemblyPlanStore, val plans: List<AssemblyPlan>, val selected: String?)

// A readback or an app toggle must never restart a navigation transition.
private data class Page(val detailId: String?, val editor: EditorSession?) {
    val depth get() = when {
        editor != null -> 2
        detailId != null -> 1
        else -> 0
    }
}

// Exiting content can still be visible behind the incoming page during a crossfade.
internal fun Modifier.activePage(active: Boolean): Modifier = if (active) this else
    clearAndSetSemantics {}.pointerInput(Unit) {
        awaitPointerEventScope {
            while (true) {
                awaitPointerEvent(PointerEventPass.Initial).changes.forEach { it.consume() }
            }
        }
    }

@Composable
private fun IsolView(lifecycle: Lifecycle) {
    MaterialTheme(colorScheme = LayoutColors) {
        val context = LocalContext.current
        val packageManager = context.packageManager
        val loaded by produceState<Result<InitialPlans>?>(null, context) {
            value = withContext(Dispatchers.IO) {
                runCatching {
                    val store = AssemblyPlanStore(context)
                    InitialPlans(store, store.loadAll(), store.getSelectedId())
                }
            }
        }
        val initial = loaded?.getOrNull()
        if (initial == null) {
            Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                Text(loaded?.exceptionOrNull()?.message ?: stringResource(R.string.iv_loading_views))
            }
            return@MaterialTheme
        }
        val planStore = initial.store
        var plans by remember { mutableStateOf(initial.plans) }
        var selectedPlanId by rememberSaveable {
            mutableStateOf(plans.firstOrNull { it.id == initial.selected }?.id ?: plans.first().id)
        }
        val selectedPlan = remember(plans, selectedPlanId) {
            plans.firstOrNull { it.id == selectedPlanId } ?: plans.first()
        }

        val pager = rememberPagerState { Tab.entries.size }
        val tab = Tab.entries[pager.targetPage]
        var showDetails by rememberSaveable { mutableStateOf(false) }
        var editorSession by remember { mutableStateOf<EditorSession?>(null) }
        var jsonDialogPlan by remember { mutableStateOf<AssemblyPlan?>(null) }
        var confirmUmount by remember { mutableStateOf(false) }
        var confirmDeletePlan by remember { mutableStateOf<AssemblyPlan?>(null) }
        var saveBanner by remember { mutableStateOf<String?>(null) }
        var executionReport by remember { mutableStateOf<PlanExecutionReport?>(null) }

        var data by remember { mutableStateOf<DeviceSnapshot?>(null) }
        val scope = rememberCoroutineScope()
        val deviceAccess = remember { Mutex() }
        var busy by remember { mutableStateOf(false) }

        // Fallback UID resolution via PackageManager when packages.list is not yet read
        val pmFallbackUids by produceState(emptyMap<String, Long>(), plans) {
            value = withContext(Dispatchers.IO) {
                buildMap {
                    for (t in plans.flatMap { it.policy.targets }.distinct()) {
                        runCatching { packageManager.getPackageUid(t.packageName, 0).toLong() }
                            .getOrNull()?.let { put(t.packageName, it) }
                    }
                }
            }
        }

        val evaluation = remember(selectedPlan, data, pmFallbackUids) {
            PlanStateMachine.evaluate(selectedPlan, data, pmFallbackUids)
        }

        suspend fun refreshDeviceStateLocked(): DeviceSnapshot =
            RootDeviceSource.read().also { data = it }

        fun triggerUnifiedReadback() {
            scope.launch {
                deviceAccess.withLock {
                    refreshDeviceStateLocked()
                }
            }
        }

        // §5 Unified foreground & startup readback loop
        LaunchedEffect(lifecycle) {
            lifecycle.repeatOnLifecycle(Lifecycle.State.RESUMED) {
                while (true) {
                    val latest = deviceAccess.withLock { refreshDeviceStateLocked() }
                    delay(if (latest.status is DeviceRead.Unavailable) 20_000L else 5_000L)
                }
            }
        }

        suspend fun persistPlanLocally(plan: AssemblyPlan, bannerMessage: String) {
            val (saved, refreshed) = withContext(Dispatchers.IO) {
                val stored = planStore.save(plan)
                planStore.setSelectedId(stored.id)
                stored to planStore.loadAll()
            }
            plans = refreshed
            if (saved.id != selectedPlanId) executionReport = null
            selectedPlanId = saved.id
            showDetails = tab == Tab.Views
            editorSession = null
            jsonDialogPlan = null
            saveBanner = bannerMessage
            // §5: Re-read device truth immediately after local save without touching kernel
            triggerUnifiedReadback()
        }

        fun runMount() {
            if (busy) return
            val targetPlan = selectedPlan
            saveBanner = null
            busy = true
            scope.launch {
                try {
                    deviceAccess.withLock {
                        val (_, latestSnapshot) = PlanExecutor.executeMount(targetPlan, persistPrepared = { prepared ->
                            val stored = withContext(Dispatchers.IO) { planStore.save(prepared) }
                            plans = plans.map { if (it.id == stored.id) stored else it }
                        }) { progress ->
                            executionReport = progress
                        }
                        data = latestSnapshot
                    }
                } finally {
                    busy = false
                }
            }
        }

        fun runUmount(clearDelta: Boolean) {
            if (busy) return
            val targetPlan = selectedPlan
            confirmUmount = false
            saveBanner = null
            busy = true
            scope.launch {
                try {
                    deviceAccess.withLock {
                        val (_, latestSnapshot) = PlanExecutor.executeUmount(targetPlan, clearDelta) { progress ->
                            executionReport = progress
                        }
                        data = latestSnapshot
                    }
                } finally {
                    busy = false
                }
            }
        }

        val knownDeviceUids = pmFallbackUids +
            (data?.packageUids as? DeviceRead.Available)?.data.orEmpty()

        val uidOwners = remember(plans, data, knownDeviceUids) {
            buildMap<Long, String> {
                plans.forEach { plan ->
                    plan.policy.targets.forEach { target ->
                        knownDeviceUids[target.packageName]?.let { put(it, plan.id) }
                    }
                }
                val snapshot = data
                val owners = snapshot?.holders.orEmpty().entries.associate { it.value to it.key }
                if (snapshot?.namedViews != null) {
                    (snapshot.status as? DeviceRead.Available)?.data?.bindings?.forEach {
                        put(it.uid, owners[it.view.namespaceInode] ?: appText(R.string.iv_other_active))
                    }
                }
            }
        }

        if (confirmUmount) {
            UmountConfirmDialog(
                plan = selectedPlan,
                namedMode = data?.namedViews != null,
                onDismiss = { confirmUmount = false },
                onConfirm = ::runUmount,
            )
        }

        jsonDialogPlan?.let { target ->
            PlanJsonDialog(
                initialPlan = target,
                onDismiss = { jsonDialogPlan = null },
                onSaveImported = { imported ->
                    scope.launch {
                        try {
                            require(imported.id == target.id || plans.none { it.id == imported.id }) {
                                appText(R.string.iv_import_conflict)
                            }
                            validateOwnership(imported, plans, knownDeviceUids, uidOwners)
                            persistPlanLocally(imported, appText(R.string.iv_saved, imported.name))
                        } catch (e: kotlinx.coroutines.CancellationException) {
                            throw e
                        } catch (e: Exception) {
                            jsonDialogPlan = null
                            saveBanner = appText(R.string.iv_save_failed, e.message)
                        }
                    }
                },
            )
        }

        confirmDeletePlan?.let { target ->
            AlertDialog(
                onDismissRequest = { confirmDeletePlan = null },
                title = { Text(stringResource(R.string.iv_delete_local)) },
                text = {
                    Text(stringResource(R.string.iv_delete_prompt, target.id))
                },
                confirmButton = {
                    Button(
                        colors = ButtonDefaults.buttonColors(containerColor = Rose),
                        onClick = {
                            confirmDeletePlan = null
                            scope.launch {
                                val remaining = withContext(Dispatchers.IO) {
                                    planStore.delete(target.id)
                                    planStore.loadAll().also { planStore.setSelectedId(it.first().id) }
                                }
                                plans = remaining
                                showDetails = false
                                executionReport = null
                                selectedPlanId = remaining.first().id
                                saveBanner = null
                                triggerUnifiedReadback()
                            }
                        },
                    ) { Text(stringResource(R.string.iv_delete)) }
                },
                dismissButton = {
                    TextButton(onClick = { confirmDeletePlan = null }) { Text(stringResource(R.string.iv_cancel)) }
                },
            )
        }

        fun selectTab(target: Tab) {
            if (showDetails || editorSession != null) return
            scope.launch { pager.animateScrollToPage(target.ordinal, animationSpec = tween(280)) }
        }

        fun goBack() {
            when {
                editorSession != null -> editorSession = null
                showDetails -> showDetails = false
                else -> selectTab(Tab.Home)
            }
        }
        BackHandler(editorSession != null || showDetails || tab != Tab.Home) { goBack() }

        var showSplash by rememberSaveable { mutableStateOf(true) }
        val glass = Build.VERSION.SDK_INT >= 31
        val backdrop = rememberLayerBackdrop()
        var dockHeight by remember { mutableIntStateOf(0) }
        val density = LocalDensity.current

        val page = Page(selectedPlanId.takeIf { showDetails }, editorSession)
        val pageStates = rememberSaveableStateHolder()
        Scaffold(containerColor = Background) { insets ->
            Box(Modifier.fillMaxSize()) {
                val capture = if (glass) Modifier.layerBackdrop(backdrop).background(Background) else Modifier
                val bottomSpace = maxOf(insets.calculateBottomPadding(), with(density) { dockHeight.toDp() })
                // Anchor to the visible dock, excluding any top cutout in its measured height.
                val createBottom = insets.calculateBottomPadding() + 8.dp + 64.dp + 24.dp
                val body = Modifier.fillMaxSize().padding(
                    start = insets.calculateStartPadding(LocalLayoutDirection.current),
                    top = insets.calculateTopPadding(),
                    end = insets.calculateEndPadding(LocalLayoutDirection.current),
                ).consumeWindowInsets(insets).then(capture)

                AnimatedContent(
                    targetState = page,
                    modifier = body,
                    transitionSpec = {
                        if (initialState.depth == targetState.depth) {
                            fadeIn(tween(150, delayMillis = 30)) togetherWith fadeOut(tween(125))
                        } else {
                            val direction = if (targetState.depth > initialState.depth) 1 else -1
                            (slideInHorizontally(tween(260)) { direction * it / 7 } + fadeIn(tween(195))) togetherWith
                                (slideOutHorizontally(tween(215)) { -direction * it / 10 } + fadeOut(tween(145)))
                        }
                    },
                    label = stringResource(R.string.iv_navigation),
                ) { shown ->
                    val pageModifier = Modifier.fillMaxSize().activePage(shown == page)
                    val activeEditor = shown.editor
                    if (activeEditor != null) {
                        PlanEditorScreen(
                            initialPlan = activeEditor.plan,
                            isNewPlan = activeEditor.isNew,
                            existingIds = plans.map { it.id }.toSet(),
                            devicePackageUids = knownDeviceUids,
                            uidOwners = uidOwners,
                            modifier = pageModifier,
                            bottomPadding = insets.calculateBottomPadding(),
                            onCancel = { editorSession = null },
                            onSave = { updated, draft, ovDrafts, ovChanged, nodeDrafts ->
                                validateOwnership(updated, plans, knownDeviceUids, uidOwners)
                                val prepared = BaselineRepository.prepare(
                                    updated,
                                    draft,
                                    activeEditor.duplicate,
                                    overrideDrafts = ovDrafts,
                                    overridesChanged = ovChanged,
                                    nodeDrafts = nodeDrafts,
                                )
                                persistPlanLocally(prepared, appText(R.string.iv_saved, prepared.name))
                            },
                        )
                    } else if (shown.detailId != null) {
                        pageStates.SaveableStateProvider("view/${shown.detailId}") {
                            Screen(pageModifier, insets.calculateBottomPadding(), home = false) {
                                planDashboardItems(
                                    plans = plans,
                                    selectedPlan = selectedPlan,
                                    evaluation = evaluation,
                                    viewMountPoints = data?.hostFacts?.viewMountPoints.orEmpty(),
                                    viewTelemetry = data?.hostFacts?.viewTelemetry.orEmpty(),
                                    report = executionReport,
                                    busy = busy,
                                    saveBanner = saveBanner,
                                    onDismissBanner = { saveBanner = null },
                                    onDuplicatePlan = { src ->
                                        val nextId = AssemblyPlanIds.nextId(plans.map { it.id }.toSet(), "${src.id}_copy")
                                        editorSession = EditorSession(
                                            plan = src.duplicateAs(nextId),
                                            duplicate = true,
                                            isNew = true,
                                        )
                                    },
                                    onEditPlan = { target ->
                                        editorSession = EditorSession(plan = target, isNew = false)
                                    },
                                    onOpenJsonDialog = { target -> jsonDialogPlan = target },
                                    onDeletePlan = { target ->
                                        if (data?.holders?.containsKey(target.id) == true ||
                                            data?.namedViews?.containsKey(target.id) == true
                                        ) saveBanner = appText(R.string.iv_unmount_first)
                                        else confirmDeletePlan = target
                                    },
                                    onRefreshReadback = ::triggerUnifiedReadback,
                                    onRequestMount = ::runMount,
                                    onRequestUmount = { confirmUmount = true },
                                    onDismissReport = { executionReport = null },
                                )
                            }
                        }
                    } else {
                        // Only root pages participate in horizontal swipes. Nested screens
                        // retain their own scroll positions and get the full available height.
                        HorizontalPager(
                            state = pager,
                            modifier = pageModifier,
                            key = { Tab.entries[it].name },
                            userScrollEnabled = page.depth == 0,
                        ) { index ->
                            val root = Tab.entries[index]
                            pageStates.SaveableStateProvider(root.name) {
                                Screen(
                                    Modifier.fillMaxSize(),
                                    bottomSpace = if (root == Tab.Views) createBottom + 56.dp else bottomSpace,
                                    home = root == Tab.Home,
                                    extraTopPadding = if (root == Tab.Home) 0.dp else 32.dp,
                                ) {
                                    val snapshot = data
                                    when (root) {
                                        Tab.Home -> {
                                            item("home-title") {
                                                // Reserve 12.dp each for list padding and the gap before the card.
                                                val titleHeight = 156.dp - insets.calculateTopPadding() - 24.dp
                                                Box(
                                                    Modifier.fillMaxWidth().heightIn(min = titleHeight.coerceAtLeast(0.dp)),
                                                    contentAlignment = Alignment.BottomStart,
                                                ) {
                                                    Text(
                                                        "IsolView",
                                                        modifier = Modifier.padding(start = 14.dp, bottom = 4.dp),
                                                        color = Ink, fontSize = 32.sp, fontWeight = FontWeight.SemiBold,
                                                    )
                                                }
                                            }
                                            homeItems(snapshot)
                                        }
                                        Tab.Views -> {
                                            item {
                                                Text(stringResource(R.string.iv_views), color = Ink, fontSize = 30.sp, fontWeight = FontWeight.Bold)
                                            }
                                            items(plans, key = { it.id }) { plan ->
                                                val state = if (plan.id == selectedPlanId) evaluation else
                                                    PlanStateMachine.evaluate(plan, snapshot, pmFallbackUids)
                                                SavedViewCard(
                                                    plan = plan,
                                                    state = state,
                                                    enabled = !busy || plan.id == selectedPlanId,
                                                ) {
                                                    if (pager.isScrollInProgress || pager.currentPage != Tab.Views.ordinal) return@SavedViewCard
                                                    if (selectedPlanId != plan.id) {
                                                        selectedPlanId = plan.id
                                                        scope.launch(Dispatchers.IO) { planStore.setSelectedId(plan.id) }
                                                        executionReport = null
                                                        saveBanner = null
                                                    }
                                                    showDetails = true
                                                }
                                            }
                                        }
                                        Tab.Diagnostics -> if (snapshot != null) {
                                            diagnosticsPage(snapshot)
                                        } else {
                                            item { CardPanel { Text(stringResource(R.string.iv_device_loading)) } }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                val showCreate = page.depth == 0 && tab == Tab.Views
                AnimatedVisibility(
                    visible = showCreate,
                    modifier = Modifier.align(Alignment.BottomEnd).padding(
                        end = insets.calculateEndPadding(LocalLayoutDirection.current) + 22.dp,
                        bottom = createBottom,
                    ),
                    enter = fadeIn(tween(180)) + slideInVertically(tween(200)) { it / 2 },
                    exit = fadeOut(tween(120)) + slideOutVertically(tween(150)) { it / 2 },
                ) {
                    Surface(
                        onClick = {
                            val id = AssemblyPlanIds.nextId(plans.map { it.id }.toSet(), "plan")
                            editorSession = EditorSession(AssemblyPlanDefaults.createBlank(id, appText(R.string.iv_new_view)), true)
                        },
                        enabled = showCreate && !busy && !pager.isScrollInProgress,
                        modifier = Modifier.size(56.dp),
                        shape = RoundedCornerShape(16.dp),
                        color = MintSurface,
                        shadowElevation = 1.dp,
                    ) {
                        Box(contentAlignment = Alignment.Center) { IconMark(Glyph.Add, Mint, appText(R.string.iv_new_view)) }
                    }
                }

                AnimatedVisibility(
                    visible = page.depth == 0,
                    modifier = Modifier.align(Alignment.BottomCenter),
                    enter = slideInVertically(tween(245)) { it } + fadeIn(tween(180)),
                    exit = slideOutVertically(tween(195)) { it } + fadeOut(tween(140)),
                ) {
                    Dock(
                        tab = tab,
                        backdrop = backdrop.takeIf { glass },
                        modifier = Modifier.activePage(page.depth == 0).onSizeChanged { dockHeight = it.height },
                        onSelect = ::selectTab,
                    )
                }

                if (showSplash) {
                    IsolViewSplashOverlay(
                        backgroundColor = Background,
                        onFinished = { showSplash = false },
                    )
                }
            }
        }
    }
}

@Composable
private fun SavedViewCard(
    plan: AssemblyPlan,
    state: PlanRuntimeEvaluation,
    enabled: Boolean,
    onOpen: () -> Unit,
) {
    val (label, tint) = when (state) {
        is PlanRuntimeEvaluation.MountedMatched -> stringResource(R.string.iv_mounted) to Mint
        is PlanRuntimeEvaluation.MountedDrift -> stringResource(R.string.iv_drift) to Amber
        is PlanRuntimeEvaluation.Unmounted -> stringResource(R.string.iv_unmounted) to Muted
        is PlanRuntimeEvaluation.Unavailable -> stringResource(R.string.iv_not_ready) to Rose
        is PlanRuntimeEvaluation.Loading -> stringResource(R.string.iv_loading) to Muted
    }
    Column(
        Modifier.fillMaxWidth().clip(Panel).background(SurfaceColor).border(1.dp, Border, Panel)
            .clickable(enabled = enabled, role = Role.Button, onClick = onOpen),
    ) {
        Row(
            Modifier.fillMaxWidth().padding(18.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Box(Modifier.size(44.dp).background(MintSurface, RoundedCornerShape(14.dp)), contentAlignment = Alignment.Center) {
                IconMark(Glyph.Cube, Mint)
            }
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(3.dp)) {
                Text(plan.name, color = Ink, fontSize = 18.sp, fontWeight = FontWeight.Bold)
                Text(plan.id, color = Muted, fontSize = 12.sp, fontFamily = FontFamily.Monospace)
            }
            Tag(label, tint)
            IconMark(Glyph.Arrow, Muted)
        }
        HorizontalDivider(Modifier.padding(horizontal = 18.dp), color = Border)
        Text(
            stringResource(R.string.iv_counts, plan.policy.targets.size, plan.mounts.physicalInstances.size, if (plan.mounts.mntinfo.startsWith("/data/isolation/profiles/${plan.id}/")) stringResource(R.string.iv_private_baseline) else stringResource(R.string.iv_file_baseline)),
            Modifier.padding(horizontal = 18.dp, vertical = 14.dp),
            color = Muted, fontSize = 13.sp,
        )
    }
}

// The first list or page that moves owns the drag through reversals and release.
internal class AppListScrollBoundary(
    private val scrollPage: (Offset, NestedScrollSource) -> Offset,
    private val flingPage: suspend (Velocity) -> Unit,
) : NestedScrollConnection {
    private enum class Owner { Undecided, List, Page }
    private var owner = Owner.List
    private var startedAtTop = false
    private var startedAtBottom = false
    private var lastListScroll: TimeMark? = null
    private var lastScrollTowardTop = false
    private var pageScale = 1f

    fun beginGesture(atTop: Boolean, atBottom: Boolean) {
        startedAtTop = atTop
        startedAtBottom = atBottom
        // Lock the resistance for the whole drag, including reversals and release.
        val recent = lastListScroll?.elapsedNow()?.let { it <= 500.milliseconds } == true
        val reachedEdge = if (lastScrollTowardTop) atTop && !atBottom else atBottom && !atTop
        pageScale = if (reachedEdge && recent) 0.30f else 1f
        owner = if (atTop || atBottom) Owner.Undecided else Owner.List
    }

    override fun onPreScroll(available: Offset, source: NestedScrollSource): Offset {
        if (source != NestedScrollSource.UserInput || available.y == 0f) return Offset.Zero
        if (owner == Owner.Undecided) {
            val outward = if (available.y > 0f) startedAtTop else startedAtBottom
            if (!outward) owner = Owner.List
        }
        if (owner == Owner.List) return Offset.Zero

        // Forward directly to ancestors before the inner list can consume a reversal.
        val vertical = Offset(0f, available.y)
        if (scrollPage(vertical * pageScale, source).y != 0f) {
            owner = Owner.Page
            lastListScroll = null
        }
        // Do not feed unconsumed motion back to the list at the page's own edge.
        return vertical
    }

    override fun onPostScroll(consumed: Offset, available: Offset, source: NestedScrollSource): Offset {
        // Include inertial scrolling, but don't restart the timer while pushing against the edge.
        if (owner == Owner.List && consumed.y != 0f) {
            lastScrollTowardTop = consumed.y > 0f
            lastListScroll = TimeSource.Monotonic.markNow()
        }
        return Offset(0f, available.y)
    }

    override suspend fun onPreFling(available: Velocity): Velocity {
        if (owner != Owner.Page || available.y == 0f) return Velocity.Zero
        val vertical = Velocity(0f, available.y)
        flingPage(Velocity(0f, vertical.y * pageScale))
        return vertical
    }

    override suspend fun onPostFling(consumed: Velocity, available: Velocity): Velocity =
        Velocity(0f, available.y)
}

@Composable
internal fun ExpandableSection(
    title: String,
    expanded: Boolean,
    onToggle: () -> Unit,
    interactionSource: MutableInteractionSource? = null,
    headerPadding: PaddingValues = PaddingValues(vertical = 4.dp),
    heading: @Composable RowScope.() -> Unit = {
        Text(title, Modifier.weight(1f), color = Ink, fontWeight = FontWeight.SemiBold, fontSize = 14.sp)
    },
    content: @Composable () -> Unit,
) {
    val angle by animateFloatAsState(if (expanded) -90f else 90f, label = appText(R.string.iv_arrow, title))
    val action = if (expanded) stringResource(R.string.iv_collapse) else stringResource(R.string.iv_expand)
    Column(Modifier.fillMaxWidth()) {
        Row(
            Modifier.fillMaxWidth()
                .semantics { stateDescription = if (expanded) appText(R.string.iv_expanded) else appText(R.string.iv_collapsed) }
                .clickable(
                    interactionSource = interactionSource,
                    indication = null,
                    role = Role.Button,
                    onClickLabel = action + title,
                    onClick = onToggle,
                )
                .padding(headerPadding),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            heading()
            Text(action, color = Mint, fontSize = 13.sp)
            Box(Modifier.rotate(angle)) { IconMark(Glyph.Arrow, Mint) }
        }
        AnimatedVisibility(visible = expanded) { content() }
    }
}

@Composable
internal fun EditorAppList(
    apps: ManagedApps,
    available: List<ManagedApp>,
    listState: LazyListState,
    selected: Set<String>,
    onToggle: (String, Boolean) -> Unit,
) {
    var sortOrder by remember { mutableStateOf(selected) }
    LaunchedEffect(selected) {
        if (sortOrder != selected) delay(180)
        sortOrder = selected
    }
    var expanded by rememberSaveable { mutableStateOf(false) }
    val focus = LocalFocusManager.current
    val pageDispatcher = remember(listState) { NestedScrollDispatcher() }
    val scrollBoundary = remember(pageDispatcher) {
        AppListScrollBoundary(
            scrollPage = { delta, source ->
                pageDispatcher.dispatchPostScroll(Offset.Zero, delta, source)
            },
            flingPage = { velocity ->
                pageDispatcher.dispatchPostFling(Velocity.Zero, velocity)
            },
        )
    }
    val headerInteractions = remember { MutableInteractionSource() }
    val pressed by headerInteractions.collectIsPressedAsState()
    val focused by headerInteractions.collectIsFocusedAsState()
    val highlight by animateFloatAsState(
        targetValue = if (pressed) 0.06f else 0f,
        animationSpec = tween(if (pressed) 60 else 160),
        label = stringResource(R.string.iv_apps_press),
    )
    Column(
        Modifier.fillMaxWidth().clip(Panel).background(SurfaceColor)
            .border(1.dp, if (focused) Mint else Border, Panel)
            .drawWithContent {
                drawContent()
                if (highlight > 0f) drawRect(Mint, alpha = highlight)
            },
    ) {
        ExpandableSection(
            title = stringResource(R.string.iv_manage),
            expanded = expanded,
            onToggle = {
                if (expanded) focus.clearFocus()
                expanded = !expanded
            },
            interactionSource = headerInteractions,
            headerPadding = PaddingValues(horizontal = 18.dp, vertical = 15.dp),
            heading = {
                Section(stringResource(R.string.iv_manage))
                Tag(selected.size.toString(), Mint)
                Spacer(Modifier.weight(1f))
            },
        ) {
            Column(
                Modifier.fillMaxWidth().padding(start = 16.dp, end = 16.dp, bottom = 16.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                Text(stringResource(R.string.iv_apply_next), color = Muted, fontSize = 13.sp)
                OutlinedTextField(
                    apps.query, apps.changeQuery, Modifier.fillMaxWidth(),
                    label = { Text(stringResource(R.string.iv_search)) }, singleLine = true,
                    shape = RoundedCornerShape(14.dp),
                )
                LazyColumn(
                    Modifier.fillMaxWidth().heightIn(max = 420.dp)
                        .pointerInput(listState) {
                            awaitEachGesture {
                                awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
                                scrollBoundary.beginGesture(
                                    atTop = !listState.canScrollBackward,
                                    atBottom = !listState.canScrollForward,
                                )
                            }
                        }
                        .nestedScroll(scrollBoundary, pageDispatcher),
                    state = listState,
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    managedAppItems(apps, available, selected, sortOrder, onToggle)
                }
            }
        }
    }
}

private fun androidx.compose.foundation.lazy.LazyListScope.diagnosticsPage(snapshot: DeviceSnapshot) {
    item { Heading(stringResource(R.string.iv_kernel_status), stringResource(R.string.iv_diagnostics), stringResource(R.string.iv_live_status)) }
    when (val result = snapshot.status) {
        is DeviceRead.Unavailable -> item { ReadError(result.reason) }
        is DeviceRead.Available -> {
            val status = result.data
            item {
                CardPanel {
                    Fact(stringResource(R.string.iv_policy_count), status.configTargets.toString())
                    Fact(stringResource(R.string.iv_registered_views), status.views.count { it.registered }.toString())
                    Fact(stringResource(R.string.iv_referenced_views), status.views.count { it.mountRefs > 0 }.toString())
                    Fact(stringResource(R.string.iv_bind_count), status.bindings.size.toString())
                    if (snapshot.namedViews == null) {
                        Fact(stringResource(R.string.iv_difference), status.unboundTargetCount.toString())
                    } else {
                        Fact(stringResource(R.string.iv_definitions), snapshot.namedViews.size.toString())
                        Fact(stringResource(R.string.iv_holders), snapshot.holders.size.toString())
                    }
                    Fact(stringResource(R.string.iv_config_bytes), status.configBytes.toString())
                    Fact(stringResource(R.string.iv_baseline_count), status.configBaseline.toString())
                    Fact("UTS", if (status.utsAvailable) stringResource(R.string.iv_configured) else stringResource(R.string.iv_unset))
                    if (status.utsAvailable) {
                        Text(status.utsRelease, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
                        Text(status.utsVersion, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
                    }
                }
            }
            item { Section(stringResource(R.string.iv_views_count, status.views.size)) }
            items(status.views) { view -> CardPanel { ViewFacts(view) } }
            item { Section(stringResource(R.string.iv_uids, status.bindings.size)) }
            items(status.bindings) { binding -> CardPanel { Fact("UID", binding.uid.toString()); ViewFacts(binding.view) } }
            item { Section(stringResource(R.string.iv_hidden_ids, status.projectIds.size)) }
            items(status.projectIds) { id -> CardPanel { Text(id.toString()) } }
        }
    }
    when (val config = snapshot.config) {
        is DeviceRead.Unavailable -> {
            item { Section(stringResource(R.string.iv_raw_policy)) }
            item { ReadError(config.reason) }
        }
        is DeviceRead.Available -> {
            item { Section(stringResource(R.string.iv_raw_count, config.data.baseline.size)) }
            items(config.data.rawText.lines()) { line ->
                Text(line, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
            }
        }
    }
}

@Composable private fun ReadError(reason: String) { CardPanel { Text(reason, color = Rose) } }

@Composable private fun ViewFacts(view: IsolationView) {
    Fact("ns_inum", view.namespaceInode.toString())
    Fact(stringResource(R.string.iv_registration), if (view.registered) stringResource(R.string.iv_registered) else stringResource(R.string.iv_unregistered))
    Fact(stringResource(R.string.iv_mount_refs), view.mountRefs.toString())
}

@Composable
private fun Screen(
    modifier: Modifier,
    bottomSpace: Dp,
    home: Boolean,
    extraTopPadding: Dp = 0.dp,
    content: androidx.compose.foundation.lazy.LazyListScope.() -> Unit,
) {
    Box(modifier, contentAlignment = Alignment.TopCenter) {
        LazyColumn(
            Modifier.widthIn(max = 640.dp).fillMaxWidth(),
            contentPadding = if (home) PaddingValues(start = 12.dp, top = 12.dp + extraTopPadding, end = 12.dp, bottom = 22.dp + bottomSpace)
                else PaddingValues(start = 22.dp, top = 14.dp + extraTopPadding, end = 22.dp, bottom = 22.dp + bottomSpace),
            verticalArrangement = Arrangement.spacedBy(if (home) 12.dp else 13.dp),
            content = content,
        )
    }
}

@Composable
private fun Heading(kicker: String, title: String, subtitle: String) {
    Column(verticalArrangement = Arrangement.spacedBy(7.dp), modifier = Modifier.padding(vertical = 4.dp)) {
        Text(kicker, color = Mint, fontSize = 12.sp, letterSpacing = 2.sp, fontWeight = FontWeight.Bold)
        Text(title, color = Ink, fontSize = 31.sp, lineHeight = 37.sp, fontWeight = FontWeight.Bold)
        Text(subtitle, color = Muted, fontSize = 14.sp, lineHeight = 21.sp)
    }
}

@Composable private fun Section(title: String) { Text(title, color = Ink, fontWeight = FontWeight.Bold, fontSize = 17.sp) }

@Composable
private fun CardPanel(content: @Composable ColumnScope.() -> Unit) {
    Column(
        Modifier.fillMaxWidth().clip(Panel).background(SurfaceColor).border(1.dp, Border, Panel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
        content = content,
    )
}

@Composable
private fun Fact(label: String, value: String, color: Color = Ink) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(12.dp), verticalAlignment = Alignment.CenterVertically) {
        Text(label, Modifier.weight(1f), color = Muted, fontSize = 14.sp)
        Text(value, color = color, fontSize = 14.sp, fontWeight = FontWeight.SemiBold)
    }
}

@Composable
private fun Tag(text: String, color: Color) {
    Text(
        text,
        Modifier.clip(CircleShape).background(color.copy(alpha = .10f)).padding(horizontal = 9.dp, vertical = 5.dp),
        color = color,
        fontSize = 11.sp,
        lineHeight = 15.sp,
        fontWeight = FontWeight.Medium,
    )
}

@Composable
private fun Dock(tab: Tab, backdrop: Backdrop?, modifier: Modifier, onSelect: (Tab) -> Unit) {
    Box(
        modifier.fillMaxWidth()
            .windowInsetsPadding(WindowInsets.navigationBars.union(WindowInsets.displayCutout))
            .padding(horizontal = 22.dp, vertical = 8.dp),
        contentAlignment = Alignment.Center,
    ) {
        val shell = if (backdrop != null) {
            Modifier.widthIn(max = 256.dp).fillMaxWidth()
        } else Modifier.widthIn(max = 256.dp).fillMaxWidth()
            .background(SurfaceColor, CircleShape).border(1.dp, Border, CircleShape)
        Box(shell) {
            if (backdrop != null) {
                LiquidBottomTabs(
                    selectedTabIndex = { tab.ordinal },
                    onTabSelected = { index ->
                        Log.d("IsolViewNav", "parent received tab selection index=$index tab=${Tab.entries.getOrNull(index)} current=${tab.ordinal}")
                        onSelect(Tab.entries[index])
                    },
                    backdrop = backdrop,
                    tabsCount = Tab.entries.size,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Tab.entries.forEach { item ->
                        LiquidBottomTab(onClick = { onSelect(item) }) {
                            val picked = tab == item
                            val color = if (picked) Mint else Ink.copy(alpha = .88f)
                            IconMark(item.icon, color)
                            Text(
                                stringResource(item.label),
                                color = color,
                                fontSize = 12.sp,
                                lineHeight = 16.sp,
                                fontWeight = if (picked) FontWeight.SemiBold else FontWeight.Normal,
                            )
                        }
                    }
                }
            } else {
                Row(
                    Modifier.fillMaxWidth().height(64.dp).padding(4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Tab.entries.forEach { item ->
                        val picked = tab == item
                        Column(
                            Modifier.weight(1f).fillMaxHeight().clip(CircleShape)
                                .clickable(role = Role.Tab, onClick = { onSelect(item) }),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(2.dp, Alignment.CenterVertically),
                        ) {
                            val color = if (picked) Mint else Ink.copy(alpha = .88f)
                            IconMark(item.icon, color)
                            Text(
                                stringResource(item.label),
                                color = color,
                                fontSize = 12.sp,
                                lineHeight = 16.sp,
                                fontWeight = if (picked) FontWeight.SemiBold else FontWeight.Normal,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun IconMark(icon: Glyph, color: Color, description: String? = null) {
    Canvas(Modifier.size(22.dp).then(if (description == null) Modifier else Modifier.semantics { contentDescription = description })) {
        val u = size.width / 24f
        val w = u * 1.65f
        fun points(vararg xy: Float) {
            val path = Path().apply {
                moveTo(xy[0] * u, xy[1] * u)
                for (i in 2 until xy.size step 2) lineTo(xy[i] * u, xy[i + 1] * u)
            }
            drawPath(path, color, style = Stroke(w, cap = StrokeCap.Round, join = androidx.compose.ui.graphics.StrokeJoin.Round))
        }
        when (icon) {
            Glyph.Home -> {
                points(2f, 10.5f, 12f, 2.5f, 22f, 10.5f)
                points(4.5f, 8.5f, 4.5f, 21f, 9.5f, 21f, 9.5f, 14f, 14.5f, 14f, 14.5f, 21f, 19.5f, 21f, 19.5f, 8.5f)
            }
            Glyph.Cube -> { points(12f, 2f, 21f, 7f, 21f, 17f, 12f, 22f, 3f, 17f, 3f, 7f, 12f, 2f); points(3f, 7f, 12f, 12f, 21f, 7f); points(12f, 12f, 12f, 22f) }
            Glyph.Grid -> for (x in listOf(4f, 14f)) for (y in listOf(4f, 14f)) drawRoundRect(
                color,
                Offset(x * u, y * u),
                Size(6 * u, 6 * u),
                androidx.compose.ui.geometry.CornerRadius(u),
                style = Stroke(w),
            )
            Glyph.Pulse -> points(2f, 13f, 7f, 13f, 10f, 6f, 14f, 19f, 17f, 11f, 22f, 11f)
            Glyph.Add -> {
                points(4f, 12f, 20f, 12f)
                points(12f, 4f, 12f, 20f)
            }
            Glyph.Arrow -> points(9f, 6f, 15f, 12f, 9f, 18f)
        }
    }
}
