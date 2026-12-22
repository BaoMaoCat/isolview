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
                        error = "目标 ${result.display} 由宿主绑定 ${result.blockedBy} 提供，节点覆写会被遮住"
                    path in existingTargets || result.display in existingTargets ->
                        error = "已存在针对 ${result.display} 的覆写规则，请直接点击编辑"
                    result.missing && path !in pendingNodes -> onMissing(path, cleanSource)
                    else -> onAdd(path, cleanSource, openEditor)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                error = e.message ?: "校验目标路径失败"
            } finally {
                busy = false
            }
        }
    }

    if (hidden) return
    AlertDialog(
        onDismissRequest = { if (!busy) onDismiss() },
        title = { Text("新增自定义文件覆写") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Text(
                    "填已有目录会沿用宿主文件名，填完整文件路径可重命名。填 /proc/self/mountinfo 时将打开专用挂载表编辑器。",
                    fontSize = 12.sp,
                    color = Color(0xFF4D625E),
                    lineHeight = 17.sp,
                )
                OutlinedTextField(
                    value = target,
                    onValueChange = { target = it; error = null },
                    enabled = !busy,
                    label = { Text("目标目录或文件路径") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                OutlinedTextField(
                    value = source,
                    onValueChange = { source = it; error = null },
                    enabled = !busy,
                    label = { Text("宿主源文件路径（可选，留空则在线编辑）") },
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
                        Text("校验并编辑内容")
                    }
                } else {
                    Button(enabled = !busy && target.isNotBlank(), onClick = { submit(openEditor = false) }) {
                        Text("校验并添加")
                    }
                }
            }
        },
        dismissButton = {
            TextButton(enabled = !busy, onClick = onDismiss) { Text("取消") }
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
    val resolver = LocalContext.current.contentResolver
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
                message = "文件超过 256 KiB，不支持在线编辑；请直接替换宿主源文件路径或重新导入。"
                isError = true
            } else {
                text = loaded
            }
        } catch (c: CancellationException) {
            throw c
        } catch (e: Exception) {
            message = e.message ?: "读取文件失败"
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
                    checkNotNull(resolver.openInputStream(uri)) { "无法打开文件" }.use { ins ->
                        while (true) {
                            val n = ins.read(buf)
                            if (n < 0) break
                            require(out.size() + n <= OV_RAW_LIMIT) { "导入文本超过 256 KiB，请直接填写宿主路径" }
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
                message = e.message ?: "导入失败"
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
                    checkNotNull(resolver.openOutputStream(uri, "wt")) { "无法写入文件" }
                        .use { it.write(content.toByteArray()) }
                }
                message = "已导出文件"
                isError = false
            } catch (e: Exception) {
                message = e.message ?: "导出失败"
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
                    TextButton(onClick = onDismiss, enabled = !busy) { Text("取消") }
                    Text("编辑覆写内容", Modifier.weight(1f), fontWeight = FontWeight.Bold, fontSize = 19.sp)
                    Button(enabled = !busy, onClick = { onApply(text) }) { Text("应用草稿") }
                }
                Text("目标：$targetPath", color = ovMint, fontSize = 12.sp, fontFamily = FontFamily.Monospace)
                Text(
                    "保存视图后将写入独立只读副本（不混入写层），重新装配后生效。",
                    fontSize = 12.sp,
                    color = Color(0xFF4D625E),
                )
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    TextButton(enabled = !busy, onClick = { importer.launch(arrayOf("*/*")) }) { Text("导入") }
                    TextButton(enabled = !busy, onClick = {
                        val name = BaselineRepository.sanitizeFilename(targetPath, "override")
                        exporter.launch("$planId-$name")
                    }) { Text("导出") }
                    Spacer(Modifier.weight(1f))
                    TextButton(enabled = !busy, onClick = onDelete) { Text("删除规则", color = ovRose) }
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
                            message = "文本超过 256 KiB"
                            isError = true
                        }
                    },
                    enabled = !busy,
                    modifier = Modifier.fillMaxWidth().weight(1f).padding(bottom = 12.dp),
                    textStyle = LocalTextStyle.current.copy(fontFamily = FontFamily.Monospace, fontSize = 13.sp),
                    placeholder = { Text("在此输入或导入要覆写的文件内容（留空表示 0 字节空文件）") },
                )
            }
        }
    }
}
