// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

internal enum class Scenario(val title: String, val detail: String) {
    Preparing("视图未就绪", "后端可用，但视图尚未准备好"),
    Pending("待重启", "配置已保存，运行状态尚未更新"),
    Verified("运行已验证", "当前进程的隔离视图已验证"),
    Offline("后端不可用", "无法读取当前设备的运行状态"),
}

internal enum class ProcessState(val label: String) {
    Verified("已验证"), NotRunning("未运行"), Unknown("无法验证"),
}

internal data class Target(
    val id: String,
    val name: String,
    val isolationConfigured: Boolean,
    val awaitingRestart: Boolean,
    val process: ProcessState,
) {
    val headline get() = if (awaitingRestart) "待重启" else process.label
    val configuration get() = if (isolationConfigured) "隔离视图" else "默认视图"
}

internal data class Workspace(val scenario: Scenario, val targets: List<Target>) {
    val backendAvailable get() = scenario != Scenario.Offline
    val viewReady get() = when (scenario) {
        Scenario.Preparing -> false
        Scenario.Offline -> null
        else -> true
    }
    val verifiedCount get() = targets.count { it.process == ProcessState.Verified && !it.awaitingRestart }
}

internal interface WorkspaceSource { fun snapshot(scenario: Scenario): Workspace }

internal object PreviewSource : WorkspaceSource {
    override fun snapshot(scenario: Scenario): Workspace {
        val sample = when (scenario) {
            Scenario.Preparing -> Target("demo.isolview.files", "文件操作样例", false, false, ProcessState.NotRunning)
            Scenario.Pending -> Target("demo.isolview.files", "文件操作样例", true, true, ProcessState.Unknown)
            Scenario.Verified -> Target("demo.isolview.files", "文件操作样例", true, false, ProcessState.Verified)
            Scenario.Offline -> Target("demo.isolview.files", "文件操作样例", true, false, ProcessState.Unknown)
        }
        return Workspace(scenario, listOf(sample,
            Target("demo.isolview.notes", "笔记样例", false, false,
                if (scenario == Scenario.Offline) ProcessState.Unknown else ProcessState.NotRunning),
            Target("demo.isolview.sandbox", "沙箱样例", true, false, ProcessState.Unknown),
        ))
    }
}

internal fun List<Target>.matching(query: String): List<Target> {
    val term = query.trim()
    return filter { it.name.contains(term, ignoreCase = true) || it.id.contains(term, ignoreCase = true) }
}
