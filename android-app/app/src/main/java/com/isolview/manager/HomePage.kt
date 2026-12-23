// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.ui.res.stringResource
import android.os.Build
import android.system.Os
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.pm.PackageInfoCompat

internal enum class HomeState(val title: Int) {
    Checking(R.string.iv_loading), Running(R.string.iv_running), Idle(R.string.iv_unmounted), Partial(R.string.iv_partial), Unavailable(R.string.iv_unreadable)
}

internal data class HomeStatus(val state: HomeState, val summary: String)

internal fun homeStatus(read: DeviceRead<IsolationStatus>?, named: Collection<Long> = emptySet()): HomeStatus {
    val status = when (read) {
        null -> return HomeStatus(HomeState.Checking, modelText(R.string.iv_reading) { "正在读取内核状态" })
        is DeviceRead.Unavailable -> return HomeStatus(HomeState.Unavailable, modelText(R.string.iv_see_diagnostics) { "请前往诊断页查看详情" })
        is DeviceRead.Available -> read.data
    }
    val active = status.views.filter { (it.registered || it.namespaceInode in named) && it.mountRefs > 0 }.map { it.namespaceInode }.toSet()
    if (active.isEmpty()) return HomeStatus(HomeState.Idle, modelText(R.string.iv_none) { "暂无运行中的视图" })
    val bound = status.bindings.count { it.view.namespaceInode in active }
    return if (bound < status.configTargets) {
        HomeStatus(HomeState.Partial, modelText(R.string.iv_partial_count, active.size, bound, status.configTargets) { "${active.size} 个视图  ·  已绑定 $bound / ${status.configTargets} 个 UID" })
    } else {
        HomeStatus(HomeState.Running, modelText(R.string.iv_active_count, active.size, bound) { "${active.size} 个视图  ·  已绑定 $bound 个 UID" })
    }
}

private val HomeShape = RoundedCornerShape(16.dp)

internal fun LazyListScope.homeItems(snapshot: DeviceSnapshot?) {
    item("home-status") { HomeStatusCard(homeStatus(snapshot?.status, snapshot?.holders?.values.orEmpty())) }
    item("home-versions") {
        val context = LocalContext.current
        val version = remember(context) {
            @Suppress("DEPRECATION")
            val info = context.packageManager.getPackageInfo(context.packageName, 0)
            "v${info.versionName.orEmpty()} (${PackageInfoCompat.getLongVersionCode(info)})"
        }
        val kernel = remember { Os.uname().release }
        val model = if (Build.MODEL.startsWith(Build.MANUFACTURER, ignoreCase = true)) Build.MODEL
            else "${Build.MANUFACTURER} ${Build.MODEL}"
        InfoGroup {
            InfoRow(InfoIcon.Version, stringResource(R.string.iv_manager_version), version)
            InfoRow(InfoIcon.Kernel, stringResource(R.string.iv_kernel_version), kernel)
            InfoRow(InfoIcon.Phone, stringResource(R.string.iv_model), model)
            InfoRow(InfoIcon.Fingerprint, stringResource(R.string.iv_fingerprint), Build.FINGERPRINT)
        }
    }
    item("home-system") {
        val arch = remember { Os.uname().machine }
        InfoGroup {
            InfoRow(InfoIcon.Android, stringResource(R.string.iv_android_version), "${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
            InfoRow(InfoIcon.Architecture, stringResource(R.string.iv_architecture), arch)
            InfoRow(InfoIcon.Shield, stringResource(R.string.iv_security_patch), Build.VERSION.SECURITY_PATCH.ifBlank { appText(R.string.iv_unknown) })
        }
    }
}

@Composable
private fun HomeStatusCard(status: HomeStatus) {
    val colors = MaterialTheme.colorScheme
    val working = status.state == HomeState.Running
    val failed = status.state == HomeState.Unavailable
    val accent = when {
        working -> colors.primary
        failed -> colors.error
        else -> colors.onSurfaceVariant
    }
    val background = when {
        working -> colors.primaryContainer
        failed -> colors.errorContainer
        else -> colors.surfaceVariant
    }
    Box(
        Modifier.fillMaxWidth().clip(HomeShape).background(background)
            .heightIn(min = 110.dp).semantics(mergeDescendants = true) {},
    ) {
        Canvas(Modifier.align(Alignment.BottomEnd).offset(x = 18.dp, y = 22.dp).size(92.dp)) {
            val u = size.minDimension / 100f
            val tint = accent.copy(alpha = 0.74f)
            drawCircle(tint, 45 * u, style = Stroke(10 * u))
            fun line(x: Int, y: Int, toX: Int, toY: Int) = drawLine(
                tint, Offset(x * u, y * u), Offset(toX * u, toY * u), 10 * u, StrokeCap.Round,
            )
            when (status.state) {
                HomeState.Running -> {
                    line(27, 51, 41, 65)
                    line(41, 65, 73, 33)
                }
                HomeState.Idle, HomeState.Checking -> {
                    line(50, 25, 50, 50)
                    line(50, 50, 66, 61)
                }
                else -> {
                    line(50, 24, 50, 49)
                    drawCircle(tint, 5 * u, Offset(50 * u, 66 * u))
                }
            }
        }
        Column(Modifier.padding(start = 16.dp, top = 16.dp, end = 82.dp, bottom = 10.dp)) {
            Text(stringResource(status.state.title), color = colors.onSurface, fontSize = 22.sp,
                lineHeight = 30.sp, fontWeight = FontWeight.Bold)
            val version = when (status.state) {
                HomeState.Checking -> stringResource(R.string.iv_connecting)
                HomeState.Unavailable -> stringResource(R.string.iv_kernel_unavailable)
                else -> stringResource(R.string.iv_interface, IsolationProtocol.STATUS_VERSION)
            }
            Text(version, color = colors.onSurface, fontSize = 15.sp, lineHeight = 22.sp)
            Spacer(Modifier.height(10.dp))
            Text(status.summary, color = colors.onSurface, fontSize = 15.sp,
                lineHeight = 21.sp, fontWeight = FontWeight.Medium)
        }
    }
}

@Composable
private fun InfoGroup(content: @Composable ColumnScope.() -> Unit) {
    Column(
        Modifier.fillMaxWidth().background(MaterialTheme.colorScheme.surface, HomeShape)
            .padding(vertical = 4.dp),
        content = content,
    )
}

private enum class InfoIcon { Version, Kernel, Phone, Fingerprint, Android, Architecture, Shield }

@Composable
private fun InfoRow(icon: InfoIcon, label: String, value: String) {
    val colors = MaterialTheme.colorScheme
    Row(
        Modifier.fillMaxWidth().semantics(mergeDescendants = true) {}
            .heightIn(min = 67.dp).padding(horizontal = 16.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        InfoMark(icon)
        Column(Modifier.weight(1f)) {
            Text(label, color = colors.onSurface, fontSize = 17.sp, lineHeight = 23.sp, fontWeight = FontWeight.Medium)
            Text(value, color = colors.onSurfaceVariant, fontSize = 14.sp, lineHeight = 17.sp)
        }
    }
}

@Composable
private fun InfoMark(icon: InfoIcon) {
    val ink = MaterialTheme.colorScheme.onSurface
    Canvas(Modifier.size(22.dp)) {
        val u = size.minDimension / 24f
        val stroke = Stroke(1.8f * u, cap = StrokeCap.Round)
        fun line(a: Int, b: Int, c: Int, d: Int) = drawLine(
            ink, Offset(a * u, b * u), Offset(c * u, d * u), stroke.width, StrokeCap.Round,
        )
        fun rect(x: Int, y: Int, w: Int, h: Int) = drawRoundRect(
            ink, Offset(x * u, y * u), Size(w * u, h * u), CornerRadius(1.5f * u), style = stroke,
        )
        when (icon) {
            InfoIcon.Version -> {
                line(9, 4, 8, 20); line(16, 4, 15, 20)
                line(4, 9, 20, 9); line(4, 15, 20, 15)
            }
            InfoIcon.Kernel -> {
                rect(3, 3, 16, 18)
                for (x in listOf(6, 12)) for (y in listOf(6, 13))
                    drawRect(ink, Offset(x * u, y * u), Size(4 * u, 5 * u))
                for (y in listOf(7, 12, 17)) line(19, y, 22, y)
            }
            InfoIcon.Phone -> {
                rect(5, 2, 14, 20); line(6, 4, 18, 4); line(6, 20, 18, 20)
            }
            InfoIcon.Fingerprint -> {
                for (i in 0..3) {
                    val r = (10f - i * 2.4f) * u
                    drawArc(ink, 140f + i * 8, 206f + i * 17, false,
                        Offset(center.x - r, 13 * u - r), Size(2 * r, 2 * r),
                        style = Stroke(1.2f * u, cap = StrokeCap.Round))
                }
                for (i in 0..2) {
                    val r = (3 + i * 3) * u
                    drawArc(ink, 85f, 94f, false, Offset(15 * u - r, 13 * u - r),
                        Size(2 * r, 2 * r), style = Stroke(1.2f * u, cap = StrokeCap.Round))
                }
            }
            InfoIcon.Android -> {
                line(6, 4, 8, 7); line(18, 4, 16, 7)
                drawArc(ink, 180f, 180f, true, Offset(2 * u, 6 * u), Size(20 * u, 19 * u))
                for (x in listOf(8, 16)) drawCircle(androidx.compose.ui.graphics.Color.White, u, Offset(x * u, 12 * u))
            }
            InfoIcon.Architecture -> {
                rect(5, 5, 14, 14); rect(9, 9, 6, 6)
                for (i in listOf(8, 12, 16)) {
                    line(i, 2, i, 5); line(i, 19, i, 22)
                    line(2, i, 5, i); line(19, i, 22, i)
                }
            }
            InfoIcon.Shield -> {
                val shield = androidx.compose.ui.graphics.Path().apply {
                    moveTo(12 * u, 2 * u); lineTo(21 * u, 6 * u)
                    quadraticTo(21 * u, 18 * u, 12 * u, 22 * u)
                    quadraticTo(3 * u, 18 * u, 3 * u, 6 * u)
                    close()
                }
                drawPath(shield, ink, style = stroke)
                line(8, 12, 11, 15); line(11, 15, 16, 9)
            }
        }
    }
}
