// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

internal data class IsolationTarget(val uid: Long, val namespaceInode: Long?)

internal data class BaselineMount(
    val filesystem: String,
    val source: String,
    val root: String,
    val mountPoint: String,
)

internal data class IsolationConfig(
    val rawText: String,
    val targets: List<IsolationTarget>,
    val baseline: List<BaselineMount>,
)

internal data class IsolationMountInstance(
    val device: String,
    val scope: String,
    val base: String,
    val delta: String,
    val nodes: String = "",
    val live: String = "",
    val servelist: String = "",
    val bootId: String = "",
    val dynSpec: String = "",
    val spaceSpec: String = "",
)

internal data class IsolationView(val namespaceInode: Long, val registered: Boolean, val mountRefs: Long)
internal data class IsolationBinding(val uid: Long, val view: IsolationView)

internal data class IsolationStatus(
    val configBytes: Long,
    val configTargets: Int,
    val configBaseline: Int,
    val utsAvailable: Boolean,
    val utsRelease: String,
    val utsVersion: String,
    val views: List<IsolationView>,
    val bindings: List<IsolationBinding>,
    val projectIds: List<Long>,
    val instancesByView: Map<Long, List<IsolationMountInstance>> = emptyMap(),
) {
    val unboundTargetCount get() = configTargets - bindings.size
}

internal data class NamedView(
    val name: String, val base: String, val nodes: String, val delta: String,
    val apps: Int, val refs: Int,
)

internal object IsolationProtocol {
    fun parseViews(text: String): Map<String, NamedView> = buildMap {
        for (line in text.lineSequence().filter { it.isNotBlank() }) {
            val f = line.split('\t')
            require(f.size == 6 && f.take(4).none { it.isBlank() }) { modelText(R.string.iv_view_columns) { "视图定义列数或内容错误" } }
            require(f[4].startsWith("apps=") && f[5].startsWith("refs="))
            val row = NamedView(f[0], f[1], f[2], f[3], f[4].substring(5).toInt(), f[5].substring(5).toInt())
            require(row.apps >= 0 && row.refs > 0 && put(row.name, row) == null) { modelText(R.string.iv_definition_invalid) { "重复或无效的视图定义" } }
        }
    }

    const val STATUS_VERSION = "v3"
    private val whitespace = Regex("[ \\t]+")
    private const val BaselineMarker = "#BASELINE"
    private val baselineLine = Regex("(?m)^[ \\t]*#BASELINE[ \\t]*\\r?$")

    fun setViewTarget(text: String, uid: Long, inode: Long, enabled: Boolean): String {
        require(uid in 0..4294967294L && inode > 0)
        val existing = parseConfig(text).targets.filter { it.uid == uid }
        val target = IsolationTarget(uid, inode)
        if (enabled) check(existing.all { it == target }) { modelText(R.string.iv_uid_policy) { "此 UID 已有其他策略，未覆盖原配置" } }
        if ((target in existing) == enabled) return text
        val marker = text.indexOf(BaselineMarker)
        check(marker >= 0) { modelText(R.string.iv_load_baseline) { "策略未加载 #BASELINE 基线，请先装载策略" } }
        val separator = baselineLine.find(text)
        check(separator != null && separator.range.first + separator.value.indexOf(BaselineMarker) == marker) {
            modelText(R.string.iv_baseline_marker) { "首个 #BASELINE 不在独立分隔行，拒绝改写策略" }
        }
        val start = separator.range.first
        if (!enabled) {
            val rows = Regex("[^\\r\\n]*(?:\\r\\n|\\n|\\r|$)").findAll(text.substring(0, start))
            val remaining = rows.map { it.value }.filterNot { row ->
                val columns = row.trim().split(whitespace)
                columns.size == 2 && columns[0].toLongOrNull() == uid && columns[1].toLongOrNull() == inode
            }.joinToString("")
            return remaining + text.substring(start)
        }
        val newline = if ("\r\n" in text) "\r\n" else "\n"
        val next = text.substring(0, start) + "$uid $inode$newline" + text.substring(start)
        check(next.toByteArray(Charsets.UTF_8).size < 16 * 1024) { modelText(R.string.iv_policy_limit) { "策略达到 16 KiB 上限" } }
        return next
    }

    fun parseConfig(text: String): IsolationConfig {
        val targets = mutableListOf<IsolationTarget>()
        val baseline = mutableListOf<BaselineMount>()
        var inBaseline = false
        for (line in text.lineSequence()) {
            val trimmed = line.trim()
            when {
                trimmed == "#BASELINE" -> {
                    require(!inBaseline) { "Duplicate config baseline separator" }
                    inBaseline = true
                }
                trimmed.isEmpty() || trimmed.startsWith('#') -> Unit
                inBaseline -> {
                    val columns = line.split('\t')
                    require(columns.size == 4 && columns.none { it.isEmpty() }) { "Invalid baseline row" }
                    baseline += BaselineMount(columns[0], columns[1], columns[2], columns[3])
                }
                else -> {
                    val columns = trimmed.split(whitespace)
                    require(columns.size in 1..2) { "Invalid target row" }
                    targets += IsolationTarget(number(columns[0]), columns.getOrNull(1)?.let(::number))
                }
            }
        }
        return IsolationConfig(text, targets.toList(), baseline.toList())
    }

    fun parseStatus(text: String): IsolationStatus {
        val lines = text.lineSequence().iterator()
        require(lines.hasNext() && lines.next() == "#ISOL_STATUS $STATUS_VERSION") { "Expected #ISOL_STATUS $STATUS_VERSION" }
        val instances = mutableMapOf<Long, MutableList<IsolationMountInstance>>()
        var instanceView: Long? = null
        val fields = mutableMapOf<String, String>()
        val views = mutableListOf<IsolationView>()
        val bindings = mutableListOf<IsolationBinding>()
        val projects = mutableListOf<Long>()
        for (line in lines) {
            if (line.isBlank()) continue
            val key = line.substringBefore(' ')
            val value = line.substringAfter(' ', "")
            if (key != "V" && key != "I") instanceView = null
            when (key) {
                "V" -> {
                    val view = parseView(value.trim().split(whitespace), 0)
                    views += view
                    instanceView = view.namespaceInode
                }
                "I" -> {
                    val inode = requireNotNull(instanceView) { "Mount instance without a view" }
                    instances.getOrPut(inode) { mutableListOf() } += parseInstance(value)
                }
                "C" -> {
                    val columns = value.trim().split(whitespace)
                    val view = parseView(columns, 1)
                    bindings += IsolationBinding(number(columns[0]), view)
                }
                "P" -> projects += number(value.trim())
                else -> require(fields.put(key, value) == null) { "Duplicate status field: $key" }
            }
        }
        fun field(key: String): String = requireNotNull(fields[key]) { "Missing status field: $key" }
        val targetCount = count(field("cfg_targets"))
        require(
            count(field("views")) == views.size &&
                count(field("bind")) == bindings.size &&
                count(field("proj")) == projects.size,
        ) { "Inconsistent status counts" }
        return IsolationStatus(
            number(field("cfg_bytes")),
            targetCount,
            count(field("cfg_baseline")),
            flag(field("uts_have")),
            field("uts_release"),
            field("uts_version"),
            views.toList(),
            bindings.toList(),
            projects.toList(),
            instances.mapValues { (_, rows) -> rows.toList() },
        )
    }

    private fun parseInstance(value: String): IsolationMountInstance {
        val device = value.substringBefore(' ')
        val parts = device.split(':')
        require(parts.size == 2) { "Invalid mount instance device" }
        parts.forEach { number(it) }
        val paths = value.substringAfter(' ', "").split('\t')
        require(paths.size == 9 && paths[0].isNotEmpty()) { "Invalid mount instance paths (expected 9 columns)" }
        return IsolationMountInstance(
            device = device,
            scope = paths[0],
            base = paths[1],
            delta = paths[2],
            nodes = paths[3],
            live = paths[4],
            servelist = paths[5],
            bootId = paths[6],
            dynSpec = paths[7],
            spaceSpec = paths[8],
        )
    }

    private fun parseView(columns: List<String>, start: Int): IsolationView {
        require(columns.size == start + 3) { "Invalid isolation view row" }
        return IsolationView(number(columns[start]), flag(columns[start + 1]), number(columns[start + 2]))
    }

    private fun flag(text: String): Boolean = when (text) {
        "0" -> false
        "1" -> true
        else -> throw IllegalArgumentException("Invalid protocol flag")
    }

    private fun count(text: String): Int = number(text).let {
        require(it <= Int.MAX_VALUE) { "Protocol count exceeds supported range" }
        it.toInt()
    }

    private fun number(text: String): Long {
        require(text.isNotEmpty() && text.all { it in '0'..'9' }) { "Invalid protocol number" }
        return requireNotNull(text.toLongOrNull()) { "Protocol number exceeds supported range" }
    }
}
