// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.MutableTransitionState
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.SizeTransform
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch

private val UiSurface = Color.White
private val UiBorder = Color(0xFFD8E2DF)
private val UiInk = Color(0xFF192B28)
private val UiMuted = Color(0xFF4D625E)
private val UiMint = Color(0xFF16634D)
private val UiAmber = Color(0xFF7C4C12)
private val UiRose = Color(0xFF9D344F)
private val UiPanel = RoundedCornerShape(22.dp)
private val UiSubPanel = RoundedCornerShape(14.dp)

internal fun LazyListScope.planDashboardItems(
    plans: List<AssemblyPlan>,
    selectedPlan: AssemblyPlan,
    evaluation: PlanRuntimeEvaluation,
    viewMountPoints: Map<Long, Set<String>>,
    viewTelemetry: Map<Long, ViewTelemetry> = emptyMap(),
    report: PlanExecutionReport?,
    busy: Boolean,
    saveBanner: String?,
    onDismissBanner: () -> Unit,
    onDuplicatePlan: (AssemblyPlan) -> Unit,
    onEditPlan: (AssemblyPlan) -> Unit,
    onOpenJsonDialog: (AssemblyPlan) -> Unit,
    onDeletePlan: (AssemblyPlan) -> Unit,
    onRefreshReadback: () -> Unit,
    onRequestMount: () -> Unit,
    onRequestUmount: () -> Unit,
    onDismissReport: () -> Unit,
) {
    if (saveBanner != null) {
        item(key = "plan-save-banner") {
            Row(
                Modifier.fillMaxWidth().clip(UiSubPanel)
                    .background(UiMint.copy(alpha = 0.09f))
                    .border(1.dp, UiMint.copy(alpha = 0.28f), UiSubPanel)
                    .padding(horizontal = 14.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                Text(saveBanner, Modifier.weight(1f), color = UiInk, fontSize = 13.sp, lineHeight = 18.sp)
                TextButton(onClick = onDismissBanner) { Text(stringResource(R.string.plan_ui_got_it)) }
            }
        }
    }

    item(key = "plan-selector-card") {
        ViewDetailCard(
            selected = selectedPlan,
            busy = busy,
            onDuplicate = { onDuplicatePlan(selectedPlan) },
            onEdit = { onEditPlan(selectedPlan) },
            onOpenJson = { onOpenJsonDialog(selectedPlan) },
            onDelete = if (plans.size > 1) ({ onDeletePlan(selectedPlan) }) else null,
        )
    }

    item(key = "plan-state-hero") {
        Column(Modifier.fillMaxWidth()) {
            PlanStateHeroCard(
                evaluation = evaluation,
                busy = busy,
                onRefresh = onRefreshReadback,
                onMount = onRequestMount,
                onUmount = onRequestUmount,
            )
            val travel = with(LocalDensity.current) { 48.dp.roundToPx() }
            AnimatedContent(
                targetState = report,
                // Progress updates belong to the same card, including the final result.
                contentKey = { it?.operation },
                contentAlignment = Alignment.TopCenter,
                transitionSpec = {
                    val enter = slideInVertically(tween(640)) { -travel } + fadeIn(tween(360))
                    val exit = slideOutVertically(tween(460)) { -travel } + fadeOut(tween(340))
                    (enter togetherWith exit).using(
                        SizeTransform(clip = true) { _, end ->
                            tween(if (end.height == 0) 460 else 680)
                        },
                    )
                },
                label = stringResource(R.string.plan_ui_progress_label),
            ) { shown ->
                if (shown == null) {
                    Spacer(Modifier.fillMaxWidth())
                } else {
                    Box(Modifier.padding(top = 13.dp)) {
                        ExecutionReportCard(
                            report = shown,
                            onDismiss = if (!shown.running) onDismissReport else null,
                        )
                    }
                }
            }
        }
    }

    val activeViewInode = when (evaluation) {
        is PlanRuntimeEvaluation.MountedMatched -> evaluation.viewInode
        is PlanRuntimeEvaluation.MountedDrift -> evaluation.candidateViewInode
        else -> null
    }
    val telemetry = activeViewInode?.let { viewTelemetry[it] }
    if (telemetry != null && telemetry.memTotalKb > 0L) {
        item(key = "plan-view-telemetry") {
            ViewTelemetryCard(telemetry)
        }
    }

    item(key = "plan-summary-policy") {
        PlanPolicySummaryCard(selectedPlan)
    }

    item(key = "plan-summary-topology") {
        PlanTopologySummaryCard(selectedPlan)
    }

    item(key = "plan-default-binds") {
        val inode = when (evaluation) {
            is PlanRuntimeEvaluation.MountedMatched -> evaluation.viewInode
            is PlanRuntimeEvaluation.MountedDrift -> evaluation.candidateViewInode
            else -> null
        }
        DefaultBindingsCard(
            PlanScriptBuilder.effectiveLiveBinds(selectedPlan.mounts), selectedPlan.mounts.storageFaces,
            selectedPlan.policy.targets.map { it.packageName }, inode?.let { viewMountPoints[it] },
        )
    }
}

@Composable
private fun ViewDetailCard(
    selected: AssemblyPlan,
    busy: Boolean,
    onDuplicate: () -> Unit,
    onEdit: () -> Unit,
    onOpenJson: () -> Unit,
    onDelete: (() -> Unit)?,
) {
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(stringResource(R.string.plan_ui_details), color = UiMint, fontSize = 12.sp, fontWeight = FontWeight.Bold)
                Text(selected.name, color = UiInk, fontSize = 20.sp, fontWeight = FontWeight.Bold)
                Text(
                    "files/profiles/${selected.id}.json" +
                        if (selected.updatedAt.isNotBlank()) " · ${selected.updatedAt}" else "",
                    color = UiMuted,
                    fontSize = 12.sp,
                    fontFamily = FontFamily.Monospace,
                )
            }
        }

        Row(
            Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            FilledTonalButton(enabled = !busy, onClick = onEdit) { Text(stringResource(R.string.plan_ui_edit_view)) }
            OutlinedButton(enabled = !busy, onClick = onDuplicate) { Text(stringResource(R.string.plan_ui_duplicate)) }
            OutlinedButton(enabled = !busy, onClick = onOpenJson) { Text(stringResource(R.string.plan_ui_json_actions)) }
            if (onDelete != null) {
                TextButton(
                    enabled = !busy,
                    onClick = onDelete,
                    colors = ButtonDefaults.textButtonColors(contentColor = UiRose),
                ) {
                    Text(stringResource(R.string.plan_ui_delete_view))
                }
            }
        }
    }
}

@Composable
private fun PlanStateHeroCard(
    evaluation: PlanRuntimeEvaluation,
    busy: Boolean,
    onRefresh: () -> Unit,
    onMount: () -> Unit,
    onUmount: () -> Unit,
) {
    val (badge, title, detail, accent) = when (evaluation) {
        is PlanRuntimeEvaluation.Loading ->
            Quad(stringResource(R.string.plan_ui_checking), stringResource(R.string.plan_ui_reading), stringResource(R.string.plan_ui_reading_hint), UiMuted)
        is PlanRuntimeEvaluation.Unmounted -> {
            val extra = if (evaluation.residualConfigTargets > 0) {
                stringResource(R.string.plan_ui_residual, evaluation.residualConfigTargets)
            } else {
                ""
            }
            Quad("UNMOUNTED", stringResource(R.string.plan_ui_unmounted), stringResource(R.string.plan_ui_saved_unmounted, extra), UiAmber)
        }
        is PlanRuntimeEvaluation.MountedMatched ->
            Quad(
                "MOUNTED_MATCHED",
                stringResource(R.string.plan_ui_mounted),
                stringResource(R.string.plan_ui_mounted_details, evaluation.viewInode, evaluation.instanceCount, evaluation.totalPlannedInstances, evaluation.activeTargetCount, evaluation.totalPlannedTargets),
                UiMint,
            )
        is PlanRuntimeEvaluation.MountedDrift ->
            Quad(
                "MOUNTED_DRIFT",
                stringResource(R.string.plan_ui_drift),
                evaluation.candidateViewInode?.let { stringResource(R.string.plan_ui_drift_details, it) } ?: stringResource(R.string.plan_ui_no_instance),
                UiAmber,
            )
        is PlanRuntimeEvaluation.Unavailable ->
            Quad(
                "UNAVAILABLE",
                stringResource(R.string.plan_ui_unavailable),
                stringResource(R.string.plan_ui_unavailable_details, evaluation.reason),
                UiRose,
            )
    }

    Column(
        Modifier.fillMaxWidth().clip(UiPanel)
            .background(accent.copy(alpha = 0.07f))
            .border(1.dp, accent.copy(alpha = 0.28f), UiPanel)
            .padding(20.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Box(Modifier.size(8.dp).clip(CircleShape).background(accent))
            Text(stringResource(R.string.plan_ui_status, badge), Modifier.weight(1f), color = accent, fontSize = 12.sp, fontWeight = FontWeight.Bold)
            TextButton(
                enabled = !busy,
                onClick = onRefresh,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
            ) {
                Text(stringResource(R.string.plan_ui_refresh), fontSize = 12.sp)
            }
        }

        Text(title, color = UiInk, fontSize = 30.sp, lineHeight = 36.sp, fontWeight = FontWeight.Bold)
        Text(detail, color = UiMuted, fontSize = 14.sp, lineHeight = 20.sp)

        if (evaluation is PlanRuntimeEvaluation.MountedDrift && evaluation.drifts.isNotEmpty()) {
            Column(
                Modifier.fillMaxWidth().clip(UiSubPanel)
                    .background(UiSurface.copy(alpha = 0.86f))
                    .border(1.dp, accent.copy(alpha = 0.35f), UiSubPanel)
                    .padding(12.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Text(stringResource(R.string.plan_ui_differences), color = accent, fontSize = 12.sp, fontWeight = FontWeight.Bold)
                evaluation.drifts.forEach { drift ->
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(stringResource(R.string.plan_ui_category, drift.category), Modifier.widthIn(max = 136.dp), color = UiInk, fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
                        Text(drift.detail, Modifier.weight(1f), color = UiMuted, fontSize = 13.sp, lineHeight = 18.sp)
                    }
                }
            }
        }

        Row(
            Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            when (evaluation) {
                is PlanRuntimeEvaluation.Unmounted -> {
                    Button(
                        enabled = !busy,
                        onClick = onMount,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (busy) stringResource(R.string.plan_ui_busy) else stringResource(R.string.plan_ui_mount))
                    }
                }
                is PlanRuntimeEvaluation.MountedMatched -> {
                    Button(
                        enabled = !busy,
                        onClick = onUmount,
                        colors = ButtonDefaults.buttonColors(containerColor = UiRose),
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (busy) stringResource(R.string.plan_ui_busy) else stringResource(R.string.plan_ui_unmount))
                    }
                    OutlinedButton(
                        enabled = !busy,
                        onClick = onMount,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(stringResource(R.string.plan_ui_remount))
                    }
                }
                is PlanRuntimeEvaluation.MountedDrift -> {
                    Button(
                        enabled = !busy,
                        onClick = onMount,
                        modifier = Modifier.weight(1.2f),
                    ) {
                        Text(if (busy) stringResource(R.string.plan_ui_busy) else stringResource(R.string.plan_ui_remount_view))
                    }
                    OutlinedButton(
                        enabled = !busy,
                        onClick = onUmount,
                        modifier = Modifier.weight(0.9f),
                    ) {
                        Text(stringResource(R.string.plan_ui_unmount_view))
                    }
                }
                is PlanRuntimeEvaluation.Unavailable,
                is PlanRuntimeEvaluation.Loading,
                -> {
                    Button(
                        enabled = false,
                        onClick = {},
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(stringResource(R.string.plan_ui_mount))
                    }
                    OutlinedButton(
                        enabled = !busy,
                        onClick = onRefresh,
                    ) {
                        Text(stringResource(R.string.plan_ui_retry))
                    }
                }
            }
        }
    }
}

private data class Quad(val badge: String, val title: String, val detail: String, val accent: Color)

@Composable
private fun ExecutionReportCard(
    report: PlanExecutionReport,
    onDismiss: (() -> Unit)?,
) {
    val accent = when {
        report.running -> UiMint
        report.succeeded == true -> UiMint
        else -> UiRose
    }
    var showLogs by rememberSaveable(report.planId, report.operation, report.succeeded) {
        mutableStateOf(report.succeeded == false)
    }
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, accent.copy(alpha = 0.45f), UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            if (report.running) {
                CircularProgressIndicator(Modifier.size(16.dp), strokeWidth = 2.dp, color = accent)
            } else {
                Box(Modifier.size(9.dp).clip(CircleShape).background(accent))
            }
            Text(
                stringResource(R.string.plan_ui_progress, report.operation.label, report.planName),
                Modifier.weight(1f),
                color = UiInk,
                fontWeight = FontWeight.Bold,
                fontSize = 16.sp,
            )
            if (onDismiss != null) {
                TextButton(onClick = onDismiss) { Text(stringResource(R.string.plan_ui_collapse)) }
            }
        }

        Text(report.headline, color = accent, fontSize = 13.sp, fontWeight = FontWeight.Medium)

        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            report.steps.forEach { step ->
                val (mark, markColor) = when (step.status) {
                    ExecutionStepStatus.Pending -> "○" to UiMuted
                    ExecutionStepStatus.Running -> "◉" to UiMint
                    ExecutionStepStatus.Succeeded -> "✓" to UiMint
                    ExecutionStepStatus.Skipped -> "—" to UiMuted
                    ExecutionStepStatus.Failed -> "✕" to UiRose
                }
                Column(
                    Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                        .background(
                            if (step.status == ExecutionStepStatus.Failed) UiRose.copy(alpha = 0.08f)
                            else Color(0xFFF6F9F8),
                        )
                        .padding(horizontal = 11.dp, vertical = 8.dp),
                ) {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(mark, color = markColor, fontWeight = FontWeight.Bold, fontSize = 14.sp)
                        Text(step.title, Modifier.weight(1f), color = UiInk, fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
                        Text(step.status.label, color = markColor, fontSize = 11.sp, fontWeight = FontWeight.Medium)
                    }
                    if (step.summary.isNotBlank()) {
                        Text(
                            step.summary,
                            Modifier.padding(start = 22.dp, top = 2.dp),
                            color = if (step.status == ExecutionStepStatus.Failed) UiRose else UiMuted,
                            fontSize = 12.sp,
                            lineHeight = 17.sp,
                        )
                    }
                }
            }
        }

        if (report.logs.isNotEmpty()) {
            TextButton(onClick = { showLogs = !showLogs }) {
                Text(if (showLogs) stringResource(R.string.plan_ui_hide_logs, report.logs.size) else stringResource(R.string.plan_ui_show_logs, report.logs.size))
            }
            if (showLogs) {
                Column(
                    Modifier.fillMaxWidth().clip(UiSubPanel)
                        .background(Color(0xFF13201E))
                        .padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(3.dp),
                ) {
                    report.logs.takeLast(120).forEach { line ->
                        Text(
                            line,
                            color = Color(0xFFD9ECE6),
                            fontFamily = FontFamily.Monospace,
                            fontSize = 11.sp,
                            lineHeight = 15.sp,
                        )
                    }
                }
            }
        }
    }
}

private fun formatGib(kb: Long): String =
    String.format(java.util.Locale.US, "%.2f GiB", kb / 1048576.0)

private fun formatFreqKhz(khz: Long): String = when {
    khz <= 0L -> "—"
    khz >= 1000L -> "${khz / 1000L} MHz"
    else -> "$khz kHz"
}

@Composable
private fun ResourceMeterBar(fraction: Float, high: Boolean = false) {
    val clamped = fraction.coerceIn(0f, 1f)
    val barColor = if (high) UiAmber else UiMint
    Box(
        Modifier.fillMaxWidth().height(6.dp).clip(RoundedCornerShape(3.dp))
            .background(Color(0xFFE7EFEC)),
    ) {
        Box(
            Modifier.fillMaxWidth(clamped).fillMaxHeight()
                .clip(RoundedCornerShape(3.dp)).background(barColor),
        )
    }
}

@Composable
private fun FreqChip(label: String, khz: Long, modifier: Modifier = Modifier) {
    Column(
        modifier.clip(UiSubPanel).background(Color(0xFFF3F7F5))
            .border(1.dp, UiBorder, UiSubPanel).padding(horizontal = 10.dp, vertical = 8.dp),
        verticalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Text(label, color = UiMuted, fontSize = 11.sp)
        Text(
            formatFreqKhz(khz),
            color = UiInk,
            fontSize = 13.sp,
            fontWeight = FontWeight.SemiBold,
            fontFamily = FontFamily.Monospace,
        )
    }
}

@Composable
private fun ViewTelemetryCard(telemetry: ViewTelemetry) {
    val memUsedKb = (telemetry.memTotalKb - telemetry.memAvailKb).coerceAtLeast(0L)
    val memFrac = if (telemetry.memTotalKb > 0L) memUsedKb.toFloat() / telemetry.memTotalKb.toFloat() else 0f
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Text(stringResource(R.string.plan_ui_telemetry), Modifier.weight(1f), color = UiInk, fontSize = 15.sp, fontWeight = FontWeight.Bold)
            Text(
                stringResource(R.string.plan_ui_telemetry_source),
                color = UiMint,
                fontSize = 11.sp,
                fontWeight = FontWeight.Medium,
            )
        }

        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                Text(stringResource(R.string.plan_ui_memory), Modifier.weight(1f), color = UiMuted, fontSize = 12.sp)
                Text(
                    "${formatGib(memUsedKb)} / ${formatGib(telemetry.memTotalKb)}",
                    color = UiInk,
                    fontSize = 12.sp,
                    fontFamily = FontFamily.Monospace,
                )
            }
            ResourceMeterBar(memFrac, high = memFrac > 0.85f)
            Text(
                stringResource(R.string.plan_ui_memory_details, formatGib(telemetry.memAvailKb), formatGib(telemetry.memFreeKb), telemetry.anonKb / 1024L),
                color = UiMuted,
                fontSize = 11.sp,
                fontFamily = FontFamily.Monospace,
            )
        }

        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            FreqChip(stringResource(R.string.plan_ui_cpu_little), telemetry.cpu0Khz, Modifier.weight(1f))
            FreqChip(stringResource(R.string.plan_ui_cpu_mid), telemetry.cpu4Khz, Modifier.weight(1f))
            FreqChip(stringResource(R.string.plan_ui_cpu_big), telemetry.cpu8Khz, Modifier.weight(1f))
            FreqChip("GPU", telemetry.gpuKhz, Modifier.weight(1f))
        }

        if (telemetry.storageTotalKb > 0L) {
            val stUsedKb = (telemetry.storageTotalKb - telemetry.storageAvailKb).coerceAtLeast(0L)
            val stFrac = stUsedKb.toFloat() / telemetry.storageTotalKb.toFloat()
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                    Text(stringResource(R.string.plan_ui_virtual_storage), Modifier.weight(1f), color = UiMuted, fontSize = 12.sp)
                    Text(
                        "${formatGib(stUsedKb)} / ${formatGib(telemetry.storageTotalKb)}",
                        color = UiInk,
                        fontSize = 12.sp,
                        fontFamily = FontFamily.Monospace,
                    )
                }
                ResourceMeterBar(stFrac, high = stFrac > 0.90f)
                Text(
                    stringResource(R.string.plan_ui_available, formatGib(telemetry.storageAvailKb)),
                    color = UiMuted,
                    fontSize = 11.sp,
                    fontFamily = FontFamily.Monospace,
                )
            }
        }

        if (telemetry.utsRelease.isNotBlank()) {
            SummaryRow(stringResource(R.string.plan_ui_kernel), telemetry.utsRelease)
        }
    }
}

@Composable
private fun PlanPolicySummaryCard(plan: AssemblyPlan) {
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        SummaryRow(stringResource(R.string.plan_ui_mount_table), plan.mounts.mntinfo.ifBlank { stringResource(R.string.plan_ui_default_table) })
        if (plan.mounts.overrides.isNotEmpty()) {
            SummaryRow(stringResource(R.string.plan_ui_overrides), stringResource(R.string.plan_ui_items, plan.mounts.overrides.size))
        }
        if (plan.mounts.ptHides.isNotEmpty()) {
            SummaryRow(stringResource(R.string.plan_ui_hidden), stringResource(R.string.plan_ui_items, plan.mounts.ptHides.size))
        }
        if (plan.mounts.bootId.isNotBlank()) {
            SummaryRow(stringResource(R.string.plan_ui_boot_id), plan.mounts.bootId)
        }
        if (plan.policy.uts.enabled) {
            val u = plan.policy.uts
            SummaryRow(
                "Per-view UTS",
                u.release + if (u.version.isNotBlank()) " · ${u.version}" else "",
            )
        }
        if (plan.mounts.dyn.enabled) {
            val d = plan.mounts.dyn
            val parts = buildList {
                if (d.memTotalMb > 0) add(stringResource(R.string.plan_ui_memory_total, d.memTotalMb))
                if (d.uptimeOffSec != 0) add(stringResource(R.string.plan_ui_uptime, d.uptimeOffSec))
                if (d.battCap > 0) add(stringResource(R.string.plan_ui_battery, d.battCap))
                if (d.tempOffMc != 0) add(stringResource(R.string.plan_ui_temperature, d.tempOffMc))
                if (d.gpuBias > 0) add("GPU +${d.gpuBias}%")
            }
            SummaryRow(stringResource(R.string.plan_ui_dynamic), parts.joinToString(" · ").ifEmpty { stringResource(R.string.plan_ui_default_offsets) })
        }
        if (plan.mounts.space.enabled) {
            val s = plan.mounts.space
            val flags = buildList {
                if (s.enforce) add(stringResource(R.string.plan_ui_quota))
                if (s.clampPhys) add(stringResource(R.string.plan_ui_clamp))
            }
            SummaryRow(
                stringResource(R.string.plan_ui_pool),
                stringResource(R.string.plan_ui_capacity, s.totalMb, s.baseMb, s.rsvMb) +
                    if (flags.isNotEmpty()) stringResource(R.string.plan_ui_flags, flags.joinToString(stringResource(R.string.plan_ui_separator))) else "",
            )
        }
    }
}

private fun LiveBind.isAppDefault() =
    PlanScriptBuilder.isApkRule(this) || PlanScriptBuilder.privateMirror(this) != null

private fun LiveBind.description() = "[$mode] $source → $destination"

@Composable
private fun DefaultBindingsCard(
    binds: List<LiveBind>,
    faces: List<String>,
    targets: List<String>,
    points: Set<String>? = null,
) {
    var expanded by rememberSaveable { mutableStateOf(false) }
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel),
    ) {
        ExpandableSection(
            title = stringResource(R.string.plan_ui_bindings),
            expanded = expanded,
            onToggle = { expanded = !expanded },
            headerPadding = PaddingValues(horizontal = 18.dp, vertical = 15.dp),
        ) {
            Column(
                Modifier.padding(start = 18.dp, end = 18.dp, bottom = 18.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                if (targets.isEmpty()) Text(stringResource(R.string.plan_ui_no_apps), color = UiMuted, fontSize = 12.sp)
                val defaults = binds.filter { it.isAppDefault() }
                targets.forEachIndexed { index, pkg ->
                    if (index > 0) HorizontalDivider(color = UiBorder)
                    Text(pkg, color = UiInk, fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
                    for (bind in defaults) {
                        val mirror = PlanScriptBuilder.privateMirror(bind)
                        if (mirror != null) {
                            DefaultBindRow("$mirror/$pkg", "${bind.destination}/$pkg", points)
                        } else {
                            val path = points?.firstOrNull {
                                it.startsWith("/data/app/") && it.substringAfterLast('/').startsWith("$pkg-")
                            } ?: "/data/app/…/$pkg-…"
                            DefaultBindRow(path, path, points)
                        }
                    }
                    for (face in faces.ifEmpty { AssemblyPlanDefaults.standardStorageFaces() }) {
                        DefaultBindRow(
                            "/data/media/0/Android/$face/$pkg",
                            "/storage/emulated/0/Android/$face/$pkg", points,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun DefaultBindRow(src: String, dst: String, points: Set<String>?) {
    val suffix = if (points != null && dst !in points) stringResource(R.string.plan_ui_not_mounted) else ""
    Text(
        LiveBind("bind", src, dst).description() + suffix,
        color = UiMuted, fontSize = 12.sp, fontFamily = FontFamily.Monospace,
    )
}

@Composable
private fun PlanTopologySummaryCard(plan: AssemblyPlan) {
    val effectiveOtherBinds = PlanScriptBuilder.effectiveLiveBinds(plan.mounts).filterNot { it.isAppDefault() } +
        PlanScriptBuilder.selectiveDevSubDestinations(plan.mounts).map { LiveBind("bind", it, it) }
    val ptRules = if (plan.mounts.replaceSystemPassthrough) {
        plan.mounts.liveBinds.mapNotNull { PlanScriptBuilder.systemPassthroughRule(it) }.distinct()
    } else {
        emptyList()
    }
    var showInstances by rememberSaveable(plan.id) { mutableStateOf(false) }
    var showBinds by rememberSaveable(plan.id) { mutableStateOf(false) }
    var showPtRules by rememberSaveable(plan.id) { mutableStateOf(false) }

    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Text(stringResource(R.string.plan_ui_topology), color = UiInk, fontWeight = FontWeight.Bold, fontSize = 16.sp)
        SummaryRow(stringResource(R.string.plan_ui_erofs), plan.base.imagePath)
        SummaryRow(stringResource(R.string.plan_ui_mount_point), plan.base.mountPoint)
        if (plan.base.expectedMd5.isNotBlank()) {
            SummaryRow(stringResource(R.string.plan_ui_md5), plan.base.expectedMd5)
        }
        SummaryRow(stringResource(R.string.plan_ui_delta), plan.delta.directory)
        SummaryRow(stringResource(R.string.plan_ui_delta_context), plan.delta.selinuxContext)
        SummaryRow(stringResource(R.string.plan_ui_storage_faces), plan.mounts.storageFaces.joinToString(" / ").ifEmpty { stringResource(R.string.plan_ui_none) })
        SummaryRow(
            stringResource(R.string.plan_ui_auto_stop),
            stringResource(
                R.string.plan_ui_auto_stop_when,
                stringResource(if (plan.options.stopAfterMount) R.string.plan_ui_on else R.string.plan_ui_off),
                stringResource(if (plan.options.stopBeforeUmount) R.string.plan_ui_on else R.string.plan_ui_off),
            ),
        )

        HorizontalDivider(color = UiBorder)
        ExpandableSection(
            title = stringResource(R.string.plan_ui_instances, plan.mounts.physicalInstances.size, plan.mounts.instances.size),
            expanded = showInstances,
            onToggle = { showInstances = !showInstances },
        ) {
            Column(Modifier.padding(top = 10.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                plan.mounts.instances.forEach { inst ->
                    Column(
                        Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                            .background(Color(0xFFF6F9F8)).padding(10.dp),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Text(
                            "scope=${inst.scope} → /mnt/.new${inst.targetSubpath}",
                            color = UiInk,
                            fontSize = 13.sp,
                            fontWeight = FontWeight.SemiBold,
                            fontFamily = FontFamily.Monospace,
                        )
                        Text("nodes: ${inst.nodes}", color = UiMuted, fontSize = 12.sp, fontFamily = FontFamily.Monospace)
                        Text(
                            stringResource(R.string.plan_ui_instance_options, inst.live.ifEmpty { "—" }, stringResource(if (inst.useServelist) R.string.plan_ui_enabled else R.string.plan_ui_off)),
                            color = UiMuted,
                            fontSize = 12.sp,
                        )
                    }
                }
            }
        }

        ExpandableSection(
            title = stringResource(R.string.plan_ui_live_rules, effectiveOtherBinds.size),
            expanded = showBinds,
            onToggle = { showBinds = !showBinds },
        ) {
            Column(Modifier.padding(top = 10.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                effectiveOtherBinds.forEach { bind ->
                    Text(
                        bind.description(),
                        color = UiMuted,
                        fontSize = 12.sp,
                        fontFamily = FontFamily.Monospace,
                    )
                }
            }
        }

        if (ptRules.isNotEmpty()) {
            ExpandableSection(
                title = stringResource(R.string.plan_ui_pt_rules, ptRules.size),
                expanded = showPtRules,
                onToggle = { showPtRules = !showPtRules },
            ) {
                Column(Modifier.padding(top = 10.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    ptRules.forEach { rule ->
                        Text(
                            rule,
                            color = UiMuted,
                            fontSize = 12.sp,
                            fontFamily = FontFamily.Monospace,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun SummaryRow(label: String, value: String) {
    Row(
        Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(12.dp),
        verticalAlignment = Alignment.Top,
    ) {
        Text(label, color = UiMuted, fontSize = 13.sp, modifier = Modifier.widthIn(min = 104.dp, max = 144.dp))
        Text(
            value,
            Modifier.weight(1f),
            color = UiInk,
            fontSize = 13.sp,
            fontWeight = FontWeight.Medium,
        )
    }
}

@Composable
internal fun UmountConfirmDialog(
    plan: AssemblyPlan,
    onDismiss: () -> Unit,
    namedMode: Boolean,
    onConfirm: (clearDelta: Boolean) -> Unit,
) {
    var clearDelta by remember { mutableStateOf(false) }
    val safeToClear = PlanScriptBuilder.isSafeDeltaPathToClear(plan.delta.directory)

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.plan_ui_unmount_current)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Text(
                    if (namedMode) stringResource(R.string.plan_ui_named_warning, plan.name)
                    else stringResource(R.string.plan_ui_legacy_warning),
                    fontSize = 14.sp,
                    color = UiInk,
                )
                Text(
                    stringResource(R.string.plan_ui_keep_local, plan.id),
                    fontSize = 13.sp,
                    color = UiMuted,
                )
                if (safeToClear) {
                    Row(
                        Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                            .background(if (clearDelta) UiRose.copy(alpha = 0.08f) else Color(0xFFF6F9F8))
                            .clickable { clearDelta = !clearDelta }
                            .padding(10.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Checkbox(checked = clearDelta, onCheckedChange = { clearDelta = it })
                        Column(Modifier.weight(1f)) {
                            Text(stringResource(R.string.plan_ui_clear_delta), color = if (clearDelta) UiRose else UiInk, fontWeight = FontWeight.SemiBold, fontSize = 13.sp)
                            Text(plan.delta.directory, color = UiMuted, fontSize = 11.sp, fontFamily = FontFamily.Monospace)
                        }
                    }
                }
            }
        },
        confirmButton = {
            Button(
                onClick = { onConfirm(clearDelta) },
                colors = ButtonDefaults.buttonColors(containerColor = UiRose),
            ) {
                Text(if (clearDelta) stringResource(R.string.plan_ui_erase_confirm) else stringResource(R.string.plan_ui_confirm_unmount))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text(stringResource(R.string.plan_ui_cancel)) }
        },
    )
}

@Composable
internal fun PlanJsonDialog(
    initialPlan: AssemblyPlan,
    onDismiss: () -> Unit,
    onSaveImported: (AssemblyPlan) -> Unit,
) {
    var jsonText by remember(initialPlan) { mutableStateOf(AssemblyPlanCodec.encode(initialPlan, pretty = true)) }
    var errorText by remember { mutableStateOf<String?>(null) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.plan_ui_json_header)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(
                    stringResource(R.string.plan_ui_schema),
                    fontSize = 12.sp,
                    color = UiMuted,
                )
                OutlinedTextField(
                    value = jsonText,
                    onValueChange = { jsonText = it; errorText = null },
                    modifier = Modifier.fillMaxWidth().heightIn(min = 240.dp, max = 380.dp),
                    textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                )
                if (errorText != null) {
                    Text(errorText!!, color = UiRose, fontSize = 12.sp)
                }
            }
        },
        confirmButton = {
            Button(onClick = {
                runCatching {
                    val parsed = AssemblyPlanCodec.decode(jsonText, rejectForbiddenFields = true)
                    val errors = AssemblyPlanValidator.validateForSave(parsed)
                    require(errors.isEmpty()) { errors.joinToString("；") }
                    parsed.copy(updatedAt = AssemblyPlanDefaults.currentTimestamp())
                }.fold(
                    onSuccess = onSaveImported,
                    onFailure = { e -> errorText = e.message ?: appText(R.string.plan_ui_json_error) },
                )
            }) {
                Text(stringResource(R.string.plan_ui_save_local))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text(stringResource(R.string.plan_ui_close)) }
        },
    )
}

// Full-field editor for AssemblyPlan (§2 Schema v1).
// Baseline drafts are persisted only when the enclosing plan is saved.
@Composable
internal fun PlanEditorScreen(
    initialPlan: AssemblyPlan,
    isNewPlan: Boolean,
    existingIds: Set<String>,
    devicePackageUids: Map<String, Long>,
    uidOwners: Map<Long, String>,
    modifier: Modifier = Modifier,
    bottomPadding: androidx.compose.ui.unit.Dp = 24.dp,
    onCancel: () -> Unit,
    onSave: suspend (AssemblyPlan, String?, Map<String, String>, Boolean, Collection<NodeOverride>) -> Unit,
) {
    var id by rememberSaveable(initialPlan.id, isNewPlan) { mutableStateOf(initialPlan.id) }
    var name by rememberSaveable(initialPlan.id, isNewPlan) { mutableStateOf(initialPlan.name) }
    var targets by remember(initialPlan) { mutableStateOf(initialPlan.policy.targets.map { it.packageName }) }
    // Keep the app list alive when the outer LazyColumn disposes its off-screen card.
    val apps = rememberManagedApps(refresh = 0)
    val availableApps = rememberEditorApps(apps, devicePackageUids, initialPlan, uidOwners)
    val appGroups = remember(availableApps) { EditorAppGroups(availableApps) }
    val selectedPackages = remember(targets, appGroups) { appGroups.selected(targets) }
    val appListState = key(initialPlan.id, apps.query) { rememberLazyListState() }

    var baseImg by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.base.imagePath) }
    var baseMp by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.base.mountPoint) }
    var baseMd5 by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.base.expectedMd5) }

    var mntinfo by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.mntinfo) }
    var servelist by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.servelist) }
    var replaceSystemPassthrough by remember(initialPlan) { mutableStateOf(initialPlan.mounts.replaceSystemPassthrough) }
    var ptHides by remember(initialPlan) { mutableStateOf(initialPlan.mounts.ptHides) }
    var newPtHide by remember { mutableStateOf("") }
    var bootId by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.bootId) }
    var utsEnabled by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.uts.enabled) }
    var utsRelease by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.uts.release) }
    var utsVersion by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.uts.version) }
    var dynEnabled by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.dyn.enabled) }
    var dynMemMb by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.dyn.memTotalMb.let { if (it == 0) "" else it.toString() }) }
    var dynUptimeOff by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.dyn.uptimeOffSec.let { if (it == 0) "" else it.toString() }) }
    var dynBattCap by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.dyn.battCap.let { if (it == 0) "" else it.toString() }) }
    var dynTempOff by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.dyn.tempOffMc.let { if (it == 0) "" else it.toString() }) }
    var dynGpuBias by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.dyn.gpuBias.let { if (it == 0) "" else it.toString() }) }
    var spaceEnabled by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.space.enabled) }
    var spaceTotalMb by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.space.totalMb.let { if (it == 0) "" else it.toString() }) }
    var spaceBaseMb by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.space.baseMb.let { if (it == 0) "" else it.toString() }) }
    var spaceRsvMb by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.space.rsvMb.toString()) }
    var spaceEnforce by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.space.enforce) }
    var spaceClampPhys by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.space.clampPhys) }
    var replaceApkBind by remember(initialPlan) { mutableStateOf(initialPlan.mounts.replaceApkBind) }
    var mergeDataStorage by remember(initialPlan) { mutableStateOf(initialPlan.mounts.mergeDataStorage) }
    var mergeProcSys by remember(initialPlan) { mutableStateOf(initialPlan.mounts.mergeProcSys) }
    var mergeStatic by remember(initialPlan) { mutableStateOf(initialPlan.mounts.mergeStatic) }
    var instances by remember(initialPlan) { mutableStateOf(initialPlan.mounts.instances) }
    var liveBinds by remember(initialPlan) { mutableStateOf(initialPlan.mounts.liveBinds) }
    val storageFaces = initialPlan.mounts.storageFaces
    var overrides by remember(initialPlan) { mutableStateOf(initialPlan.mounts.overrides) }
    var overrideDrafts by remember(initialPlan.id) { mutableStateOf<Map<String, String>>(emptyMap()) }
    var nodeDrafts by remember(initialPlan) { mutableStateOf<Map<String, NodeOverride>>(emptyMap()) }
    var nodeRequest by remember { mutableStateOf<NodeRequest?>(null) }
    var addingOverride by remember { mutableStateOf(false) }
    var editingOverrideTarget by remember { mutableStateOf<String?>(null) }

    var deltaDir by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.delta.directory) }
    var deltaCtx by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.delta.selinuxContext) }

    var stopAfterMount by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.options.stopAfterMount) }
    var stopBeforeUmount by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.options.stopBeforeUmount) }

    var editingInstanceIndex by remember { mutableStateOf<Int?>(null) }
    var addingInstance by remember { mutableStateOf(false) }
    var editingBindIndex by remember { mutableStateOf<Int?>(null) }
    var addingBind by remember { mutableStateOf(false) }
    var validationErrors by remember { mutableStateOf<List<String>>(emptyList()) }

    if (addingInstance || editingInstanceIndex != null) {
        val current = editingInstanceIndex?.let { instances.getOrNull(it) }
            ?: PlanInstance("/custom", "/custom", "/data/local/tmp/cap/custom.mnt.fixed", "/custom", false)
        InstanceEditDialog(
            initial = current,
            onDismiss = { addingInstance = false; editingInstanceIndex = null },
            onConfirm = { updated ->
                instances = if (editingInstanceIndex != null) {
                    instances.mapIndexed { idx, item -> if (idx == editingInstanceIndex) updated else item }
                } else {
                    instances + updated
                }
                addingInstance = false
                editingInstanceIndex = null
            },
        )
    }

    if (addingBind || editingBindIndex != null) {
        val current = editingBindIndex?.let { liveBinds.getOrNull(it) }
            ?: LiveBind("rbind", "", "")
        LiveBindEditDialog(
            initial = current,
            deltaDir = deltaDir,
            onDismiss = { addingBind = false; editingBindIndex = null },
            onConfirm = { updated ->
                liveBinds = if (editingBindIndex != null) {
                    liveBinds.mapIndexed { idx, item -> if (idx == editingBindIndex) updated else item }
                } else {
                    liveBinds + updated
                }
                addingBind = false
                editingBindIndex = null
            },
        )
    }

    val scope = rememberCoroutineScope()
    var saving by remember { mutableStateOf(false) }
    var editingBaseline by remember { mutableStateOf(false) }
    var draft by remember(initialPlan.id, mntinfo) { mutableStateOf<String?>(null) }

    fun addFile(target: String, source: String) {
        overrides = overrides.filterNot { it.targetPath == target } + FileOverride(target, source)
        if (source.isBlank()) editingOverrideTarget = target
    }
    nodeRequest?.let { request ->
        NodeOverrideDialog(
            request, instances, nodeDrafts, liveBinds, servelist,
            onDismiss = {
                nodeRequest = null
                if (request.fileSource != null) addingOverride = true
            },
            onApply = { edit ->
                val needsFile = edit.created && overrides.none { it.targetPath == edit.path }
                nodeDrafts = nodeDrafts + (edit.path to edit.copy(linked = edit.linked || needsFile))
                nodeRequest = null
                addingOverride = false
                if (request.fileSource != null || needsFile) addFile(edit.path, request.fileSource.orEmpty())
            },
        )
    }
    if (addingOverride) {
        AddOverrideDialog(
            liveBinds = liveBinds,
            replaceSystemPassthrough = replaceSystemPassthrough,
            instances = instances,
            existingTargets = overrides.map { it.targetPath }.toSet(),
            pendingNodes = nodeDrafts.keys,
            hidden = nodeRequest != null,
            onMissing = { target, source -> nodeRequest = NodeRequest(target, source) },
            onDismiss = { addingOverride = false },
            onAddMountInfo = { addingOverride = false; editingBaseline = true },
            onAdd = { tgt, src, openEditor ->
                addFile(tgt, if (openEditor) "" else src)
                addingOverride = false
            },
        )
    }
    if (saving) {
        AlertDialog(
            onDismissRequest = {},
            title = { Text(stringResource(R.string.plan_ui_saving)) },
            text = { LinearProgressIndicator(Modifier.fillMaxWidth()) },
            confirmButton = {},
        )
    }

    fun trySave() {
        if (saving) return
        val errors = mutableListOf<String>()
        val trimmedId = id.trim()
        if (isNewPlan && trimmedId in existingIds) {
            errors += appText(R.string.plan_ui_duplicate_id, trimmedId)
        }
        for (app in appGroups.conflicts(selectedPackages)) {
            errors += appText(R.string.plan_ui_uid_taken, app.uid, app.otherView)
        }
        fun parseIntField(raw: String, label: String, defaultValue: Int): Int {
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) return defaultValue
            return trimmed.toIntOrNull() ?: run {
                errors += appText(R.string.plan_ui_invalid_number, label, trimmed)
                defaultValue
            }
        }
        val dynConfig = if (dynEnabled) {
            PlanDynConfig(
                enabled = true,
                memTotalMb = parseIntField(dynMemMb, appText(R.string.plan_ui_memory_field), 0),
                uptimeOffSec = parseIntField(dynUptimeOff, appText(R.string.plan_ui_uptime_field), 0),
                battCap = parseIntField(dynBattCap, appText(R.string.plan_ui_battery_field), 0),
                tempOffMc = parseIntField(dynTempOff, appText(R.string.plan_ui_temp_field), 0),
                gpuBias = parseIntField(dynGpuBias, appText(R.string.plan_ui_gpu_field), 0),
            )
        } else {
            PlanDynConfig(enabled = false)
        }
        val spaceConfig = if (spaceEnabled) {
            PlanSpaceConfig(
                enabled = true,
                totalMb = parseIntField(spaceTotalMb, appText(R.string.plan_ui_capacity_field), 0),
                baseMb = parseIntField(spaceBaseMb, appText(R.string.plan_ui_used_field), 0),
                rsvMb = parseIntField(spaceRsvMb, appText(R.string.plan_ui_reserved_field), 128),
                enforce = spaceEnforce,
                clampPhys = spaceClampPhys,
            )
        } else {
            PlanSpaceConfig(enabled = false)
        }
        val candidate = AssemblyPlan(
            schemaVersion = 1,
            id = trimmedId,
            name = name.trim(),
            updatedAt = AssemblyPlanDefaults.currentTimestamp(),
            policy = initialPlan.policy.copy(
                targets = selectedPackages.map { PlanTarget(it) },
                uts = PlanUts(utsEnabled, utsRelease, utsVersion),
            ),
            base = PlanBase(baseImg, baseMp, baseMd5),
            mounts = PlanMounts(
                mntinfo, servelist, instances, liveBinds, storageFaces, overrides,
                mergeStatic, mergeProcSys, mergeDataStorage, replaceApkBind, replaceSystemPassthrough, ptHides,
                bootId = bootId, dyn = dynConfig, space = spaceConfig,
                virtualBaseImage = initialPlan.mounts.virtualBaseImage,
                virtualBaseMountPoint = initialPlan.mounts.virtualBaseMountPoint,
            ),
            delta = PlanDelta(deltaDir, deltaCtx),
            options = PlanOptions(stopAfterMount, stopBeforeUmount),
        ).normalized()

        // Preserve user-entered raw id for accurate validation if invalid
        val idCheckPlan = candidate.copy(id = trimmedId)
        errors += AssemblyPlanValidator.validateForSave(idCheckPlan)
        if (errors.isNotEmpty()) {
            validationErrors = errors.distinct()
            return
        }
        val content = draft
        val ovDrafts = overrideDrafts
        val ovChanged = overrides != initialPlan.mounts.overrides || ovDrafts.isNotEmpty()
        saving = true
        validationErrors = emptyList()
        scope.launch {
            try {
                onSave(idCheckPlan, content, ovDrafts, ovChanged, nodeDrafts.values)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                validationErrors = listOf(e.message ?: appText(R.string.plan_ui_save_error))
            } finally {
                saving = false
            }
        }
    }

    Box(modifier, contentAlignment = Alignment.TopCenter) {
        LazyColumn(
            Modifier.activePage(!editingBaseline && editingOverrideTarget == null)
                .widthIn(max = 640.dp).fillMaxWidth(),
            contentPadding = PaddingValues(start = 22.dp, top = 12.dp, end = 22.dp, bottom = 24.dp + bottomPadding),
            verticalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            item {
                Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Text(
                        if (isNewPlan) stringResource(R.string.plan_ui_new_view) else stringResource(R.string.plan_ui_edit_view),
                        color = UiInk,
                        fontSize = 26.sp,
                        fontWeight = FontWeight.Bold,
                    )
                    Text(
                        stringResource(R.string.plan_ui_save_note),
                        color = UiMint,
                        fontSize = 13.sp,
                        lineHeight = 18.sp,
                    )
                }
            }

            // 1. Basic Metadata
            item {
                EditorCard(stringResource(R.string.plan_ui_basics)) {
                    OutlinedTextField(
                        value = name,
                        onValueChange = { name = it },
                        label = { Text(stringResource(R.string.plan_ui_name)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = id,
                        onValueChange = {
                            if (isNewPlan) {
                                if (deltaDir == AssemblyPlanDefaults.defaultDeltaDir(id)) {
                                    deltaDir = AssemblyPlanDefaults.defaultDeltaDir(it)
                                }
                                id = it
                            }
                        },
                        enabled = isNewPlan,
                        label = { Text(if (isNewPlan) stringResource(R.string.plan_ui_id_new) else stringResource(R.string.plan_ui_id_fixed)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }

            // 2. Target Apps & Policy
            item(key = "editor-apps") {
                EditorAppList(apps, availableApps, appListState, selectedPackages) { pkg, enabled ->
                    targets = appGroups.toggle(targets, pkg, enabled)
                }
            }
            item(key = "editor-baseline") {
                EditorCard(
                    stringResource(R.string.plan_ui_overrides),
                    stringResource(R.string.plan_ui_copies, overrides.size + if (mntinfo.isNotBlank() || draft != null) 1 else 0),
                ) {
                    Text(
                        stringResource(R.string.plan_ui_replacements),
                        color = UiMuted,
                        fontSize = 12.sp,
                        lineHeight = 17.sp,
                    )
                    // 1. Special /proc/self/mountinfo entry (also drives devmap + derived mounts)
                    Column(
                        Modifier.fillMaxWidth().clip(RoundedCornerShape(12.dp))
                            .background(Color(0xFFF6F9F8))
                            .clickable { editingBaseline = true }
                            .padding(12.dp),
                        verticalArrangement = Arrangement.spacedBy(3.dp),
                    ) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Text(
                                BaselineRepository.MOUNTINFO_TARGET,
                                Modifier.weight(1f),
                                color = UiInk,
                                fontSize = 13.sp,
                                fontWeight = FontWeight.SemiBold,
                                fontFamily = FontFamily.Monospace,
                            )
                            Text(
                                if (draft != null) stringResource(R.string.plan_ui_draft) else if (mntinfo.isNotBlank()) stringResource(R.string.plan_ui_edit_link) else stringResource(R.string.plan_ui_new_link),
                                color = UiMint,
                                fontSize = 12.sp,
                            )
                        }
                        Text(
                            stringResource(R.string.plan_ui_table_note),
                            color = UiMint,
                            fontSize = 11.sp,
                        )
                        Text(
                            mntinfo.ifBlank { stringResource(R.string.plan_ui_default_mountinfo) },
                            color = UiMuted,
                            fontSize = 11.sp,
                            fontFamily = FontFamily.Monospace,
                        )
                        if (draft != null) {
                            TextButton(
                                onClick = { draft = null },
                                contentPadding = PaddingValues(0.dp),
                            ) { Text(stringResource(R.string.plan_ui_discard), fontSize = 12.sp, color = UiRose) }
                        }
                    }

                    // 2. Generic custom file overrides
                    overrides.forEach { ov ->
                        val hasDraft = ov.targetPath in overrideDrafts
                        Column(
                            Modifier.fillMaxWidth().clip(RoundedCornerShape(12.dp))
                                .background(Color(0xFFF6F9F8))
                                .clickable { editingOverrideTarget = ov.targetPath }
                                .padding(12.dp),
                            verticalArrangement = Arrangement.spacedBy(3.dp),
                        ) {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Text(
                                    ov.targetPath,
                                    Modifier.weight(1f),
                                    color = UiInk,
                                    fontSize = 13.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    fontFamily = FontFamily.Monospace,
                                )
                                Text(
                                    if (hasDraft) stringResource(R.string.plan_ui_draft) else stringResource(R.string.plan_ui_edit_link),
                                    color = UiMint,
                                    fontSize = 12.sp,
                                )
                            }
                            Text(
                                if (hasDraft) stringResource(R.string.plan_ui_draft_bytes, overrideDrafts[ov.targetPath]?.toByteArray()?.size ?: 0)
                                else "← ${ov.sourcePath}",
                                color = UiMuted,
                                fontSize = 11.sp,
                                fontFamily = FontFamily.Monospace,
                            )
                        }
                    }

                    OutlinedButton(
                        onClick = { addingOverride = true },
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.plan_ui_add_file)) }

                    Text(stringResource(R.string.plan_ui_templates), fontSize = 12.sp, fontWeight = FontWeight.SemiBold, color = UiInk)
                    Text(
                        stringResource(R.string.plan_ui_template_note),
                        fontSize = 11.sp,
                        color = UiMuted,
                        lineHeight = 16.sp,
                    )
                    Row(
                        Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        StaticAttributeTemplates.templates.forEach { tpl ->
                            OutlinedButton(
                                onClick = {
                                    val content = tpl.contentProvider()
                                    overrideDrafts = overrideDrafts + (tpl.targetPath to content)
                                    overrides = overrides.filterNot { it.targetPath == tpl.targetPath } +
                                        FileOverride(tpl.targetPath, "")
                                    editingOverrideTarget = tpl.targetPath
                                },
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                            ) {
                                Text(tpl.label, fontSize = 12.sp, maxLines = 1)
                            }
                        }
                    }
                }
            }

            item(key = "editor-nodes") {
                EditorCard(stringResource(R.string.plan_ui_node_header), stringResource(R.string.plan_ui_pending, nodeDrafts.size)) {
                    Text(stringResource(R.string.plan_ui_node_note),
                        color = UiMuted, fontSize = 12.sp, lineHeight = 17.sp)
                    val saved = instances.flatMap { it.nodeEdits }.toSet()
                    val paths = (nodeDrafts.keys + saved + overrides.map { it.targetPath }).filter {
                        it in nodeDrafts || runCatching {
                            NodeTables.validatePath(it, BaselineRepository.matchingInstance(instances, it)?.scope)
                        }.isSuccess
                    }
                    paths.forEach { path ->
                        val edit = nodeDrafts[path]
                        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(path, fontFamily = FontFamily.Monospace, fontSize = 13.sp)
                                Text(if (edit == null) (if (path in saved) stringResource(R.string.plan_ui_saved_node) else stringResource(R.string.plan_ui_linked_file)) else
                                    "${if (edit.created) stringResource(R.string.plan_ui_created) else stringResource(R.string.plan_ui_modified)} · ${edit.permissions} · ${edit.fields[4]}:${edit.fields[5]}",
                                    color = UiMint, fontSize = 12.sp)
                            }
                            TextButton(onClick = { nodeRequest = NodeRequest(path) }) { Text(stringResource(R.string.plan_ui_edit)) }
                            if (edit != null && !edit.linked) {
                                TextButton(onClick = { nodeDrafts = nodeDrafts - path }) { Text(stringResource(R.string.plan_ui_undo), color = UiRose) }
                            }
                        }
                    }
                    OutlinedButton(onClick = { nodeRequest = NodeRequest() }, modifier = Modifier.fillMaxWidth()) {
                        Text(stringResource(R.string.plan_ui_add_node))
                    }
                }
            }

            // 3. Base Image
            item {
                EditorCard(stringResource(R.string.plan_ui_snapshot), baseImg.substringAfterLast('/')) {
                    OutlinedTextField(
                        value = baseImg,
                        onValueChange = { baseImg = it },
                        label = { Text(stringResource(R.string.plan_ui_image_path)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = baseMp,
                        onValueChange = { baseMp = it },
                        label = { Text(stringResource(R.string.plan_ui_image_mount)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = baseMd5,
                        onValueChange = { baseMd5 = it },
                        label = { Text(stringResource(R.string.plan_ui_optional_md5)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }

            // 4. Mount Instances
            item {
                EditorCard(stringResource(R.string.plan_ui_mounts), stringResource(R.string.plan_ui_regions, instances.size)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text(stringResource(R.string.plan_ui_static), color = UiInk)
                            Text(stringResource(R.string.plan_ui_static_note), color = UiMuted, fontSize = 12.sp)
                        }
                        Switch(checked = mergeStatic, onCheckedChange = {
                            mergeStatic = it
                            if (!it) {
                                mergeProcSys = false
                                mergeDataStorage = false
                                replaceApkBind = false
                                replaceSystemPassthrough = false
                            }
                        })
                    }
                    if (mergeStatic) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(stringResource(R.string.plan_ui_proc_sys), color = UiInk)
                                Text(stringResource(R.string.plan_ui_proc_sys_note), color = UiMuted, fontSize = 12.sp)
                            }
                            Switch(checked = mergeProcSys, onCheckedChange = {
                                mergeProcSys = it
                                if (!it) {
                                    mergeDataStorage = false
                                    replaceApkBind = false
                                    replaceSystemPassthrough = false
                                }
                            })
                        }
                    }
                    if (mergeStatic && mergeProcSys) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(stringResource(R.string.plan_ui_data_storage), color = UiInk)
                                Text(stringResource(R.string.plan_ui_data_storage_note), color = UiMuted, fontSize = 12.sp)
                            }
                            Switch(checked = mergeDataStorage, onCheckedChange = {
                                mergeDataStorage = it
                                if (!it) {
                                    replaceApkBind = false
                                    replaceSystemPassthrough = false
                                }
                            })
                        }
                    }
                    if (mergeStatic && mergeProcSys && mergeDataStorage) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(stringResource(R.string.plan_ui_apk), color = UiInk)
                                Text(stringResource(R.string.plan_ui_apk_note), color = UiMuted, fontSize = 12.sp)
                            }
                            Switch(checked = replaceApkBind, onCheckedChange = { replaceApkBind = it })
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(stringResource(R.string.plan_ui_system), color = UiInk)
                                Text(stringResource(R.string.plan_ui_system_note), color = UiMuted, fontSize = 12.sp)
                            }
                            Switch(checked = replaceSystemPassthrough, onCheckedChange = { replaceSystemPassthrough = it })
                        }
                        if (replaceSystemPassthrough) {
                            Column(
                                Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                                    .background(Color(0xFFF6F9F8)).padding(10.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Text(stringResource(R.string.plan_ui_hide_paths), fontWeight = FontWeight.SemiBold, fontSize = 13.sp, color = UiInk)
                                Text(stringResource(R.string.plan_ui_hide_note), color = UiMuted, fontSize = 11.sp)
                                ptHides.forEach { hidePath ->
                                    Row(
                                        Modifier.fillMaxWidth(),
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Text(
                                            hidePath,
                                            Modifier.weight(1f),
                                            fontSize = 12.sp,
                                            color = UiInk,
                                            fontFamily = FontFamily.Monospace,
                                        )
                                        TextButton(onClick = { ptHides = ptHides.filterNot { it == hidePath } }) {
                                            Text(stringResource(R.string.plan_ui_remove), color = UiRose, fontSize = 12.sp)
                                        }
                                    }
                                }
                                Row(
                                    Modifier.fillMaxWidth(),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    OutlinedTextField(
                                        value = newPtHide,
                                        onValueChange = { newPtHide = it },
                                        placeholder = { Text("/sys/class/net/tun0", fontSize = 12.sp) },
                                        singleLine = true,
                                        modifier = Modifier.weight(1f),
                                    )
                                    OutlinedButton(
                                        enabled = newPtHide.trim().startsWith("/"),
                                        onClick = {
                                            val clean = normalizePosixPath(newPtHide)
                                            if (clean.isNotEmpty() && clean !in ptHides) {
                                                ptHides = ptHides + clean
                                            }
                                            newPtHide = ""
                                        },
                                    ) { Text(stringResource(R.string.plan_ui_hide)) }
                                }
                                StaticAttributeTemplates.netHideConsistencyWarnings(ptHides).forEach { warn ->
                                    Text(warn, color = UiAmber, fontSize = 11.sp, lineHeight = 15.sp)
                                }
                            }
                        }
                    }
                    OutlinedTextField(
                        value = mntinfo,
                        onValueChange = { mntinfo = it },
                        enabled = draft == null,
                        supportingText = {
                            if (draft != null) Text(stringResource(R.string.plan_ui_pending_table))
                        },
                        label = { Text(stringResource(R.string.plan_ui_mountinfo_path)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = servelist,
                        onValueChange = { servelist = it },
                        label = { Text(stringResource(R.string.plan_ui_servelist_path)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )

                    val snapshotBase = AssemblyPlanDefaults.snapshotBase
                    val snapshots = AssemblyPlanDefaults.withPartitionSnapshots(instances, liveBinds)
                    fun useSnapshot(reset: Boolean) {
                        baseImg = snapshotBase.imagePath
                        baseMp = snapshotBase.mountPoint
                        baseMd5 = snapshotBase.expectedMd5
                        instances = if (reset) AssemblyPlanDefaults.standardInstances() else snapshots.first
                        liveBinds = snapshots.second
                    }
                    FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(stringResource(R.string.plan_ui_mount_regions, instances.size), Modifier.align(Alignment.CenterVertically), fontWeight = FontWeight.SemiBold, color = UiInk)
                        TextButton(onClick = { useSnapshot(true) }) { Text(stringResource(R.string.plan_ui_reset_instances)) }
                        OutlinedButton(onClick = { addingInstance = true }) { Text(stringResource(R.string.plan_ui_add_instance)) }
                    }
                    if (snapshots.first != instances || snapshots.second != liveBinds ||
                        baseImg != snapshotBase.imagePath || baseMp != snapshotBase.mountPoint) {
                        OutlinedButton(onClick = { useSnapshot(false) }) { Text(stringResource(R.string.plan_ui_switch_snapshot)) }
                        Text(stringResource(R.string.plan_ui_switch_note),
                            color = UiMuted, fontSize = 12.sp)
                    } else {
                        Text(stringResource(R.string.plan_ui_snapshot_note),
                            color = UiMuted, fontSize = 12.sp)
                    }

                    instances.forEachIndexed { idx, inst ->
                        Row(
                            Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                                .background(Color(0xFFF6F9F8)).padding(10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                Text(
                                    "${inst.scope} → /mnt/.new${inst.targetSubpath}",
                                    fontWeight = FontWeight.SemiBold,
                                    fontSize = 13.sp,
                                    color = UiInk,
                                )
                                Text(inst.nodes, fontSize = 11.sp, color = UiMuted, fontFamily = FontFamily.Monospace)
                                Text(
                                    "live=${inst.live.ifEmpty { "—" }} · servelist=${inst.useServelist}",
                                    fontSize = 11.sp,
                                    color = UiMuted,
                                )
                            }
                            TextButton(onClick = { editingInstanceIndex = idx }) { Text(stringResource(R.string.plan_ui_edit)) }
                            if (instances.size > 1) {
                                TextButton(onClick = { instances = instances.filterIndexed { i, _ -> i != idx } }) {
                                    Text(stringResource(R.string.plan_ui_remove), color = UiRose)
                                }
                            }
                        }
                    }
                }
            }

            item(key = "editor-dyn-space-bootid") {
                EditorCard(stringResource(R.string.plan_ui_dynamic_header), stringResource(R.string.plan_ui_kernel_settings)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Per-view UTS（uname -r / -v）", fontWeight = FontWeight.SemiBold, fontSize = 13.sp, color = UiInk)
                            Text(stringResource(R.string.plan_ui_uts_note), color = UiMuted, fontSize = 11.sp)
                        }
                        Switch(checked = utsEnabled, onCheckedChange = { utsEnabled = it })
                    }
                    if (utsEnabled) {
                        OutlinedTextField(
                            value = utsRelease,
                            onValueChange = { utsRelease = it },
                            label = { Text(stringResource(R.string.plan_ui_release)) },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                            textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                        )
                        OutlinedTextField(
                            value = utsVersion,
                            onValueChange = { utsVersion = it },
                            label = { Text(stringResource(R.string.plan_ui_version)) },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                            textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                        )
                        OutlinedButton(onClick = {
                            utsRelease = "6.1.172-android14-11-isolview"
                            utsVersion = "#1 SMP PREEMPT Thu Jan 1 00:00:00 UTC 1970"
                        }) { Text(stringResource(R.string.plan_ui_use_template)) }
                    }
                    HorizontalDivider(color = UiBorder)
                    Text(stringResource(R.string.plan_ui_shared_boot), fontWeight = FontWeight.SemiBold, fontSize = 13.sp, color = UiInk)
                    Text(
                        stringResource(R.string.plan_ui_boot_note),
                        color = UiMuted,
                        fontSize = 11.sp,
                        lineHeight = 16.sp,
                    )
                    OutlinedTextField(
                        value = bootId,
                        onValueChange = { bootId = it },
                        label = { Text(stringResource(R.string.plan_ui_boot_uuid)) },
                        placeholder = { Text("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", fontSize = 12.sp) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                        textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        OutlinedButton(onClick = { bootId = StaticAttributeTemplates.generateBootId().trim() }) {
                            Text(stringResource(R.string.plan_ui_random))
                        }
                        TextButton(
                            enabled = bootId.isNotBlank(),
                            onClick = { bootId = "" },
                        ) { Text(stringResource(R.string.plan_ui_clear), color = UiRose) }
                    }

                    HorizontalDivider(color = UiBorder)
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text(stringResource(R.string.plan_ui_offsets), color = UiInk, fontWeight = FontWeight.SemiBold)
                            Text(stringResource(R.string.plan_ui_offsets_note), color = UiMuted, fontSize = 12.sp)
                        }
                        Switch(checked = dynEnabled, onCheckedChange = { dynEnabled = it })
                    }
                    if (dynEnabled) {
                        if (overrides.any { it.targetPath == "/proc/meminfo" }) {
                            Text(
                                stringResource(R.string.plan_ui_memory_conflict),
                                color = UiAmber,
                                fontSize = 11.sp,
                                lineHeight = 16.sp,
                            )
                        }
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedTextField(
                                value = dynMemMb,
                                onValueChange = { dynMemMb = it },
                                label = { Text(stringResource(R.string.plan_ui_memory_mb)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = dynUptimeOff,
                                onValueChange = { dynUptimeOff = it },
                                label = { Text(stringResource(R.string.plan_ui_uptime_sec)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedTextField(
                                value = dynBattCap,
                                onValueChange = { dynBattCap = it },
                                label = { Text(stringResource(R.string.plan_ui_battery_pct)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = dynTempOff,
                                onValueChange = { dynTempOff = it },
                                label = { Text(stringResource(R.string.plan_ui_temp_mc)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = dynGpuBias,
                                onValueChange = { dynGpuBias = it },
                                label = { Text("GPU +%") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                        }
                    }

                    HorizontalDivider(color = UiBorder)
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text(stringResource(R.string.plan_ui_virtual_pool), color = UiInk, fontWeight = FontWeight.SemiBold)
                            Text(stringResource(R.string.plan_ui_pool_note), color = UiMuted, fontSize = 12.sp)
                        }
                        Switch(checked = spaceEnabled, onCheckedChange = { spaceEnabled = it })
                    }
                    if (spaceEnabled) {
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedTextField(
                                value = spaceTotalMb,
                                onValueChange = { spaceTotalMb = it },
                                label = { Text(stringResource(R.string.plan_ui_total_mb)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = spaceBaseMb,
                                onValueChange = { spaceBaseMb = it },
                                label = { Text(stringResource(R.string.plan_ui_base_mb)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = spaceRsvMb,
                                onValueChange = { spaceRsvMb = it },
                                label = { Text(stringResource(R.string.plan_ui_reserved_mb)) },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(stringResource(R.string.plan_ui_enforce), color = UiInk, fontSize = 13.sp)
                                Text(stringResource(R.string.plan_ui_enforce_note), color = UiMuted, fontSize = 11.sp)
                            }
                            Switch(checked = spaceEnforce, onCheckedChange = { spaceEnforce = it })
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text(stringResource(R.string.plan_ui_physical), color = UiInk, fontSize = 13.sp)
                                Text(stringResource(R.string.plan_ui_physical_note), color = UiMuted, fontSize = 11.sp)
                            }
                            Switch(checked = spaceClampPhys, onCheckedChange = { spaceClampPhys = it })
                        }
                    }
                }
            }

            item(key = "default-binds") {
                val previewMounts = initialPlan.mounts.copy(
                    liveBinds = liveBinds,
                    replaceApkBind = replaceApkBind,
                    replaceSystemPassthrough = replaceSystemPassthrough,
                )
                DefaultBindingsCard(
                    PlanScriptBuilder.effectiveLiveBinds(previewMounts),
                    storageFaces,
                    selectedPackages.toList(),
                )
            }

            item {
                val activeOtherBinds = liveBinds.mapIndexedNotNull { idx, bind ->
                    val delegated = replaceSystemPassthrough &&
                        (PlanScriptBuilder.systemPassthroughRule(bind) != null || bind.destination == "/proc/sys/kernel/random/boot_id")
                    if (bind.isAppDefault() || delegated) null else idx to bind
                }
                val delegatedCount = if (replaceSystemPassthrough) {
                    liveBinds.count { bind ->
                        PlanScriptBuilder.systemPassthroughRule(bind) != null || bind.destination == "/proc/sys/kernel/random/boot_id"
                    }
                } else {
                    0
                }
                EditorCard(stringResource(R.string.plan_ui_live), stringResource(R.string.plan_ui_custom_rules, activeOtherBinds.size)) {
                    FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(stringResource(R.string.plan_ui_rules, activeOtherBinds.size), Modifier.align(Alignment.CenterVertically), fontWeight = FontWeight.SemiBold, color = UiInk)
                        TextButton(onClick = {
                            liveBinds = AssemblyPlanDefaults.standardLiveBinds(instances).filterNot { it.isAppDefault() } +
                                liveBinds.filter { it.isAppDefault() }
                        }) {
                            Text(stringResource(R.string.plan_ui_reset_rules))
                        }
                        OutlinedButton(onClick = { addingBind = true }) { Text(stringResource(R.string.plan_ui_add_bind)) }
                    }

                    activeOtherBinds.forEach { (idx, bind) ->
                        Row(
                            Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                                .background(Color(0xFFF6F9F8))
                                .padding(horizontal = 10.dp, vertical = 6.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                bind.description(),
                                Modifier.weight(1f),
                                fontSize = 12.sp,
                                color = UiInk,
                                fontFamily = FontFamily.Monospace,
                            )
                            TextButton(onClick = { editingBindIndex = idx }) { Text(stringResource(R.string.plan_ui_modify)) }
                            TextButton(onClick = { liveBinds = liveBinds.filterIndexed { i, _ -> i != idx } }) {
                                Text(stringResource(R.string.plan_ui_remove), color = UiRose)
                            }
                        }
                    }

                    if (delegatedCount > 0) {
                        Text(
                            stringResource(R.string.plan_ui_delegated, delegatedCount),
                            color = UiMuted,
                            fontSize = 11.sp,
                            lineHeight = 16.sp,
                        )
                    }
                }
            }

            // 6. Delta & Options
            item {
                EditorCard(stringResource(R.string.plan_ui_writable), deltaDir) {
                    OutlinedTextField(
                        value = deltaDir,
                        onValueChange = { deltaDir = it },
                        label = { Text(stringResource(R.string.plan_ui_delta_path)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = deltaCtx,
                        onValueChange = { deltaCtx = it },
                        label = { Text(stringResource(R.string.plan_ui_selinux)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }
            item {
                EditorCard(stringResource(R.string.plan_ui_options), stringResource(R.string.plan_ui_stop_when)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text(stringResource(R.string.plan_ui_stop_mount), Modifier.weight(1f), color = UiInk, fontSize = 14.sp)
                        Switch(checked = stopAfterMount, onCheckedChange = { stopAfterMount = it })
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text(stringResource(R.string.plan_ui_stop_unmount), Modifier.weight(1f), color = UiInk, fontSize = 14.sp)
                        Switch(checked = stopBeforeUmount, onCheckedChange = { stopBeforeUmount = it })
                    }
                }
            }

            if (validationErrors.isNotEmpty()) {
                item {
                    Column(
                        Modifier.fillMaxWidth().clip(UiSubPanel)
                            .background(UiRose.copy(alpha = 0.09f))
                            .border(1.dp, UiRose.copy(alpha = 0.35f), UiSubPanel)
                            .padding(14.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(stringResource(R.string.plan_ui_fix), color = UiRose, fontWeight = FontWeight.Bold, fontSize = 13.sp)
                        validationErrors.forEach { err ->
                            Text("• $err", color = UiRose, fontSize = 12.sp)
                        }
                    }
                }
            }

            item {
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    OutlinedButton(onClick = onCancel, modifier = Modifier.weight(1f)) {
                        Text(stringResource(R.string.plan_ui_cancel))
                    }
                    Button(onClick = ::trySave, modifier = Modifier.weight(1.4f)) {
                        Text(stringResource(R.string.plan_ui_save))
                    }
                }
            }
        }

        if (editingBaseline) {
            BaselineEditorScreen(
                planId = id.trim(), path = normalizePosixPath(mntinfo), draft = draft,
                onApply = { draft = it; editingBaseline = false },
                onDismiss = { editingBaseline = false },
            )
        }
        editingOverrideTarget?.let { tgt ->
            val entry = overrides.firstOrNull { it.targetPath == tgt }
            FileOverrideEditorScreen(
                planId = id.trim(),
                targetPath = tgt,
                sourcePath = entry?.sourcePath.orEmpty(),
                initialDraft = overrideDrafts[tgt],
                onApply = { content ->
                    overrideDrafts = overrideDrafts + (tgt to content)
                    nodeDrafts[tgt]?.takeIf { it.created }?.let { edit ->
                        nodeDrafts = nodeDrafts + (tgt to edit.sized(content.toByteArray().size.toLong()))
                    }
                    editingOverrideTarget = null
                },
                onDelete = {
                    overrides = overrides.filterNot { it.targetPath == tgt }
                    overrideDrafts = overrideDrafts - tgt
                    if (nodeDrafts[tgt]?.linked == true || instances.any { tgt in it.addedNodes }) {
                        nodeDrafts = nodeDrafts - tgt
                    }
                    editingOverrideTarget = null
                },
                onDismiss = {
                    if (entry != null && entry.sourcePath.isBlank() && tgt !in overrideDrafts) {
                        overrides = overrides.filterNot { it.targetPath == tgt }
                        if (nodeDrafts[tgt]?.linked == true) nodeDrafts = nodeDrafts - tgt
                    }
                    editingOverrideTarget = null
                },
            )
        }
    }
}

@Composable
internal fun OverrideEditorPage(onBack: () -> Unit, content: @Composable () -> Unit) {
    BackHandler(onBack = onBack)
    val visible = remember { MutableTransitionState(false).apply { targetState = true } }
    AnimatedVisibility(
        visibleState = visible,
        enter = slideInHorizontally(tween(300)) { width -> width },
        modifier = Modifier.fillMaxSize(),
    ) {
        // The scaffold already consumes all insets but only pads the top and sides.
        Box(Modifier.fillMaxSize().background(MaterialTheme.colorScheme.background)
            .padding(bottom = WindowInsets.navigationBars.asPaddingValues().calculateBottomPadding())) {
            content()
        }
    }
}

@Composable
private fun EditorCard(title: String, summary: String? = null, content: @Composable ColumnScope.() -> Unit) {
    var expanded by rememberSaveable { mutableStateOf(false) }
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface).border(1.dp, UiBorder, UiPanel),
    ) {
        if (summary == null) {
            Text(title, Modifier.padding(start = 18.dp, top = 16.dp, bottom = 12.dp),
                color = UiInk, fontWeight = FontWeight.Bold, fontSize = 17.sp)
            EditorFields(content)
        } else {
            ExpandableSection(
                title = title,
                expanded = expanded,
                onToggle = { expanded = !expanded },
                headerPadding = PaddingValues(horizontal = 18.dp, vertical = 15.dp),
                heading = {
                    Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text(title, color = UiInk, fontWeight = FontWeight.Bold, fontSize = 17.sp)
                        if (summary.isNotBlank()) Text(summary, color = UiMuted, fontSize = 12.sp)
                    }
                },
            ) { EditorFields(content) }
        }
    }
}

@Composable
private fun EditorFields(content: @Composable ColumnScope.() -> Unit) {
    Column(
        Modifier.fillMaxWidth().padding(start = 18.dp, end = 18.dp, bottom = 18.dp),
        verticalArrangement = Arrangement.spacedBy(11.dp),
        content = content,
    )
}

@Composable
private fun InstanceEditDialog(
    initial: PlanInstance,
    onDismiss: () -> Unit,
    onConfirm: (PlanInstance) -> Unit,
) {
    var scope by remember(initial) { mutableStateOf(initial.scope) }
    var subpath by remember(initial) { mutableStateOf(initial.targetSubpath) }
    val managed = initial.nodeEdits.isNotEmpty() || initial.addedNodes.isNotEmpty()
    var nodes by remember(initial) {
        mutableStateOf(if (managed) initial.nodeRecipe?.source.orEmpty() else initial.nodes)
    }
    var live by remember(initial) { mutableStateOf(initial.live) }
    var useServelist by remember(initial) { mutableStateOf(initial.useServelist) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.plan_ui_instance_title)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(scope, { scope = it }, label = { Text(stringResource(R.string.plan_ui_scope)) }, singleLine = true)
                OutlinedTextField(subpath, { subpath = it }, label = { Text(stringResource(R.string.plan_ui_subpath)) }, singleLine = true)
                OutlinedTextField(nodes, { nodes = it }, label = { Text(if (managed) stringResource(R.string.plan_ui_original_table) else stringResource(R.string.plan_ui_nodes)) }, singleLine = true)
                OutlinedTextField(live, { live = it }, label = { Text(stringResource(R.string.plan_ui_live_path)) }, singleLine = true)
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text(stringResource(R.string.plan_ui_enable_serve), Modifier.weight(1f))
                    Switch(checked = useServelist, onCheckedChange = { useServelist = it })
                }
            }
        },
        confirmButton = {
            Button(enabled = !managed || (nodes.startsWith("/") && nodes.trim() != initial.nodes &&
                scope.trim() == initial.scope), onClick = {
                val updated = PlanInstance(scope.trim(), subpath.trim(), nodes.trim(), live.trim(), useServelist)
                onConfirm(if (managed) initial.copy(
                    targetSubpath = updated.targetSubpath, live = updated.live, useServelist = updated.useServelist,
                    nodeRecipe = (initial.nodeRecipe ?: NodeRecipe(updated.nodes)).copy(source = updated.nodes),
                ) else updated)
            }) { Text(stringResource(R.string.plan_ui_ok)) }
        },
        dismissButton = { TextButton(onClick = onDismiss) { Text(stringResource(R.string.plan_ui_cancel)) } },
    )
}

@Composable
private fun LiveBindEditDialog(
    initial: LiveBind,
    deltaDir: String,
    onDismiss: () -> Unit,
    onConfirm: (LiveBind) -> Unit,
) {
    var mode by remember(initial) { mutableStateOf(initial.mode) }
    var src by remember(initial) { mutableStateOf(initial.source) }
    var dst by remember(initial) { mutableStateOf(initial.destination) }
    val scope = rememberCoroutineScope()
    val updated = LiveBind(mode, normalizePosixPath(src), normalizePosixPath(dst))
    var busy by remember { mutableStateOf(false) }
    var missing by remember(updated) { mutableStateOf(false) }
    var error by remember(updated) { mutableStateOf<String?>(null) }

    fun checkSource(create: Boolean) {
        busy = true
        error = null
        scope.launch {
            val result = PlanExecutor.checkBindSource(updated, deltaDir, create)
            busy = false
            when (result) {
                PlanExecutor.SourceCheck.Ready -> onConfirm(updated)
                PlanExecutor.SourceCheck.Missing -> missing = true
                is PlanExecutor.SourceCheck.Failed -> {
                    missing = false
                    error = "${updated.source} → ${updated.destination}\n${result.reason}"
                }
            }
        }
    }

    fun cancel() {
        if (busy) return
        if (missing) missing = false else onDismiss()
    }

    AlertDialog(
        onDismissRequest = { cancel() },
        title = { Text(if (missing) stringResource(R.string.plan_ui_create_missing) else stringResource(R.string.plan_ui_configure_bind)) },
        text = {
            if (missing) {
                Text(stringResource(R.string.plan_ui_create_note, updated.source))
            } else {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        FilterChip(enabled = !busy, selected = mode == "rbind", onClick = { mode = "rbind" }, label = { Text("rbind") })
                        FilterChip(enabled = !busy, selected = mode == "bind", onClick = { mode = "bind" }, label = { Text("bind") })
                    }
                    OutlinedTextField(src, { src = it }, enabled = !busy, label = { Text(stringResource(R.string.plan_ui_src)) }, singleLine = true)
                    OutlinedTextField(dst, { dst = it }, enabled = !busy, label = { Text(stringResource(R.string.plan_ui_dst)) }, singleLine = true)
                    error?.let { Text(it, color = UiRose, fontSize = 13.sp) }
                }
            }
        },
        confirmButton = {
            Button(
                enabled = !busy && updated.source.isNotEmpty() && updated.destination.isNotEmpty() && !updated.isAppDefault(),
                onClick = { checkSource(create = missing) },
            ) {
                Text(when {
                    busy -> if (missing) stringResource(R.string.plan_ui_creating) else stringResource(R.string.plan_ui_validating)
                    missing -> stringResource(R.string.plan_ui_confirm_create)
                    else -> stringResource(R.string.plan_ui_ok)
                })
            }
        },
        dismissButton = { TextButton(enabled = !busy, onClick = { cancel() }) { Text(stringResource(R.string.plan_ui_cancel)) } },
    )
}
