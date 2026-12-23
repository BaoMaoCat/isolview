// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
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
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private enum class Mode(val label: Int) { Rows(R.string.editor_rows), Raw(R.string.editor_raw), Changes(R.string.editor_changes) }
private enum class Confirm(val title: Int) {
    Import(R.string.editor_confirm_import), Restore(R.string.editor_confirm_restore), Discard(R.string.editor_confirm_discard),
}
private val mint = Color(0xFF16634D)
private val rose = Color(0xFF9D344F)
private const val RAW_LIMIT = 256 * 1024

@Composable
internal fun BaselineEditorScreen(
    planId: String,
    path: String,
    draft: String?,
    onApply: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val resolver = context.contentResolver
    val scope = rememberCoroutineScope()
    var original by remember { mutableStateOf<String?>(null) }
    var text by remember { mutableStateOf(draft.orEmpty()) }
    var mode by remember { mutableStateOf(Mode.Rows) }
    var busy by remember { mutableStateOf(true) }
    var message by remember { mutableStateOf<String?>(null) }
    var messageIsError by remember { mutableStateOf(false) }
    var query by remember { mutableStateOf("") }
    var editing by remember { mutableStateOf<BaselineEditor.Row?>(null) }
    var confirm by remember { mutableStateOf<Confirm?>(null) }

    suspend fun runTask(task: suspend () -> Unit) {
        busy = true
        message = null
        messageIsError = false
        try {
            task()
        } catch (cancel: CancellationException) {
            throw cancel
        } catch (error: Exception) {
            message = error.message ?: context.getString(R.string.editor_operation_failed)
            messageIsError = true
        } finally {
            busy = false
        }
    }

    LaunchedEffect(path) {
        runTask {
            val loaded = withContext(Dispatchers.IO) { BaselineRepository.read(path) }
            original = loaded
            if (draft == null) text = loaded
        }
    }
    val importer = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) scope.launch {
            runTask {
                text = withContext(Dispatchers.IO) {
                    checkNotNull(resolver.openInputStream(uri)) { context.getString(R.string.editor_open_failed) }.use(BaselineEditor::importText)
                }
                query = ""
                mode = Mode.Rows
            }
        }
    }
    val exporter = rememberLauncherForActivityResult(ActivityResultContracts.CreateDocument("text/plain")) { uri ->
        if (uri != null) scope.launch {
            val content = text
            runTask {
                withContext(Dispatchers.IO) {
                    checkNotNull(resolver.openOutputStream(uri, "wt")) { context.getString(R.string.editor_write_failed) }
                        .use { it.write(content.toByteArray()) }
                }
                message = context.getString(R.string.editor_table_exported)
            }
        }
    }

    val initial = draft ?: original.orEmpty()
    fun close() {
        if (busy) return
        if (text != initial) confirm = Confirm.Discard else onDismiss()
    }

    OverrideEditorPage(onBack = ::close) {
        Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
            Column(
                Modifier.fillMaxSize().imePadding().padding(horizontal = 18.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    TextButton(onClick = ::close, enabled = !busy) { Text(stringResource(R.string.editor_cancel)) }
                    Text(stringResource(R.string.editor_table_title), Modifier.weight(1f), fontWeight = FontWeight.Bold, fontSize = 20.sp)
                    Button(enabled = !busy && text.isNotBlank(), onClick = {
                        val content = text
                        scope.launch {
                            runTask {
                                withContext(Dispatchers.Default) { BaselineEditor.validateMountInfo(content) }
                                onApply(content)
                            }
                        }
                    }) { Text(stringResource(R.string.editor_apply_draft)) }
                }
                Text(path, color = mint, fontSize = 12.sp, maxLines = 2)
                Text(stringResource(R.string.editor_table_help), fontSize = 12.sp)
                Row(Modifier.horizontalScroll(rememberScrollState())) {
                    TextButton(enabled = !busy, onClick = {
                        if (text.isBlank()) importer.launch(arrayOf("*/*")) else confirm = Confirm.Import
                    }) { Text(stringResource(R.string.editor_import)) }
                    TextButton(enabled = !busy && text.isNotBlank(), onClick = {
                        exporter.launch("$planId-mountinfo.txt")
                    }) { Text(stringResource(R.string.editor_export)) }
                    TextButton(enabled = !busy && original != null && original != text,
                        onClick = { confirm = Confirm.Restore }) { Text(stringResource(R.string.editor_restore)) }
                }
                Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Mode.entries.forEach { tab ->
                        FilterChip(mode == tab, { mode = tab; message = null }, { Text(stringResource(tab.label)) }, enabled = !busy)
                    }
                }
                if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                message?.let { Text(it, color = if (messageIsError) rose else mint, fontSize = 13.sp, maxLines = 3) }
                if (mode == Mode.Raw) {
                    if (text.length > RAW_LIMIT) {
                        Text(stringResource(R.string.editor_large_table))
                    } else {
                        OutlinedTextField(
                            text, {
                                if (it.length <= RAW_LIMIT) {
                                    text = it
                                    message = null
                                } else {
                                    message = context.getString(R.string.editor_paste_limit)
                                    messageIsError = true
                                }
                            }, enabled = !busy,
                            modifier = Modifier.fillMaxWidth().weight(1f).padding(bottom = 12.dp),
                            textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 13.sp),
                        )
                    }
                } else if (!busy) {
                    key(text, mode) {
                        val content = text
                        val baseline = original
                        val changes = mode == Mode.Changes
                        val rows by produceState<Result<List<BaselineEditor.Row>>?>(null) {
                            value = withContext(Dispatchers.Default) { runCatching { BaselineEditor.parse(content) } }
                        }
                        val data = rows?.getOrNull()
                        when {
                            rows == null -> CircularProgressIndicator()
                            data == null -> {
                                Text(rows?.exceptionOrNull()?.message.orEmpty(), color = rose)
                                if (content.isBlank()) OutlinedButton(onClick = {
                                    editing = BaselineEditor.Row(-1, "", List(BaselineEditor.labels.size) { "" })
                                }) { Text(stringResource(R.string.editor_new_entry)) }
                            }
                            changes -> ChangeList(baseline, content, data, Modifier.weight(1f))
                            else -> {
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    OutlinedTextField(query, { query = it }, Modifier.weight(1f),
                                        singleLine = true, placeholder = { Text(stringResource(R.string.editor_search_mount)) })
                                    TextButton(onClick = {
                                        editing = BaselineEditor.Row(-1, "", List(BaselineEditor.labels.size) { "" })
                                    }) { Text(stringResource(R.string.editor_add)) }
                                }
                                val search = query
                                val matches by produceState(data, search, data) {
                                    value = if (search.isBlank()) data else withContext(Dispatchers.Default) {
                                        data.filter { it.text.contains(search, ignoreCase = true) }
                                    }
                                }
                                Text(stringResource(R.string.editor_matches, matches.size, data.size), color = mint, fontSize = 13.sp)
                                LazyColumn(
                                    modifier = Modifier.weight(1f),
                                    contentPadding = PaddingValues(bottom = 12.dp),
                                    verticalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    items(matches, key = { it.line }) { row ->
                                        Surface(Modifier.fillMaxWidth().clickable { editing = row },
                                            shape = RoundedCornerShape(14.dp), color = Color.White) {
                                            Column(Modifier.padding(14.dp)) {
                                                Text(row.fields[4], fontWeight = FontWeight.SemiBold)
                                                Text("${row.fields[7]}   ·   ${row.fields[2]}   ·   ID ${row.fields[0]}",
                                                    color = mint, fontSize = 13.sp)
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    editing?.let { row ->
        RowDialog(row, text, { editing = null }) { updated ->
            text = updated
            editing = null
            message = null
        }
    }
    confirm?.let { action ->
        AlertDialog(
            onDismissRequest = { confirm = null },
            title = { Text(stringResource(action.title)) },
            text = { Text(stringResource(R.string.editor_replace_warning)) },
            confirmButton = {
                TextButton(onClick = {
                    confirm = null
                    when (action) {
                        Confirm.Import -> importer.launch(arrayOf("*/*"))
                        Confirm.Restore -> { text = original.orEmpty(); query = ""; message = null }
                        Confirm.Discard -> onDismiss()
                    }
                }) { Text(stringResource(R.string.editor_confirm)) }
            },
            dismissButton = { TextButton(onClick = { confirm = null }) { Text(stringResource(R.string.editor_cancel)) } },
        )
    }
}

@Composable
private fun ChangeList(
    original: String?,
    content: String,
    data: List<BaselineEditor.Row>,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val diff by produceState<List<String>?>(null, original, content, context) {
        value = withContext(Dispatchers.Default) {
            val before = original?.let { runCatching { BaselineEditor.parse(it) }.getOrNull() }
            if (before == null) listOf(context.getString(R.string.editor_invalid_original))
            else BaselineEditor.diff(before, data).ifEmpty {
                listOf(if (original == content) context.getString(R.string.editor_unchanged) else context.getString(R.string.editor_line_breaks))
            }
        }
    }
    LazyColumn(
        modifier = modifier,
        contentPadding = PaddingValues(bottom = 12.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        items(diff.orEmpty()) { line ->
            Text(line, fontSize = 13.sp, fontFamily = FontFamily.Monospace,
                color = if (line.startsWith("−")) rose else mint)
        }
    }
}

@Composable
private fun RowDialog(row: BaselineEditor.Row, text: String, dismiss: () -> Unit, apply: (String) -> Unit) {
    val line = row.line.takeIf { it >= 0 }
    val fields = remember(row) { row.fields.toMutableStateList() }
    var error by remember { mutableStateOf<String?>(null) }
    var deleting by remember { mutableStateOf(false) }
    var busy by remember { mutableStateOf(false) }
    val scope = rememberCoroutineScope()
    AlertDialog(
        onDismissRequest = { if (!busy) dismiss() },
        title = {
            val title = when {
                deleting -> R.string.editor_delete_entry_prompt
                line == null -> R.string.editor_new_entry
                else -> R.string.editor_edit_entry
            }
            Text(stringResource(title))
        },
        text = {
            Column {
                error?.let { Text(it, color = rose) }
                if (deleting) Text(row.fields[4])
                else Column(Modifier.verticalScroll(rememberScrollState())) {
                    BaselineEditor.labels.forEachIndexed { index, label ->
                        OutlinedTextField(fields[index], { fields[index] = it }, label = { Text(label) },
                            singleLine = true, enabled = !busy)
                    }
                    if (line != null) TextButton(onClick = { deleting = true }, enabled = !busy) {
                        Text(stringResource(R.string.editor_delete_entry), color = rose)
                    }
                }
            }
        },
        confirmButton = {
            TextButton(enabled = !busy, onClick = {
                busy = true
                val values = if (deleting) null else fields.toList()
                scope.launch {
                    try {
                        apply(withContext(Dispatchers.Default) { BaselineEditor.update(text, line, values) })
                    } catch (e: IllegalArgumentException) {
                        error = e.message
                        busy = false
                    }
                }
            }) { Text(if (deleting) stringResource(R.string.editor_delete) else stringResource(R.string.editor_ok)) }
        },
        dismissButton = { TextButton(onClick = dismiss, enabled = !busy) { Text(stringResource(R.string.editor_cancel)) } },
    )
}
