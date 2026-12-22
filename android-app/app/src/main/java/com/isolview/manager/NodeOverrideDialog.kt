// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch

internal data class NodeRequest(val path: String = "", val fileSource: String? = null)

@Composable
internal fun NodeOverrideDialog(
    request: NodeRequest,
    instances: List<PlanInstance>,
    pending: Map<String, NodeOverride>,
    liveBinds: List<LiveBind>,
    servelist: String,
    onDismiss: () -> Unit,
    onApply: (NodeOverride) -> Unit,
) {
    var path by remember { mutableStateOf(request.path) }
    var reference by remember { mutableStateOf("") }
    var node by remember { mutableStateOf(pending[path]) }
    var mode by remember { mutableStateOf(node?.permissions.orEmpty()) }
    var values by remember { mutableStateOf(nodeLabels.keys.associateWith { node?.fields?.get(it).orEmpty() }) }
    var advanced by remember { mutableStateOf(false) }
    var busy by remember { mutableStateOf(false) }
    var error by remember { mutableStateOf<String?>(null) }
    val scope = rememberCoroutineScope()

    fun load() {
        val target = normalizePosixPath(path)
        val ref = normalizePosixPath(reference)
        busy = true
        error = null
        scope.launch {
            try {
                NodeTables.checkVirtualTargets(listOf(target), liveBinds, servelist)
                val draft = pending[target]
                val loaded = if (draft != null && ref.isEmpty()) draft
                    else NodeTables.lookup(instances, target, ref, pending.values)
                val result = if (loaded.created && !request.fileSource.isNullOrBlank()) {
                    loaded.sized(NodeTables.sourceSize(request.fileSource))
                } else loaded
                path = target
                node = result.copy(linked = request.fileSource != null || draft?.linked == true)
                mode = result.permissions
                values = nodeLabels.keys.associateWith { result.fields[it] }
                advanced = result.created && result.reference.isEmpty()
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                error = e.message ?: "读取节点失败"
            } finally {
                busy = false
            }
        }
    }
    LaunchedEffect(request) { if (path.isNotBlank() && node == null) load() }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(if (request.fileSource != null) "创建视图节点" else "自定义视图节点覆写") },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(path, {
                    path = it
                    node = null
                    error = null
                }, enabled = !busy && request.path.isBlank(), singleLine = true, label = { Text("目标绝对路径") })
                OutlinedTextField(reference, {
                    reference = it
                    node = null
                    error = null
                }, enabled = !busy, singleLine = true, label = { Text("参考路径（留空自动匹配）") })
                OutlinedButton(onClick = { load() }, enabled = !busy && path.isNotBlank()) {
                    Text(if (node == null) "读取节点 / 自动生成" else "重新读取")
                }
                if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                node?.let { edit ->
                    val f = edit.fields
                    Text(when {
                        edit.reference.isNotBlank() -> "参考节点：${edit.reference}（含时间与标签，请核对）"
                        edit.created -> "无同类模板。已填入默认权限和当前时间，请手动核对属性。"
                        else -> "已读取现有节点，保留原文件内容与 nid。"
                    })
                    Text("权限 $mode · UID ${values[4]} · GID ${values[5]}\nSELinux：${values[23].orEmpty().ifBlank { "未设置" }}")
                    Text("inode ${values[7]} · nlink ${f[6]} · nid ${f[10]}\n${f[8]} 字节 · ${f[9]} 块（512 B）")
                    if (edit.instance.scope == "/proc") {
                        Text("静态 proc 节点保留上报大小和块数，实际读取内容来自文件覆写。")
                    } else if (edit.created || edit.linked) {
                        Text("父目录已存在。关联文件的大小和块数在保存时按内容计算。")
                    }
                    if (edit.created && !edit.linked) Text("新节点将继续进入文件内容编辑。")
                    TextButton(onClick = { advanced = !advanced }) {
                        Text(if (advanced) "收起高级属性" else "高级属性编辑")
                    }
                    if (advanced) {
                        OutlinedTextField(mode, { mode = it }, singleLine = true, label = { Text("权限（八进制）") })
                        for ((i, label) in nodeLabels) {
                            OutlinedTextField(values.getValue(i), { values = values + (i to it) },
                                singleLine = true, label = { Text(label) })
                        }
                    }
                }
            }
        },
        confirmButton = {
            Column {
                error?.let { Text(it, color = MaterialTheme.colorScheme.error) }
                Button(enabled = !busy && node != null, onClick = {
                    val current = node ?: return@Button
                    try {
                        onApply(current.edited(mode, values))
                    } catch (e: IllegalArgumentException) {
                        error = e.message
                    }
                }) { Text(if (node?.created == true) "确认创建" else "应用到草稿") }
            }
        },
        dismissButton = { TextButton(onClick = onDismiss) { Text("取消") } },
    )
}
