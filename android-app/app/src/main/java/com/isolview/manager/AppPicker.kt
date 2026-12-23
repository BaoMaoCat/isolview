// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.util.LruCache
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.selection.toggleable
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.core.graphics.drawable.toBitmap
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

internal data class ManagedApp(
    val packageName: String, val label: String, val uid: Long,
    val searchOnly: Boolean = false,
    val otherView: String? = null,
)

internal fun filterManagedApps(apps: List<ManagedApp>, configured: Set<Long>?, query: String): List<ManagedApp> =
    filterManagedApps(apps, query) { it.uid in configured.orEmpty() }

private fun filterManagedApps(apps: List<ManagedApp>, query: String, selected: (ManagedApp) -> Boolean): List<ManagedApp> {
    val term = query.trim()
    return apps.filter {
        if (term.isEmpty()) !it.searchOnly
        else it.label.contains(term, ignoreCase = true) || it.packageName.contains(term, ignoreCase = true)
    }
        .sortedWith(compareBy<ManagedApp> { !selected(it) }
            .thenBy(String.CASE_INSENSITIVE_ORDER) { it.label }.thenBy { it.packageName })
}

@Suppress("DEPRECATION")
private fun PackageManager.visibleApps(ownPackage: String): List<ManagedApp> =
    getInstalledApplications(0)
        .filter { it.packageName != ownPackage && it.uid >= 0 }
        .map {
            ManagedApp(
                it.packageName, it.loadLabel(this).toString().ifBlank { it.packageName }, it.uid.toLong(),
                searchOnly = it.flags and (ApplicationInfo.FLAG_SYSTEM or ApplicationInfo.FLAG_UPDATED_SYSTEM_APP) != 0,
            )
        }

internal data class ManagedApps(
    val packageManager: PackageManager,
    val icons: LruCache<String, ImageBitmap>,
    val result: Result<List<ManagedApp>>?,
    val query: String,
    val changeQuery: (String) -> Unit,
    val retry: () -> Unit,
)

@Composable
internal fun rememberManagedApps(refresh: Int): ManagedApps {
    val context = LocalContext.current
    val pm = context.packageManager
    var query by rememberSaveable { mutableStateOf("") }
    var retry by remember { mutableIntStateOf(0) }
    val result by produceState<Result<List<ManagedApp>>?>(null, pm, refresh, retry) {
        value = null
        value = withContext(Dispatchers.IO) { runCatching { pm.visibleApps(context.packageName) } }
    }
    val icons = remember(pm, refresh, retry) { LruCache<String, ImageBitmap>(64) }
    return ManagedApps(pm, icons, result, query, { query = it }, { retry++ })
}

internal data class AppSwitchFeedback(
    val viewId: String,
    val packageName: String,
    val requested: Boolean,
    val error: String? = null,
) {
    val pending get() = error == null
    val label get() = error ?: if (requested) "正在添加…" else "正在移除…"
}

@Composable
internal fun rememberEditorApps(
    state: ManagedApps,
    devicePackageUids: Map<String, Long>,
    initialPlan: AssemblyPlan,
    uidOwners: Map<Long, String>,
): List<ManagedApp> = remember(state.result, devicePackageUids, initialPlan, uidOwners) {
    val byPkg = LinkedHashMap<String, ManagedApp>()
    for (app in state.result?.getOrNull().orEmpty()) {
        byPkg[app.packageName] = app.copy(uid = devicePackageUids[app.packageName] ?: app.uid)
    }
    // A UID alone cannot distinguish system apps from user apps.
    for ((pkg, uid) in devicePackageUids) {
        if (pkg !in byPkg && uid >= 10000L) byPkg[pkg] = ManagedApp(pkg, pkg.substringAfterLast('.'), uid, searchOnly = true)
    }
    for (target in initialPlan.policy.targets) {
        val pkg = target.packageName
        if (pkg !in byPkg) byPkg[pkg] = ManagedApp(pkg, pkg.substringAfterLast('.'), devicePackageUids[pkg] ?: -1L, searchOnly = true)
    }
    byPkg.values.map { app ->
        app.copy(otherView = uidOwners[app.uid]?.takeUnless { it == initialPlan.id })
    }
}

internal class EditorAppGroups(apps: List<ManagedApp>) {
    private val byPackage = apps.associateBy { it.packageName }
    private val groups = apps.filter { it.uid >= 0 }.groupBy({ it.uid }, { it.packageName })

    private fun group(pkg: String): List<String> =
        byPackage[pkg]?.let { groups[it.uid] } ?: listOf(pkg)

    fun selected(targets: List<String>): Set<String> = targets.flatMapTo(linkedSetOf(), ::group)

    fun toggle(targets: List<String>, pkg: String, enabled: Boolean): List<String> {
        if (!enabled) return targets - group(pkg).toSet()
        val app = byPackage[pkg] ?: return targets
        if (app.uid < 0 || app.otherView != null) return targets
        return (targets + group(pkg)).distinct()
    }

    fun conflicts(selected: Set<String>) = selected.mapNotNull { byPackage[it] }
        .filter { it.otherView != null }.distinctBy { it.uid }
}

internal fun LazyListScope.managedAppItems(
    state: ManagedApps, apps: List<ManagedApp>, selected: Set<String>, sortOrder: Set<String>,
    onSetEnabled: (String, Boolean) -> Unit,
) {
    if (state.result == null) item { CircularProgressIndicator() }
    if (state.result?.isFailure == true) item { TextButton(onClick = state.retry) { Text(stringResource(R.string.editor_apps_retry)) } }
    val rows = apps.map { app ->
        if (app.searchOnly && app.packageName in selected) app.copy(searchOnly = false) else app
    }
    val visible = filterManagedApps(rows, state.query) { it.packageName in sortOrder }
    if (visible.isEmpty() && state.result?.isSuccess == true) {
        item { Text(if (state.query.isBlank()) stringResource(R.string.editor_apps_empty) else stringResource(R.string.editor_apps_none)) }
    }
    val sharedUids = apps.groupingBy { it.uid }.eachCount().filterValues { it > 1 }.keys
    items(visible, key = { "managed-app-${it.packageName}" }) { app ->
        ManagedAppRow(
            state, app, app.packageName in selected, app.uid >= 0 && app.uid in sharedUids,
            modifier = Modifier.animateItem(
                fadeInSpec = tween(130),
                placementSpec = spring(dampingRatio = Spring.DampingRatioNoBouncy, stiffness = 460f),
                fadeOutSpec = tween(100),
            ),
        ) { onSetEnabled(app.packageName, it) }
    }
}

@Composable
private fun ManagedAppRow(
    state: ManagedApps, app: ManagedApp, added: Boolean, shared: Boolean,
    modifier: Modifier, onSetEnabled: (Boolean) -> Unit,
) {
    val colors = MaterialTheme.colorScheme
    val canToggle = added || (app.otherView == null && app.uid >= 0)
    val shape = RoundedCornerShape(14.dp)
    val icon by produceState<ImageBitmap?>(state.icons.get(app.packageName), state.icons, app.packageName) {
        if (value == null) {
            value = withContext(Dispatchers.IO) {
                runCatching { state.packageManager.getApplicationIcon(app.packageName).toBitmap(96, 96).asImageBitmap() }.getOrNull()
            }?.also { state.icons.put(app.packageName, it) }
        }
    }
    val background by animateColorAsState(
        if (added) colors.surfaceContainerHigh else colors.surface,
        animationSpec = tween(180), label = "App row background",
    )
    Box(modifier.fillMaxWidth().clip(shape).background(background)
        .border(1.dp, colors.outlineVariant, shape)
        .toggleable(value = added, enabled = canToggle, role = Role.Switch, onValueChange = onSetEnabled)) {
        Row(Modifier.fillMaxWidth().heightIn(min = 68.dp).padding(horizontal = 12.dp, vertical = 10.dp),
            horizontalArrangement = Arrangement.spacedBy(12.dp), verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.size(42.dp).clip(shape).background(colors.surfaceVariant), contentAlignment = Alignment.Center) {
                icon?.let { Image(it, contentDescription = null, modifier = Modifier.fillMaxSize()) }
                    ?: Text(app.label.take(1), color = colors.onSurfaceVariant)
            }
            Column(Modifier.weight(1f)) {
                Text(app.label, fontWeight = FontWeight.SemiBold)
                Text(app.packageName, style = MaterialTheme.typography.bodySmall, color = colors.onSurfaceVariant)
                val status = when {
                    app.otherView != null -> stringResource(R.string.editor_other_view, app.otherView) to colors.error
                    added -> stringResource(R.string.editor_this_view) to colors.primary
                    else -> stringResource(R.string.editor_unassigned) to colors.onSurfaceVariant
                }
                AnimatedContent(status, transitionSpec = {
                    fadeIn(tween(130)) togetherWith fadeOut(tween(85))
                }, label = "App status") { (text, tint) ->
                    Text(text, style = MaterialTheme.typography.labelSmall, color = tint)
                }
                if (app.uid < 0) Text(stringResource(R.string.editor_unknown_app), style = MaterialTheme.typography.labelSmall, color = colors.onSurfaceVariant)
                if (shared) Text(stringResource(R.string.editor_shared_uid, app.uid),
                    style = MaterialTheme.typography.labelSmall, color = colors.onSurfaceVariant)
            }
            Switch(checked = added, enabled = canToggle, onCheckedChange = null)
        }
    }
}
