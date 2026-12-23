// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.io.ByteArrayOutputStream
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private val ovMint = Color(0xFF16634D)
private val ovRose = Color(0xFF9D344F)
private const val OV_RAW_LIMIT = 256 * 1024

@Composable
internal fun AddOverrideDialog(
    instances: List<PlanInstance>,
    liveBinds: List<LiveBind>,
    replaceSystemPassthrough: Boolean = false,
    existingTargets: Set<String>,
    pendingNodes: Set<String>,
    hidden: Boolean,
    onMissing: (String, String) -> Unit,
    onDismiss: () -> Unit,
    onAddMountInfo: () -> Unit,
    onAdd: (targetPath: String, sourcePath: String, openEditor: Boolean) -> Unit,
) {
    var target by remember { mutableStateOf("") }
    var source by remember { mutableStateOf("") }
    var busy by remember { mutableStateOf(false) }
    var error by remember { mutableStateOf<String?>(null) }
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    fun submit(openEditor: Boolean) {
        val cleanSource = normalizePosixPath(source)
        busy = true
        error = null
        scope.launch {
            try {
                val result = BaselineRepository.resolveOverride(
                    instances, liveBinds, target, cleanSource, replaceSystemPassthrough,
                )
                target = result.display
                val path = result.path
                when {
                    path == BaselineRepository.MOUNTINFO_TARGET -> onAddMountInfo()
                    result.blockedBy != null ->
                        error = context.getString(R.string.editor_blocked_target, result.display, result.blockedBy)
                    path in existingTargets || result.display in existingTargets ->
                        error = context.getString(R.string.editor_existing_target, result.display)
                    result.missing && path !in pendingNodes -> onMissing(path, cleanSource)
                    else -> onAdd(path, cleanSource, openEditor)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                error = e.message ?: context.getString(R.string.editor_target_error)
            } finally {
                busy = false
            }
        }
    }

    if (hidden) return
    AlertDialog(
        onDismissRequest = { if (!busy) onDismiss() },
        title = { Text(stringResource(R.string.editor_new_override)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Text(
                    stringResource(R.string.editor_override_help),
                    fontSize = 12.sp,
                    color = Color(0xFF4D625E),
                    lineHeight = 17.sp,
                )
                OutlinedTextField(
                    value = target,
                    onValueChange = { target = it; error = null },
                    enabled = !busy,
                    label = { Text(stringResource(R.string.editor_target)) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                OutlinedTextField(
                    value = source,
                    onValueChange = { source = it; error = null },
                    enabled = !busy,
                    label = { Text(stringResource(R.string.editor_host_source)) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                error?.let { Text(it, color = ovRose, fontSize = 12.sp, lineHeight = 17.sp) }
            }
        },
        confirmButton = {
            Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                if (source.isBlank()) {
                    Button(enabled = !busy && target.isNotBlank(), onClick = { submit(openEditor = true) }) {
                        Text(stringResource(R.string.editor_validate_edit))
                    }
                } else {
                    Button(enabled = !busy && target.isNotBlank(), onClick = { submit(openEditor = false) }) {
                        Text(stringResource(R.string.editor_validate_add))
                    }
                }
            }
        },
        dismissButton = {
            TextButton(enabled = !busy, onClick = onDismiss) { Text(stringResource(R.string.editor_cancel)) }
        },
    )
}

@Composable
internal fun FileOverrideEditorScreen(
    planId: String,
    targetPath: String,
    sourcePath: String,
    initialDraft: String?,
    onApply: (String) -> Unit,
    onDelete: () -> Unit,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val resolver = context.contentResolver
    val scope = rememberCoroutineScope()
    var text by remember(targetPath, sourcePath, initialDraft) { mutableStateOf(initialDraft.orEmpty()) }
    var busy by remember { mutableStateOf(initialDraft == null && sourcePath.isNotBlank()) }
    var message by remember { mutableStateOf<String?>(null) }
    var isError by remember { mutableStateOf(false) }

    LaunchedEffect(sourcePath, initialDraft) {
        if (initialDraft != null || sourcePath.isBlank()) {
            busy = false
            return@LaunchedEffect
        }
        busy = true
        message = null
        isError = false
        try {
            val loaded = withContext(Dispatchers.IO) { BaselineRepository.read(sourcePath) }
            if (loaded.length > OV_RAW_LIMIT) {
                message = context.getString(R.string.editor_large_file)
                isError = true
            } else {
                text = loaded
            }
        } catch (c: CancellationException) {
            throw c
        } catch (e: Exception) {
            message = e.message ?: context.getString(R.string.editor_read_failed)
            isError = true
        } finally {
            busy = false
        }
    }

    val importer = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) scope.launch {
            busy = true
            message = null
            isError = false
            try {
                val imported = withContext(Dispatchers.IO) {
                    val out = ByteArrayOutputStream()
                    val buf = ByteArray(8192)
                    checkNotNull(resolver.openInputStream(uri)) { context.getString(R.string.editor_open_failed) }.use { ins ->
                        while (true) {
                            val n = ins.read(buf)
                            if (n < 0) break
                            require(out.size() + n <= OV_RAW_LIMIT) { context.getString(R.string.editor_large_import) }
                            out.write(buf, 0, n)
                        }
                    }
                    out.toByteArray().decodeToString(throwOnInvalidSequence = true)
                        .removePrefix("\uFEFF").replace("\r\n", "\n")
                }
                text = imported
            } catch (c: CancellationException) {
                throw c
            } catch (e: Exception) {
                message = e.message ?: context.getString(R.string.editor_import_failed)
                isError = true
            } finally {
                busy = false
            }
        }
    }

    val exporter = rememberLauncherForActivityResult(ActivityResultContracts.CreateDocument("text/plain")) { uri ->
        if (uri != null) scope.launch {
            val content = text
            try {
                withContext(Dispatchers.IO) {
                    checkNotNull(resolver.openOutputStream(uri, "wt")) { context.getString(R.string.editor_write_failed) }
                        .use { it.write(content.toByteArray()) }
                }
                message = context.getString(R.string.editor_exported)
                isError = false
            } catch (e: Exception) {
                message = e.message ?: context.getString(R.string.editor_export_failed)
                isError = true
            }
        }
    }

    OverrideEditorPage(onBack = { if (!busy) onDismiss() }) {
        Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
            Column(
                Modifier.fillMaxSize().imePadding().padding(horizontal = 18.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    TextButton(onClick = onDismiss, enabled = !busy) { Text(stringResource(R.string.editor_cancel)) }
                    Text(stringResource(R.string.editor_override_title), Modifier.weight(1f), fontWeight = FontWeight.Bold, fontSize = 19.sp)
                    Button(enabled = !busy, onClick = { onApply(text) }) { Text(stringResource(R.string.editor_apply_draft)) }
                }
                Text(stringResource(R.string.editor_target_path, targetPath), color = ovMint, fontSize = 12.sp, fontFamily = FontFamily.Monospace)
                Text(
                    stringResource(R.string.editor_override_save),
                    fontSize = 12.sp,
                    color = Color(0xFF4D625E),
                )
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    TextButton(enabled = !busy, onClick = { importer.launch(arrayOf("*/*")) }) { Text(stringResource(R.string.editor_import)) }
                    TextButton(enabled = !busy, onClick = {
                        val name = BaselineRepository.sanitizeFilename(targetPath, "override")
                        exporter.launch("$planId-$name")
                    }) { Text(stringResource(R.string.editor_export)) }
                    Spacer(Modifier.weight(1f))
                    TextButton(enabled = !busy, onClick = onDelete) { Text(stringResource(R.string.editor_delete_override), color = ovRose) }
                }
                if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                message?.let { Text(it, color = if (isError) ovRose else ovMint, fontSize = 13.sp) }
                OutlinedTextField(
                    value = text,
                    onValueChange = {
                        if (it.length <= OV_RAW_LIMIT) {
                            text = it
                            message = null
                        } else {
                            message = context.getString(R.string.editor_text_limit)
                            isError = true
                        }
                    },
                    enabled = !busy,
                    modifier = Modifier.fillMaxWidth().weight(1f).padding(bottom = 12.dp),
                    textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 13.sp),
                    placeholder = { Text(stringResource(R.string.editor_content_hint)) },
                )
            }
        }
    }
}
