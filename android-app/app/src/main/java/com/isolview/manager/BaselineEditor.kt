// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import java.io.ByteArrayOutputStream
import java.io.InputStream

internal object BaselineEditor {
    private val spaces = Regex("[ \\t]+")
    private const val LIMIT = 16 * 1024 * 1024
    val labels get() = listOf(
        modelText(R.string.iv_mount_id) { "挂载 ID" }, modelText(R.string.iv_parent_id) { "父挂载 ID" }, modelText(R.string.iv_device_number) { "设备号（主:次）" }, modelText(R.string.iv_root) { "根目录" }, modelText(R.string.iv_mount_point) { "挂载点" }, modelText(R.string.iv_mount_options) { "挂载选项" },
        modelText(R.string.iv_optional_fields) { "可选字段（可留空）" }, modelText(R.string.iv_filesystem) { "文件系统" }, modelText(R.string.iv_source) { "来源" }, modelText(R.string.iv_super_options) { "超级块选项" },
    )

    data class Row(val line: Int, val text: String, val fields: List<String>)

    fun parse(text: String): List<Row> {
        require(text.isNotBlank()) { modelText(R.string.iv_empty_mounts) { "挂载表不能为空" } }
        require(text.toByteArray().size <= LIMIT) { modelText(R.string.iv_big_mounts) { "挂载表超过 16 MiB" } }
        require('\u0000' !in text && '\r' !in text) { modelText(R.string.iv_newline) { "请使用 LF 换行，不能包含 NUL" } }
        val ids = mutableSetOf<Int>()
        return buildList {
            text.splitToSequence('\n').forEachIndexed { index, row ->
                if (row.isBlank()) return@forEachIndexed
                val fields = row.trim(' ', '\t').split(spaces)
                val device = fields.getOrNull(2)?.split(':')
                val separator = fields.indexOf("-")
                val id = fields.first().toIntOrNull()
                require(
                    separator >= 6 && fields.size == separator + 4 &&
                        id != null && id > 0 && fields[1].toUIntOrNull() != null &&
                        device?.size == 2 && device.all { it.toUIntOrNull() != null } &&
                        fields[3].startsWith('/') && fields[4].startsWith('/')
                ) { modelText(R.string.iv_bad_mount_row, index + 1) { "第 ${index + 1} 行格式错误，请检查 ID、设备号、路径与分隔符" } }
                require(ids.add(id)) { modelText(R.string.iv_duplicate_mount, index + 1, id) { "第 ${index + 1} 行挂载 ID $id 重复" } }
                val optional = fields.subList(6, separator).joinToString(" ")
                add(Row(index, row, fields.take(6) + optional + fields.takeLast(3)))
            }
        }
    }

    fun validateMountInfo(text: String) {
        parse(text)
    }

    fun update(text: String, line: Int?, fields: List<String>?): String {
        val lines = text.split('\n').toMutableList()
        if (fields == null) {
            lines.removeAt(requireNotNull(line))
        } else {
            require(fields.size == labels.size)
            fields.forEachIndexed { i, value ->
                require('\n' !in value && (i == 6 || (value.isNotBlank() && !spaces.containsMatchIn(value)))) {
                    modelText(R.string.iv_field_format, labels[i]) { "请检查${labels[i]}，路径空格请写成 \\040" }
                }
            }
            val row = (fields.take(7).filter { it.isNotBlank() } + "-" + fields.takeLast(3)).joinToString(" ")
            if (text.isBlank()) lines[0] = row
            else if (line != null) lines[line] = row
            else lines.add(if (text.endsWith('\n')) lines.lastIndex else lines.size, row)
        }
        return lines.joinToString("\n").also(::validateMountInfo)
    }

    fun importText(stream: InputStream): String {
        val buffer = ByteArray(8192)
        val bytes = ByteArrayOutputStream()
        while (true) {
            val n = stream.read(buffer)
            if (n < 0) break
            require(bytes.size() + n <= LIMIT) { modelText(R.string.iv_big_file) { "文件超过 16 MiB" } }
            bytes.write(buffer, 0, n)
        }
        return bytes.toByteArray().decodeToString(throwOnInvalidSequence = true)
            .removePrefix("\uFEFF").replace("\r\n", "\n").also(::validateMountInfo)
    }

    fun diff(original: List<Row>, edited: List<Row>): List<String> {
        val before = original.associateBy { it.fields.first() }
        val after = edited.associateBy { it.fields.first() }
        return buildList {
            for ((id, row) in before) if (after[id]?.text != row.text) add("− ${row.text}")
            for ((id, row) in after) if (before[id]?.text != row.text) add("+ ${row.text}")
            if (before.keys.filter { it in after } != after.keys.filter { it in before }) add(modelText(R.string.iv_mount_order) { "挂载顺序发生变化" })
        }
    }
}
