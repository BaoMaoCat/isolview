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
                TextButton(onClick = onDismissBanner) { Text("知道了") }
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
                label = "状态卡下方的执行进度",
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
                Text("视图详情", color = UiMint, fontSize = 12.sp, fontWeight = FontWeight.Bold)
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
            FilledTonalButton(enabled = !busy, onClick = onEdit) { Text("编辑视图") }
            OutlinedButton(enabled = !busy, onClick = onDuplicate) { Text("复制") }
            OutlinedButton(enabled = !busy, onClick = onOpenJson) { Text("JSON 导入/导出") }
            if (onDelete != null) {
                TextButton(
                    enabled = !busy,
                    onClick = onDelete,
                    colors = ButtonDefaults.textButtonColors(contentColor = UiRose),
                ) {
                    Text("删除视图")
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
            Quad("读取回读中", "正在读取设备状态", "正在读取 /proc/isolation/status，若弹出 Root 授权请允许。", UiMuted)
        is PlanRuntimeEvaluation.Unmounted -> {
            val extra = if (evaluation.residualConfigTargets > 0) {
                "（内核尚存 ${evaluation.residualConfigTargets} 条全局策略）"
            } else {
                ""
            }
            Quad("UNMOUNTED", "未装配", "视图已保存，当前未装配$extra", UiAmber)
        }
        is PlanRuntimeEvaluation.MountedMatched ->
            Quad(
                "MOUNTED_MATCHED",
                "已装配",
                "已装配（视图 ${evaluation.viewInode}，${evaluation.instanceCount}/${evaluation.totalPlannedInstances} 实例，${evaluation.activeTargetCount}/${evaluation.totalPlannedTargets} 目标生效）",
                UiMint,
            )
        is PlanRuntimeEvaluation.MountedDrift ->
            Quad(
                "MOUNTED_DRIFT",
                "配置已漂移",
                evaluation.candidateViewInode?.let { "视图 $it 与已保存的配置不一致" } ?: "未确认当前方案的运行实例",
                UiAmber,
            )
        is PlanRuntimeEvaluation.Unavailable ->
            Quad(
                "UNAVAILABLE",
                "隔离内核未就绪",
                "隔离内核未就绪 / 无 root 权限（${evaluation.reason}）",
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
            Text("实时状态机 · $badge", Modifier.weight(1f), color = accent, fontSize = 12.sp, fontWeight = FontWeight.Bold)
            TextButton(
                enabled = !busy,
                onClick = onRefresh,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
            ) {
                Text("刷新回读", fontSize = 12.sp)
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
                Text("差异项高亮（回读比对）", color = accent, fontSize = 12.sp, fontWeight = FontWeight.Bold)
                evaluation.drifts.forEach { drift ->
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text("• ${drift.category}：", color = UiInk, fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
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
                        Text(if (busy) "执行中…" else "装配")
                    }
                }
                is PlanRuntimeEvaluation.MountedMatched -> {
                    Button(
                        enabled = !busy,
                        onClick = onUmount,
                        colors = ButtonDefaults.buttonColors(containerColor = UiRose),
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (busy) "执行中…" else "拆卸")
                    }
                    OutlinedButton(
                        enabled = !busy,
                        onClick = onMount,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("重新装配")
                    }
                }
                is PlanRuntimeEvaluation.MountedDrift -> {
                    Button(
                        enabled = !busy,
                        onClick = onMount,
                        modifier = Modifier.weight(1.2f),
                    ) {
                        Text(if (busy) "执行中…" else "按本视图重新装配")
                    }
                    OutlinedButton(
                        enabled = !busy,
                        onClick = onUmount,
                        modifier = Modifier.weight(0.9f),
                    ) {
                        Text("拆卸当前视图")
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
                        Text("装配")
                    }
                    OutlinedButton(
                        enabled = !busy,
                        onClick = onRefresh,
                    ) {
                        Text("重试回读")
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
                "${report.operation.label}进度 · ${report.planName}",
                Modifier.weight(1f),
                color = UiInk,
                fontWeight = FontWeight.Bold,
                fontSize = 16.sp,
            )
            if (onDismiss != null) {
                TextButton(onClick = onDismiss) { Text("收起") }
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
                Text(if (showLogs) "隐藏终端输出 (${report.logs.size} 行)" else "查看终端输出 (${report.logs.size} 行)")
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
            Text("视图实时资源", Modifier.weight(1f), color = UiInk, fontSize = 15.sp, fontWeight = FontWeight.Bold)
            Text(
                "视图进程驱动 · 5s",
                color = UiMint,
                fontSize = 11.sp,
                fontWeight = FontWeight.Medium,
            )
        }

        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                Text("虚拟内存", Modifier.weight(1f), color = UiMuted, fontSize = 12.sp)
                Text(
                    "${formatGib(memUsedKb)} / ${formatGib(telemetry.memTotalKb)}",
                    color = UiInk,
                    fontSize = 12.sp,
                    fontFamily = FontFamily.Monospace,
                )
            }
            ResourceMeterBar(memFrac, high = memFrac > 0.85f)
            Text(
                "可用 ${formatGib(telemetry.memAvailKb)} · 空闲 ${formatGib(telemetry.memFreeKb)} · Anon ${telemetry.anonKb / 1024L} MiB",
                color = UiMuted,
                fontSize = 11.sp,
                fontFamily = FontFamily.Monospace,
            )
        }

        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            FreqChip("小核 p0", telemetry.cpu0Khz, Modifier.weight(1f))
            FreqChip("中核 p4", telemetry.cpu4Khz, Modifier.weight(1f))
            FreqChip("大核 p8", telemetry.cpu8Khz, Modifier.weight(1f))
            FreqChip("GPU", telemetry.gpuKhz, Modifier.weight(1f))
        }

        if (telemetry.storageTotalKb > 0L) {
            val stUsedKb = (telemetry.storageTotalKb - telemetry.storageAvailKb).coerceAtLeast(0L)
            val stFrac = stUsedKb.toFloat() / telemetry.storageTotalKb.toFloat()
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                    Text("虚拟存储 /data", Modifier.weight(1f), color = UiMuted, fontSize = 12.sp)
                    Text(
                        "${formatGib(stUsedKb)} / ${formatGib(telemetry.storageTotalKb)}",
                        color = UiInk,
                        fontSize = 12.sp,
                        fontFamily = FontFamily.Monospace,
                    )
                }
                ResourceMeterBar(stFrac, high = stFrac > 0.90f)
                Text(
                    "可用 ${formatGib(telemetry.storageAvailKb)}",
                    color = UiMuted,
                    fontSize = 11.sp,
                    fontFamily = FontFamily.Monospace,
                )
            }
        }

        if (telemetry.utsRelease.isNotBlank()) {
            SummaryRow("视图内核", telemetry.utsRelease)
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
        SummaryRow("视图挂载表", plan.mounts.mntinfo.ifBlank { "未配置（使用底包默认）" })
        if (plan.mounts.overrides.isNotEmpty()) {
            SummaryRow("自定义文件覆写", "${plan.mounts.overrides.size} 项")
        }
        if (plan.mounts.ptHides.isNotEmpty()) {
            SummaryRow("透传隐藏路径", "${plan.mounts.ptHides.size} 项")
        }
        if (plan.mounts.bootId.isNotBlank()) {
            SummaryRow("单源 boot_id", plan.mounts.bootId)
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
                if (d.memTotalMb > 0) add("内存 ${d.memTotalMb} MiB")
                if (d.uptimeOffSec != 0) add("时长偏置 ${d.uptimeOffSec}s")
                if (d.battCap > 0) add("电量 ${d.battCap}%")
                if (d.tempOffMc != 0) add("温偏 ${d.tempOffMc}m°C")
                if (d.gpuBias > 0) add("GPU +${d.gpuBias}%")
            }
            SummaryRow("动态遥测（视图驱动）", parts.joinToString(" · ").ifEmpty { "已启用（默认偏置）" })
        }
        if (plan.mounts.space.enabled) {
            val s = plan.mounts.space
            val flags = buildList {
                if (s.enforce) add("强制配额")
                if (s.clampPhys) add("物理夹紧")
            }
            SummaryRow(
                "虚拟存储池",
                "总计 ${s.totalMb} MiB · 基础 ${s.baseMb} · 保留 ${s.rsvMb}" +
                    if (flags.isNotEmpty()) "（${flags.joinToString("、")}）" else "",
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
            title = "默认绑定",
            expanded = expanded,
            onToggle = { expanded = !expanded },
            headerPadding = PaddingValues(horizontal = 18.dp, vertical = 15.dp),
        ) {
            Column(
                Modifier.padding(start = 18.dp, end = 18.dp, bottom = 18.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                if (targets.isEmpty()) Text("尚未选择应用", color = UiMuted, fontSize = 12.sp)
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
    val suffix = if (points != null && dst !in points) "（未挂载）" else ""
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
        Text("镜像、写层与挂载拓扑", color = UiInk, fontWeight = FontWeight.Bold, fontSize = 16.sp)
        SummaryRow("EROFS 镜像", plan.base.imagePath)
        SummaryRow("基础挂载点", plan.base.mountPoint)
        if (plan.base.expectedMd5.isNotBlank()) {
            SummaryRow("期望 MD5", plan.base.expectedMd5)
        }
        SummaryRow("写层目录 (delta)", plan.delta.directory)
        SummaryRow("写层 SELinux", plan.delta.selinuxContext)
        SummaryRow("外置存储透传面", plan.mounts.storageFaces.joinToString(" / ").ifEmpty { "无" })
        SummaryRow(
            "自动停止目标 App",
            "装配后：${if (plan.options.stopAfterMount) "开启" else "关闭"} · 拆卸前：${if (plan.options.stopBeforeUmount) "开启" else "关闭"}",
        )

        HorizontalDivider(color = UiBorder)
        ExpandableSection(
            title = "${plan.mounts.physicalInstances.size} 个实例 · ${plan.mounts.instances.size} 个区域",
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
                            "live: ${inst.live.ifEmpty { "—" }} · servelist: ${if (inst.useServelist) "启用" else "关闭"}",
                            color = UiMuted,
                            fontSize = 12.sp,
                        )
                    }
                }
            }
        }

        ExpandableSection(
            title = "活体绑定（${effectiveOtherBinds.size} 条规则）",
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
                title = "内核透传委托（${ptRules.size} 条 pt=）",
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
        Text(label, color = UiMuted, fontSize = 13.sp, modifier = Modifier.widthIn(min = 104.dp))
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
        title = { Text("拆卸当前隔离视图") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Text(
                    if (namedMode) "仅拆卸「${plan.name}」并解除其应用绑定，其他视图保持运行。"
                    else "兼容模式会拆卸全部旧视图并清空全局策略。",
                    fontSize = 14.sp,
                    color = UiInk,
                )
                Text(
                    "本地视图 (${plan.id}.json) 始终保留。",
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
                            Text("同时清空写层数据", color = if (clearDelta) UiRose else UiInk, fontWeight = FontWeight.SemiBold, fontSize = 13.sp)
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
                Text(if (clearDelta) "拆卸并清空写层" else "确认拆卸")
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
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
        title = { Text("视图 JSON 导入 / 编辑") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(
                    "严格校验 Schema v1（禁止包含 ns_inum / holder_pid / is_mounted / last_result 等运行态字段）。保存只落本地文件，不写内核。",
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
                    onFailure = { e -> errorText = e.message ?: "JSON 解析失败" },
                )
            }) {
                Text("保存到本地")
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("关闭") }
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
            title = { Text("正在保存视图") },
            text = { LinearProgressIndicator(Modifier.fillMaxWidth()) },
            confirmButton = {},
        )
    }

    fun trySave() {
        if (saving) return
        val errors = mutableListOf<String>()
        val trimmedId = id.trim()
        if (isNewPlan && trimmedId in existingIds) {
            errors += "视图 ID \"$trimmedId\" 已存在，请更换其他 ID"
        }
        for (app in appGroups.conflicts(selectedPackages)) {
            errors += "UID ${app.uid} 已归属「${app.otherView}」，请先解除原归属。"
        }
        fun parseIntField(raw: String, label: String, defaultValue: Int): Int {
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) return defaultValue
            return trimmed.toIntOrNull() ?: run {
                errors += "$label 须为有效整数：$trimmed"
                defaultValue
            }
        }
        val dynConfig = if (dynEnabled) {
            PlanDynConfig(
                enabled = true,
                memTotalMb = parseIntField(dynMemMb, "动态内存总量 (dyn_mem_mb)", 0),
                uptimeOffSec = parseIntField(dynUptimeOff, "运行时长偏置 (dyn_uptime_off)", 0),
                battCap = parseIntField(dynBattCap, "动态电量目标 (dyn_batt_cap)", 0),
                tempOffMc = parseIntField(dynTempOff, "温度偏置 (dyn_temp_off)", 0),
                gpuBias = parseIntField(dynGpuBias, "GPU 负载偏置 (dyn_gpu_bias)", 0),
            )
        } else {
            PlanDynConfig(enabled = false)
        }
        val spaceConfig = if (spaceEnabled) {
            PlanSpaceConfig(
                enabled = true,
                totalMb = parseIntField(spaceTotalMb, "虚拟存储池总容量 (space_mb)", 0),
                baseMb = parseIntField(spaceBaseMb, "虚拟存储池基础已用 (space_base_mb)", 0),
                rsvMb = parseIntField(spaceRsvMb, "虚拟存储池保留空间 (space_rsv_mb)", 128),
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
                validationErrors = listOf(e.message ?: "无法保存视图，请重试")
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
                        if (isNewPlan) "新建视图" else "编辑视图",
                        color = UiInk,
                        fontSize = 26.sp,
                        fontWeight = FontWeight.Bold,
                    )
                    Text(
                        "保存后不会自动装配。正在运行的视图需重新装配才能应用修改。",
                        color = UiMint,
                        fontSize = 13.sp,
                        lineHeight = 18.sp,
                    )
                }
            }

            // 1. Basic Metadata
            item {
                EditorCard("基本信息") {
                    OutlinedTextField(
                        value = name,
                        onValueChange = { name = it },
                        label = { Text("视图名称") },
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
                        label = { Text(if (isNewPlan) "视图 ID（英文/数字/下划线）" else "视图 ID（已固定）") },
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
                    "自定义文件覆写",
                    "${overrides.size + if (mntinfo.isNotBlank() || draft != null) 1 else 0} 项 · 独立只读副本",
                ) {
                    Text(
                        "替换视图内的文件，清空写层后仍保留。缺少普通文件节点时可确认创建，原始节点表保持不变。",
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
                                if (draft != null) "草稿待保存 ›" else if (mntinfo.isNotBlank()) "编辑 ›" else "新建 ›",
                                color = UiMint,
                                fontSize = 12.sp,
                            )
                        }
                        Text(
                            "专用挂载表：同时驱动 devmap 与自动派生 /proc/self/mounts",
                            color = UiMint,
                            fontSize = 11.sp,
                        )
                        Text(
                            mntinfo.ifBlank { "未配置（使用底包默认 mountinfo）" },
                            color = UiMuted,
                            fontSize = 11.sp,
                            fontFamily = FontFamily.Monospace,
                        )
                        if (draft != null) {
                            TextButton(
                                onClick = { draft = null },
                                contentPadding = PaddingValues(0.dp),
                            ) { Text("放弃 mountinfo 草稿", fontSize = 12.sp, color = UiRose) }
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
                                    if (hasDraft) "草稿待保存 ›" else "编辑 ›",
                                    color = UiMint,
                                    fontSize = 12.sp,
                                )
                            }
                            Text(
                                if (hasDraft) "已在线编辑（${overrideDrafts[ov.targetPath]?.toByteArray()?.size ?: 0} 字节），保存后写入副本"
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
                    ) { Text("+ 新增覆写文件") }

                    Text("静态属性快捷模板", fontSize = 12.sp, fontWeight = FontWeight.SemiBold, color = UiInk)
                    Text(
                        "一键生成覆写草稿并打开编辑器（/apex 清单需启用系统透传；boot_id 请使用下方单源配置）。",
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
                EditorCard("自定义视图节点覆写", "${nodeDrafts.size} 项待保存") {
                    Text("输入普通文件路径编辑属性。保存后使用独立节点表副本，原表保持不变。",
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
                                Text(if (edit == null) (if (path in saved) "已保存节点" else "关联文件覆写") else
                                    "${if (edit.created) "新建" else "修改"} · ${edit.permissions} · ${edit.fields[4]}:${edit.fields[5]}",
                                    color = UiMint, fontSize = 12.sp)
                            }
                            TextButton(onClick = { nodeRequest = NodeRequest(path) }) { Text("编辑") }
                            if (edit != null && !edit.linked) {
                                TextButton(onClick = { nodeDrafts = nodeDrafts - path }) { Text("撤销", color = UiRose) }
                            }
                        }
                    }
                    OutlinedButton(onClick = { nodeRequest = NodeRequest() }, modifier = Modifier.fillMaxWidth()) {
                        Text("+ 新增覆写节点")
                    }
                }
            }

            // 3. Base Image
            item {
                EditorCard("只读底包 / T0 快照", baseImg.substringAfterLast('/')) {
                    OutlinedTextField(
                        value = baseImg,
                        onValueChange = { baseImg = it },
                        label = { Text("EROFS 镜像路径 (image_path)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = baseMp,
                        onValueChange = { baseMp = it },
                        label = { Text("镜像挂载点 (mount_point)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = baseMd5,
                        onValueChange = { baseMd5 = it },
                        label = { Text("期望 MD5（可选，留空跳过校验）") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }

            // 4. Mount Instances
            item {
                EditorCard("挂载管理", "${instances.size} 个区域") {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("将六个静态分区合入根实例", color = UiInk)
                            Text("需要支持静态区域的内核。各区仍可单独配置节点表。", color = UiMuted, fontSize = 12.sp)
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
                                Text("将 /proc 和 /sys 合入根实例", color = UiInk)
                                Text("需要支持动态区域的内核。保留特殊子挂载和独立的 /data、/storage。", color = UiMuted, fontSize = 12.sp)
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
                                Text("将 /data 和 /storage 合入根实例", color = UiInk)
                                Text("单根模式（1 实例、11 区域）。保留现有逐包绑定。", color = UiMuted, fontSize = 12.sp)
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
                                Text("由内核动态透传目标 APK", color = UiInk)
                                Text("移除 /data/app 逐包绑定，自动跟踪应用升级换路径与分包；保留私有与外置目录绑定。", color = UiMuted, fontSize = 12.sp)
                            }
                            Switch(checked = replaceApkBind, onCheckedChange = { replaceApkBind = it })
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text("由内核透传 /linkerconfig、/data/fonts、/apex、/dev", color = UiInk)
                                Text("移除对应 bind/rbind（/dev 仅保留 pts/blkio/cpuctl/cpuset/binderfs），保留 /sys 特殊子挂载及私有/外置目录绑定。", color = UiMuted, fontSize = 12.sp)
                            }
                            Switch(checked = replaceSystemPassthrough, onCheckedChange = { replaceSystemPassthrough = it })
                        }
                        if (replaceSystemPassthrough) {
                            Column(
                                Modifier.fillMaxWidth().clip(RoundedCornerShape(10.dp))
                                    .background(Color(0xFFF6F9F8)).padding(10.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Text("透传路径隐藏 (pt_hide)", fontWeight = FontWeight.SemiBold, fontSize = 13.sp, color = UiInk)
                                Text("按视图隐藏透传根目录内的网卡、块设备或 USB 条目（最多 64 项）。", color = UiMuted, fontSize = 11.sp)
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
                                            Text("删", color = UiRose, fontSize = 12.sp)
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
                                    ) { Text("+ 隐藏") }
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
                            if (draft != null) Text("更换路径前请先保存或放弃挂载表草稿")
                        },
                        label = { Text("mountinfo 路径") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = servelist,
                        onValueChange = { servelist = it },
                        label = { Text("servelist 路径") },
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
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text("挂载区域 (${instances.size})", Modifier.weight(1f), fontWeight = FontWeight.SemiBold, color = UiInk)
                        TextButton(onClick = { useSnapshot(true) }) { Text("恢复标准 11 实例") }
                        OutlinedButton(onClick = { addingInstance = true }) { Text("+ 实例") }
                    }
                    if (snapshots.first != instances || snapshots.second != liveBinds ||
                        baseImg != snapshotBase.imagePath || baseMp != snapshotBase.mountPoint) {
                        OutlinedButton(onClick = { useSnapshot(false) }) { Text("切换到十一实例快照") }
                        Text("切换至 16937301 镜像和配套节点表，保留自定义表路径。请确认自定义表与新镜像匹配。",
                            color = UiMuted, fontSize = 12.sp)
                    } else {
                        Text("六个系统分区使用静态快照，/data、/proc、/storage、/sys 使用动态节点表。/sys 特殊挂载和热插拔目录保留实时绑定。",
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
                            TextButton(onClick = { editingInstanceIndex = idx }) { Text("编辑") }
                            if (instances.size > 1) {
                                TextButton(onClick = { instances = instances.filterIndexed { i, _ -> i != idx } }) {
                                    Text("删", color = UiRose)
                                }
                            }
                        }
                    }
                }
            }

            item(key = "editor-dyn-space-bootid") {
                EditorCard("动态属性、虚拟存储与身份伪装", "内核级单源参数") {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("Per-view UTS（uname -r / -v）", fontWeight = FontWeight.SemiBold, fontSize = 13.sp, color = UiInk)
                            Text("按视图覆写内核版本字符串，无需新建 UTS namespace。", color = UiMuted, fontSize = 11.sp)
                        }
                        Switch(checked = utsEnabled, onCheckedChange = { utsEnabled = it })
                    }
                    if (utsEnabled) {
                        OutlinedTextField(
                            value = utsRelease,
                            onValueChange = { utsRelease = it },
                            label = { Text("uts_release（如 6.1.172-...）") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                            textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                        )
                        OutlinedTextField(
                            value = utsVersion,
                            onValueChange = { utsVersion = it },
                            label = { Text("uts_version（可选）") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                            textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                        )
                        OutlinedButton(onClick = {
                            utsRelease = "6.1.172-android14-11-isolview"
                            utsVersion = "#1 SMP PREEMPT Thu Jan 1 00:00:00 UTC 1970"
                        }) { Text("填入模板") }
                    }
                    HorizontalDivider(color = UiBorder)
                    Text("单源 boot_id（方案 B）", fontWeight = FontWeight.SemiBold, fontSize = 13.sp, color = UiInk)
                    Text(
                        "同步覆写 /proc/sys/kernel/random/boot_id 并自动联动 /dev/ashmem<boot_id> 别名与宿主隐藏（需启用含 /dev 的系统透传）。",
                        color = UiMuted,
                        fontSize = 11.sp,
                        lineHeight = 16.sp,
                    )
                    OutlinedTextField(
                        value = bootId,
                        onValueChange = { bootId = it },
                        label = { Text("boot_id UUID（留空保持宿主）") },
                        placeholder = { Text("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", fontSize = 12.sp) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                        textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 12.sp),
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        OutlinedButton(onClick = { bootId = StaticAttributeTemplates.generateBootId().trim() }) {
                            Text("随机生成")
                        }
                        TextButton(
                            enabled = bootId.isNotBlank(),
                            onClick = { bootId = "" },
                        ) { Text("清空", color = UiRose) }
                    }

                    HorizontalDivider(color = UiBorder)
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Text("动态文件偏置 (iso_dyn_ops)", color = UiInk, fontWeight = FontWeight.SemiBold)
                            Text("覆盖内存、运行时长/btime、电量、温度与 GPU 频率负载（需合并 /proc 与 /sys）。", color = UiMuted, fontSize = 12.sp)
                        }
                        Switch(checked = dynEnabled, onCheckedChange = { dynEnabled = it })
                    }
                    if (dynEnabled) {
                        if (overrides.any { it.targetPath == "/proc/meminfo" }) {
                            Text(
                                "提示：检测到静态文件覆写中包含 /proc/meminfo，建议移除以免与 dyn_mem_mb 动态生成冲突。",
                                color = UiAmber,
                                fontSize = 11.sp,
                                lineHeight = 16.sp,
                            )
                        }
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedTextField(
                                value = dynMemMb,
                                onValueChange = { dynMemMb = it },
                                label = { Text("内存 MiB (0=不改)") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = dynUptimeOff,
                                onValueChange = { dynUptimeOff = it },
                                label = { Text("时长偏置 秒") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedTextField(
                                value = dynBattCap,
                                onValueChange = { dynBattCap = it },
                                label = { Text("电量 % (0-100)") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = dynTempOff,
                                onValueChange = { dynTempOff = it },
                                label = { Text("温偏 m°C") },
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
                            Text("内部虚拟存储池 (iso_space)", color = UiInk, fontWeight = FontWeight.SemiBold)
                            Text("独立计算 /data 与 /storage 共享池容量，隔离宿主盘空间波动（需单根模式）。", color = UiMuted, fontSize = 12.sp)
                        }
                        Switch(checked = spaceEnabled, onCheckedChange = { spaceEnabled = it })
                    }
                    if (spaceEnabled) {
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedTextField(
                                value = spaceTotalMb,
                                onValueChange = { spaceTotalMb = it },
                                label = { Text("总容量 MiB") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = spaceBaseMb,
                                onValueChange = { spaceBaseMb = it },
                                label = { Text("基础已用 MiB") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = spaceRsvMb,
                                onValueChange = { spaceRsvMb = it },
                                label = { Text("保留 MiB") },
                                singleLine = true,
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text("强制配额 (space_enforce)", color = UiInk, fontSize = 13.sp)
                                Text("超额写入时返回 -ENOSPC", color = UiMuted, fontSize = 11.sp)
                            }
                            Switch(checked = spaceEnforce, onCheckedChange = { spaceEnforce = it })
                        }
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Column(Modifier.weight(1f)) {
                                Text("物理夹紧 (space_clamp_phys)", color = UiInk, fontSize = 13.sp)
                                Text("避免报告可用容量大于物理剩余", color = UiMuted, fontSize = 11.sp)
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
                EditorCard("活体绑定", "${activeOtherBinds.size} 条自定义规则") {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text("规则 (${activeOtherBinds.size})", Modifier.weight(1f), fontWeight = FontWeight.SemiBold, color = UiInk)
                        TextButton(onClick = {
                            liveBinds = AssemblyPlanDefaults.standardLiveBinds(instances).filterNot { it.isAppDefault() } +
                                liveBinds.filter { it.isAppDefault() }
                        }) {
                            Text("恢复标准规则")
                        }
                        OutlinedButton(onClick = { addingBind = true }) { Text("+ 绑定") }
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
                            TextButton(onClick = { editingBindIndex = idx }) { Text("改") }
                            TextButton(onClick = { liveBinds = liveBinds.filterIndexed { i, _ -> i != idx } }) {
                                Text("删", color = UiRose)
                            }
                        }
                    }

                    if (delegatedCount > 0) {
                        Text(
                            "已由内核透传接管 $delegatedCount 项（/dev、/apex、/linkerconfig、/data/fonts、boot_id 及 /sys 热插拔目录），/dev 自动保留 5 个必需子挂载。",
                            color = UiMuted,
                            fontSize = 11.sp,
                            lineHeight = 16.sp,
                        )
                    }
                }
            }

            // 6. Delta & Options
            item {
                EditorCard("写层管理", deltaDir) {
                    OutlinedTextField(
                        value = deltaDir,
                        onValueChange = { deltaDir = it },
                        label = { Text("写层目录 (delta.dir)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = deltaCtx,
                        onValueChange = { deltaCtx = it },
                        label = { Text("SELinux 上下文 (delta.selinux_context)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }
            item {
                EditorCard("装配选项", "应用停止时机") {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("装配完成后 force-stop 目标应用", Modifier.weight(1f), color = UiInk, fontSize = 14.sp)
                        Switch(checked = stopAfterMount, onCheckedChange = { stopAfterMount = it })
                    }
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("拆卸视图前 force-stop 目标应用", Modifier.weight(1f), color = UiInk, fontSize = 14.sp)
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
                        Text("请修正以下配置项：", color = UiRose, fontWeight = FontWeight.Bold, fontSize = 13.sp)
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
                        Text("取消")
                    }
                    Button(onClick = ::trySave, modifier = Modifier.weight(1.4f)) {
                        Text("保存视图")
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
        title = { Text("配置 isolview 挂载实例") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(scope, { scope = it }, label = { Text("scope（如 / 或 /data）") }, singleLine = true)
                OutlinedTextField(subpath, { subpath = it }, label = { Text("target_subpath（根实例留空）") }, singleLine = true)
                OutlinedTextField(nodes, { nodes = it }, label = { Text(if (managed) "原始节点表路径（非副本）" else "nodes 表路径") }, singleLine = true)
                OutlinedTextField(live, { live = it }, label = { Text("live 委托源路径") }, singleLine = true)
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text("启用 servelist", Modifier.weight(1f))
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
            }) { Text("确定") }
        },
        dismissButton = { TextButton(onClick = onDismiss) { Text("取消") } },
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
        title = { Text(if (missing) "创建宿主源目录？" else "配置活体绑定 (live_bind)") },
        text = {
            if (missing) {
                Text("宿主机上不存在以下路径：\n${updated.source}\n\n确认后会立即创建目录及缺失的父目录。取消保存视图不会删除这些目录。")
            } else {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        FilterChip(enabled = !busy, selected = mode == "rbind", onClick = { mode = "rbind" }, label = { Text("rbind") })
                        FilterChip(enabled = !busy, selected = mode == "bind", onClick = { mode = "bind" }, label = { Text("bind") })
                    }
                    OutlinedTextField(src, { src = it }, enabled = !busy, label = { Text("宿主源路径 (src)") }, singleLine = true)
                    OutlinedTextField(dst, { dst = it }, enabled = !busy, label = { Text("视图内路径 (dst)") }, singleLine = true)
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
                    busy -> if (missing) "创建中…" else "检查中…"
                    missing -> "创建并确认"
                    else -> "确定"
                })
            }
        },
        dismissButton = { TextButton(enabled = !busy, onClick = { cancel() }) { Text("取消") } },
    )
}
