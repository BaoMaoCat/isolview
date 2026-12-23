// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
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
    val context = LocalContext.current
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
                error = e.message ?: context.getString(R.string.editor_read_node_error)
            } finally {
                busy = false
            }
        }
    }
    LaunchedEffect(request) { if (path.isNotBlank() && node == null) load() }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(if (request.fileSource != null) stringResource(R.string.editor_create_node) else stringResource(R.string.editor_override_node)) },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(path, {
                    path = it
                    node = null
                    error = null
                }, enabled = !busy && request.path.isBlank(), singleLine = true, label = { Text(stringResource(R.string.editor_absolute_path)) })
                OutlinedTextField(reference, {
                    reference = it
                    node = null
                    error = null
                }, enabled = !busy, singleLine = true, label = { Text(stringResource(R.string.editor_reference)) })
                OutlinedButton(onClick = { load() }, enabled = !busy && path.isNotBlank()) {
                    Text(if (node == null) stringResource(R.string.editor_load_node) else stringResource(R.string.editor_reload))
                }
                if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                node?.let { edit ->
                    val f = edit.fields
                    Text(when {
                        edit.reference.isNotBlank() -> stringResource(R.string.editor_reference_node, edit.reference)
                        edit.created -> stringResource(R.string.editor_default_node)
                        else -> stringResource(R.string.editor_existing_node)
                    })
                    val selinuxLabel = values[23].orEmpty().ifBlank { stringResource(R.string.editor_unset) }
                    Text(stringResource(R.string.editor_permissions, mode, values[4].toString(), values[5].toString(), selinuxLabel))
                    Text(stringResource(R.string.editor_metadata, values[7].toString(), f[6], f[10], f[8], f[9]))
                    if (edit.instance.scope == "/proc") {
                        Text(stringResource(R.string.editor_static_proc))
                    } else if (edit.created || edit.linked) {
                        Text(stringResource(R.string.editor_parent_exists))
                    }
                    if (edit.created && !edit.linked) Text(stringResource(R.string.editor_next_content))
                    TextButton(onClick = { advanced = !advanced }) {
                        Text(if (advanced) stringResource(R.string.editor_collapse) else stringResource(R.string.editor_advanced))
                    }
                    if (advanced) {
                        OutlinedTextField(mode, { mode = it }, singleLine = true, label = { Text(stringResource(R.string.editor_mode)) })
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
                }) { Text(if (node?.created == true) stringResource(R.string.editor_confirm_create) else stringResource(R.string.editor_apply_to_draft)) }
            }
        },
        dismissButton = { TextButton(onClick = onDismiss) { Text(stringResource(R.string.editor_cancel)) } },
    )
}
