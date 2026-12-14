// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.animation.AnimatedContent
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
            selectedPlan.mounts.liveBinds, selectedPlan.mounts.storageFaces,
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
                "（内核尚存 ${evaluation.residualConfigTargets} 条旧策略，点击装配将自动更新）"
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
                "设备当前有视图运行（共 ${evaluation.totalActiveViews} 个视图" +
                    (evaluation.candidateViewInode?.let { "，主视图 $it" } ?: "") +
                    "），但与本视图不一致",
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

@Composable
private fun PlanPolicySummaryCard(plan: AssemblyPlan) {
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        SummaryRow("基线挂载表", plan.policy.baselinePath)
        SummaryRow(
            "UTS 伪装",
            if (plan.policy.uts.enabled) "${plan.policy.uts.release} / ${plan.policy.uts.version.ifEmpty { "—" }}" else "未启用",
        )
        SummaryRow(
            "项目隐藏 ID",
            if (plan.policy.projectIds.isEmpty()) "无" else plan.policy.projectIds.joinToString(", "),
        )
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
    val otherBinds = plan.mounts.liveBinds.filterNot { it.isAppDefault() }
    var showInstances by rememberSaveable(plan.id) { mutableStateOf(false) }
    var showBinds by rememberSaveable(plan.id) { mutableStateOf(false) }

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
            title = "isolview 实例 (${plan.mounts.instances.size})",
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
            title = "活体绑定（${otherBinds.size} 条规则）",
            expanded = showBinds,
            onToggle = { showBinds = !showBinds },
        ) {
            Column(Modifier.padding(top = 10.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                otherBinds.forEach { bind ->
                    Text(
                        bind.description(),
                        color = UiMuted,
                        fontSize = 12.sp,
                        fontFamily = FontFamily.Monospace,
                    )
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
                    "将执行固定 4 步拆卸：停止目标应用（若启用）→ 强拆视图 (!0) → 清空内核策略 → 清理空闲 holder 并回读确认。",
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
// Saving writes strictly to `files/profiles/<id>.json` without touching `/proc/isolation/`.
@Composable
internal fun PlanEditorScreen(
    initialPlan: AssemblyPlan,
    isNewPlan: Boolean,
    existingIds: Set<String>,
    devicePackageUids: Map<String, Long>,
    modifier: Modifier = Modifier,
    bottomPadding: androidx.compose.ui.unit.Dp = 24.dp,
    onCancel: () -> Unit,
    onSave: (AssemblyPlan) -> Unit,
) {
    var id by rememberSaveable(initialPlan.id, isNewPlan) { mutableStateOf(initialPlan.id) }
    var name by rememberSaveable(initialPlan.id, isNewPlan) { mutableStateOf(initialPlan.name) }
    var targets by remember(initialPlan) { mutableStateOf(initialPlan.policy.targets.map { it.packageName }) }
    // Keep the app list alive when the outer LazyColumn disposes its off-screen card.
    val apps = rememberManagedApps(refresh = 0)
    val availableApps = rememberEditorApps(apps, devicePackageUids, initialPlan)
    val appListState = key(initialPlan.id, apps.query) { rememberLazyListState() }

    var baselinePath by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.baselinePath) }
    var utsEnabled by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.uts.enabled) }
    var utsRelease by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.uts.release) }
    var utsVersion by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.policy.uts.version) }
    var projText by rememberSaveable(initialPlan.id) {
        mutableStateOf(initialPlan.policy.projectIds.joinToString(", "))
    }

    var baseImg by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.base.imagePath) }
    var baseMp by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.base.mountPoint) }
    var baseMd5 by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.base.expectedMd5) }

    var mntinfo by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.mntinfo) }
    var servelist by rememberSaveable(initialPlan.id) { mutableStateOf(initialPlan.mounts.servelist) }
    var instances by remember(initialPlan) { mutableStateOf(initialPlan.mounts.instances) }
    var liveBinds by remember(initialPlan) { mutableStateOf(initialPlan.mounts.liveBinds) }
    val storageFaces = initialPlan.mounts.storageFaces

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

    fun trySave() {
        val errors = mutableListOf<String>()
        val trimmedId = id.trim()
        if (isNewPlan && trimmedId in existingIds) {
            errors += "视图 ID \"$trimmedId\" 已存在，请更换其他 ID"
        }
        val projIds = mutableListOf<Long>()
        if (projText.isNotBlank()) {
            for (token in projText.split(Regex("[,\\s]+")).filter { it.isNotBlank() }) {
                val parsed = token.toLongOrNull()
                if (parsed == null || parsed < 0) {
                    errors += "非法项目隐藏 ID：$token"
                } else {
                    projIds += parsed
                }
            }
        }
        val candidate = AssemblyPlan(
            schemaVersion = 1,
            id = trimmedId,
            name = name.trim(),
            updatedAt = AssemblyPlanDefaults.currentTimestamp(),
            policy = PlanPolicy(
                targets = targets.map { PlanTarget(it) },
                baselinePath = baselinePath,
                uts = PlanUts(utsEnabled, utsRelease, utsVersion),
                projectIds = projIds,
            ),
            base = PlanBase(baseImg, baseMp, baseMd5),
            mounts = PlanMounts(mntinfo, servelist, instances, liveBinds, storageFaces),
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
        onSave(idCheckPlan)
    }

    Box(modifier, contentAlignment = Alignment.TopCenter) {
        LazyColumn(
            Modifier.widthIn(max = 640.dp).fillMaxWidth(),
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
                        "保存后仅更新本地视图，不会自动装配。",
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
                        onValueChange = { if (isNewPlan) id = it },
                        enabled = isNewPlan,
                        label = { Text(if (isNewPlan) "视图 ID（英文/数字/下划线）" else "视图 ID（已固定）") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }

            // 2. Target Apps & Policy
            item(key = "editor-apps") {
                EditorAppList(apps, availableApps, appListState, targets.toSet()) { pkg, enabled ->
                    targets = if (enabled) (targets + pkg).distinct() else targets - pkg
                }
            }
            item {
                EditorCard("策略 (policy)") {
                    OutlinedTextField(
                        value = baselinePath,
                        onValueChange = { baselinePath = it },
                        label = { Text("基线挂载表路径 (baseline_path)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )

                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text("启用 UTS 内核版本伪装", Modifier.weight(1f), color = UiInk, fontSize = 14.sp)
                        Switch(checked = utsEnabled, onCheckedChange = { utsEnabled = it })
                    }
                    if (utsEnabled) {
                        OutlinedTextField(
                            value = utsRelease,
                            onValueChange = { utsRelease = it },
                            label = { Text("UTS release（必填，<65 字符）") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        OutlinedTextField(
                            value = utsVersion,
                            onValueChange = { utsVersion = it },
                            label = { Text("UTS version（可选，<65 字符）") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }

                    OutlinedTextField(
                        value = projText,
                        onValueChange = { projText = it },
                        label = { Text("外来项目隐藏 ID (proj_hide_ids，逗号分隔)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }

            // 3. Base Image
            item {
                EditorCard("基础镜像 (base)") {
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
                EditorCard("挂载表与 isolview 实例 (mounts)") {
                    OutlinedTextField(
                        value = mntinfo,
                        onValueChange = { mntinfo = it },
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

                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text("挂载实例 (${instances.size})", Modifier.weight(1f), fontWeight = FontWeight.SemiBold, color = UiInk)
                        TextButton(onClick = { instances = AssemblyPlanDefaults.standardInstances() }) {
                            Text("恢复标准 4 实例")
                        }
                        OutlinedButton(onClick = { addingInstance = true }) { Text("+ 实例") }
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

            item(key = "default-binds") {
                DefaultBindingsCard(liveBinds, storageFaces, targets)
            }

            item {
                EditorCard("活体绑定") {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text("规则 (${liveBinds.count { !it.isAppDefault() }})", Modifier.weight(1f), fontWeight = FontWeight.SemiBold, color = UiInk)
                        TextButton(onClick = {
                            liveBinds = AssemblyPlanDefaults.standardLiveBinds().filterNot { it.isAppDefault() } +
                                liveBinds.filter { it.isAppDefault() }
                        }) {
                            Text("恢复标准规则")
                        }
                        OutlinedButton(onClick = { addingBind = true }) { Text("+ 绑定") }
                    }

                    liveBinds.forEachIndexed { idx, bind ->
                        if (bind.isAppDefault()) return@forEachIndexed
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
                }
            }

            // 6. Delta & Options
            item {
                EditorCard("写层 (delta) 与执行选项") {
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
                        Text("保存视图（仅写本地）")
                    }
                }
            }
        }
    }
}

@Composable
private fun EditorCard(title: String, content: @Composable ColumnScope.() -> Unit) {
    Column(
        Modifier.fillMaxWidth().clip(UiPanel).background(UiSurface)
            .border(1.dp, UiBorder, UiPanel).padding(18.dp),
        verticalArrangement = Arrangement.spacedBy(11.dp),
    ) {
        Text(title, color = UiInk, fontWeight = FontWeight.Bold, fontSize = 16.sp)
        content()
    }
}

@Composable
private fun InstanceEditDialog(
    initial: PlanInstance,
    onDismiss: () -> Unit,
    onConfirm: (PlanInstance) -> Unit,
) {
    var scope by remember(initial) { mutableStateOf(initial.scope) }
    var subpath by remember(initial) { mutableStateOf(initial.targetSubpath) }
    var nodes by remember(initial) { mutableStateOf(initial.nodes) }
    var live by remember(initial) { mutableStateOf(initial.live) }
    var useServelist by remember(initial) { mutableStateOf(initial.useServelist) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("配置 isolview 挂载实例") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(scope, { scope = it }, label = { Text("scope（如 / 或 /data）") }, singleLine = true)
                OutlinedTextField(subpath, { subpath = it }, label = { Text("target_subpath（根实例留空）") }, singleLine = true)
                OutlinedTextField(nodes, { nodes = it }, label = { Text("nodes 表路径") }, singleLine = true)
                OutlinedTextField(live, { live = it }, label = { Text("live 委托源路径") }, singleLine = true)
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text("启用 servelist", Modifier.weight(1f))
                    Switch(checked = useServelist, onCheckedChange = { useServelist = it })
                }
            }
        },
        confirmButton = {
            Button(onClick = {
                onConfirm(PlanInstance(scope.trim(), subpath.trim(), nodes.trim(), live.trim(), useServelist))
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
