// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import java.security.MessageDigest
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/** Immutable files let a running mount and an unsaved edit keep their original inputs. */
internal object BaselineRepository {
    const val MOUNTINFO_TARGET = "/proc/self/mountinfo"
    private const val ROOT = "/data/isolation/profiles"
    private const val LIMIT = 16 * 1024 * 1024

    sealed interface NodeCheck {
        data class Found(val scope: String, val nodesPath: String, val hasContent: Boolean) : NodeCheck
        data class Missing(val scope: String, val nodesPath: String) : NodeCheck
        data object Directory : NodeCheck
        data class Link(val path: String, val destination: String) : NodeCheck
        data class Error(val reason: String) : NodeCheck
    }

    internal fun matchingInstance(instances: List<PlanInstance>, targetPath: String): PlanInstance? {
        val clean = normalizePosixPath(targetPath)
        if (!clean.startsWith("/") || clean == "/") return null
        return instances
            .filter { inst ->
                val sc = normalizePosixPath(inst.scope)
                sc == "/" || clean.startsWith("$sc/")
            }
            .maxByOrNull { normalizePosixPath(it.scope).length }
    }

    internal fun escapeNodePath(path: String): String = buildString(path.length) {
        for (ch in path) {
            when (ch) {
                '\\' -> append("\\\\")
                ' ' -> append("\\040")
                '\t' -> append("\\011")
                '\n' -> append("\\012")
                else -> append(ch)
            }
        }
    }

    internal data class Destination(val display: String, val path: String, val missing: Boolean, val blockedBy: String? = null)

    internal suspend fun resolveDestination(
        target: String,
        source: String,
        binds: List<LiveBind>,
        isDirectory: suspend (String) -> Boolean,
        probe: suspend (String) -> NodeCheck,
    ): Destination {
        var display = normalizePosixPath(target)
        var path = display
        var appended = false
        val seen = mutableSetOf<String>()
        while (true) {
            if (path != "/") checkSource(path)
            require(seen.add(path) && seen.size <= 42) { modelText(R.string.iv_symlink_loop) { "目标路径存在循环或过多软链接" } }
            if (path == MOUNTINFO_TARGET) return Destination(display, path, false)
            val bind = binds.filter { path == it.destination || path.startsWith(it.destination + "/") }
                .maxByOrNull { it.destination.length }
            val hit = when {
                path == "/" -> NodeCheck.Directory
                bind != null && source.isNotBlank() -> {
                    val host = bind.source.trimEnd('/') + path.removePrefix(bind.destination)
                    checkSource(host)
                    if (!appended && isDirectory(host)) NodeCheck.Directory
                    else return Destination(display, path, false, bind.destination)
                }
                else -> probe(path)
            }
            when (hit) {
                NodeCheck.Directory -> {
                    require(source.isNotBlank()) { modelText(R.string.iv_full_name) { "在线编辑请填写完整的目标文件名" } }
                    require(!appended) { modelText(R.string.iv_directory_exists, display) { "$display 已是目录，请指定其他文件名" } }
                    val name = source.substringAfterLast('/')
                    display = display.trimEnd('/') + "/" + name
                    path = path.trimEnd('/') + "/" + name
                    appended = true
                }
                is NodeCheck.Link -> {
                    val dest = hit.destination
                    val prefix = if (dest.startsWith('/')) "" else hit.path.substringBeforeLast('/') + "/"
                    val parts = mutableListOf<String>()
                    for (part in (prefix + dest + path.removePrefix(hit.path)).split('/')) {
                        when (part) {
                            "", "." -> Unit
                            ".." -> if (parts.isNotEmpty()) parts.removeAt(parts.lastIndex)
                            else -> parts.add(part)
                        }
                    }
                    path = parts.joinToString("/", prefix = "/")
                }
                is NodeCheck.Error -> error(hit.reason)
                else -> {
                    require(appended || !target.trim().endsWith('/')) { modelText(R.string.iv_directory_missing, display) { "目标目录不存在：$display" } }
                    return Destination(display, path, hit is NodeCheck.Missing)
                }
            }
        }
    }

    suspend fun resolveOverride(
        instances: List<PlanInstance>,
        binds: List<LiveBind>,
        target: String,
        source: String,
        replaceSystemPassthrough: Boolean = false,
    ): Destination = withContext(Dispatchers.IO) {
        if (source.isNotEmpty()) checkSource(source)
        val activeBinds = if (replaceSystemPassthrough) {
            binds.filterNot {
                PlanScriptBuilder.systemPassthroughRule(it) != null ||
                    it.destination == "/proc/sys/kernel/random/boot_id"
            }
        } else {
            binds
        }
        val ptRoots = if (replaceSystemPassthrough) PlanScriptBuilder.systemPassthroughRoots(binds) else emptyList()
        resolveDestination(target, source, activeBinds, { host ->
            RootDeviceSource.command("if [ -d ${RootDeviceSource.shellLiteral(host)} ]; then echo DIR; fi").trim() == "DIR"
        }) { path ->
            when {
                instances.any { normalizePosixPath(it.scope) == path } -> NodeCheck.Directory
                ptRoots.any { path.startsWith("$it/") } -> NodeCheck.Found("/", "", hasContent = false)
                else -> checkOverrideTarget(instances, path, source, source.isEmpty())
            }
        }
    }

    private fun unescapePath(value: String) = Regex("""\\\\|\\040""").replace(value) {
        if (it.value == "\\040") " " else "\\"
    }

    private suspend fun checkOverrideTarget(
        instances: List<PlanInstance>,
        targetPath: String,
        sourcePath: String,
        hasDraft: Boolean,
    ): NodeCheck = withContext(Dispatchers.IO) {
        val cleanTarget = normalizePosixPath(targetPath)
        if (!cleanTarget.startsWith("/") || cleanTarget == "/" ||
            cleanTarget.any { it.isISOControl() || it == '\t' }
        ) {
            return@withContext NodeCheck.Error(modelText(R.string.iv_target_path) { "目标视图路径须为规范的绝对文件路径" })
        }
        val inst = matchingInstance(instances, cleanTarget)
            ?: return@withContext NodeCheck.Error(modelText(R.string.iv_matching_mount, cleanTarget) { "找不到与 $cleanTarget 匹配的 isolview 挂载实例" })
        val nodesPath = normalizePosixPath(inst.nodes)
        if (nodesPath.isBlank()) {
            return@withContext NodeCheck.Error(modelText(R.string.iv_missing_nodes, inst.scope) { "实例 ${inst.scope} 未配置节点表路径 (nodes)" })
        }
        val cleanSrc = normalizePosixPath(sourcePath)
        if (!hasDraft && cleanSrc.isNotBlank()) {
            runCatching { checkSource(cleanSrc) }.onFailure {
                return@withContext NodeCheck.Error(it.message ?: modelText(R.string.iv_source_invalid) { "宿主源路径不合法" })
            }
        }
        val escaped = escapeNodePath(cleanTarget)
        val checkSrcFlag = if (!hasDraft && cleanSrc.isNotBlank()) "1" else "0"
        val script = """
            set -u
            [ "${'$'}(id -u)" = 0 ] || { echo 'ERR:未获得 root 权限'; exit 0; }
            nf=${RootDeviceSource.shellLiteral(nodesPath)}
            [ -f "${'$'}nf" ] || { echo 'ERR:节点表不存在'; exit 0; }
            if [ "$checkSrcFlag" = 1 ]; then
                sf=${RootDeviceSource.shellLiteral(cleanSrc)}
                [ -f "${'$'}sf" ] && [ ! -L "${'$'}sf" ] || { echo 'ERR:宿主源文件不存在或为符号链接'; exit 0; }
            fi
            export tgt=${RootDeviceSource.shellLiteral(escaped)}
            hit=${'$'}(awk '
                BEGIN { t=ENVIRON["tgt"]; follow=$checkSrcFlag }
                ${'$'}1=="E" && ${'$'}2==t && (!follow || ${'$'}3!="l") { print ${'$'}3, ${'$'}11; exit }
                follow && ${'$'}1=="E" && ${'$'}3=="l" && (${'$'}2==t || index(t,${'$'}2 "/")==1) {
                    print "LINK", ${'$'}2, ${'$'}NF; exit
                }
            ' "${'$'}nf") || exit 1
            if [ -z "${'$'}hit" ]; then
                echo 'MISS'
            else
                echo "HIT:${'$'}hit"
            fi
        """.trimIndent()
        val out = runCatching { RootDeviceSource.command(script, maxOutput = 4096).trim() }
            .getOrElse { return@withContext NodeCheck.Error(it.message ?: modelText(R.string.iv_nodes_validation) { "校验节点表失败" }) }
        when {
            out.startsWith("ERR:") -> NodeCheck.Error(out.removePrefix("ERR:"))
            out == "MISS" -> NodeCheck.Missing(inst.scope, nodesPath)
            out.startsWith("HIT:") -> {
                val parts = out.removePrefix("HIT:").split(' ').filter { it.isNotEmpty() }
                val kind = parts.getOrNull(0).orEmpty()
                if (kind == "d") return@withContext NodeCheck.Directory
                if (kind == "LINK" && parts.size == 3) {
                    return@withContext NodeCheck.Link(unescapePath(parts[1]), unescapePath(parts[2]))
                }
                val nid = parts.getOrNull(1)?.toLongOrNull() ?: 0L
                NodeCheck.Found(inst.scope, nodesPath, hasContent = nid > 0L)
            }
            else -> NodeCheck.Error(modelText(R.string.iv_nodes_output, out) { "节点表校验返回异常：$out" })
        }
    }

    internal fun checkSource(path: String) {
        require(path.startsWith("/") && path.length < 4096 &&
            path.none { it.isISOControl() } && path.split('/').drop(1).none { it in setOf("", ".", "..") }
        ) { modelText(R.string.iv_baseline_absolute) { "基线文件需要规范的绝对路径" } }
    }

    suspend fun read(path: String): String = withContext(Dispatchers.IO) {
        checkSource(path)
        val script = """
            set -e
            [ "${'$'}(id -u)" = 0 ]
            f=${RootDeviceSource.shellLiteral(path)}
            [ -f "${'$'}f" ] && [ ! -L "${'$'}f" ] || { echo '文件不存在或为符号链接'; exit 1; }
            n=${'$'}(stat -c %s "${'$'}f")
            [ "${'$'}n" -gt 0 ] && [ "${'$'}n" -le $LIMIT ] || { echo '文件为空或超过 16 MiB'; exit 1; }
            echo "${'$'}n"
            cat "${'$'}f"
        """.trimIndent()
        val result = RootDeviceSource.command(script, maxOutput = LIMIT + 32)
        val content = result.substringAfter('\n', "")
        check(result.substringBefore('\n').toIntOrNull() == content.toByteArray().size && '\uFFFD' !in content) {
            modelText(R.string.iv_encoding) { "读取长度或编码异常，请检查文件后重试" }
        }
        content
    }

    internal fun destination(id: String, filename: String, bytes: ByteArray): String {
        require(AssemblyPlanIds.isValid(id))
        require(filename.matches(Regex("[A-Za-z0-9_][A-Za-z0-9_.-]*"))) { modelText(R.string.iv_filename) { "文件名仅支持英文、数字、点、下划线和连字符" } }
        val hash = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
        return "$ROOT/$id/$hash/$filename"
    }

    internal fun sanitizeFilename(raw: String, fallback: String): String {
        val candidate = raw.substringAfterLast('/').trim()
        val safe = candidate.replace(Regex("[^A-Za-z0-9_.-]"), "_").trimStart('.')
        return if (safe.isNotEmpty() && safe[0].let { it.isLetterOrDigit() || it == '_' }) safe else fallback
    }

    private suspend fun storeBytes(id: String, filename: String, bytes: ByteArray): String {
        val target = destination(id, filename, bytes)
        val dir = target.substringBeforeLast('/')
        val hash = dir.substringAfterLast('/')
        val script = """
            set -eu
            [ "${'$'}(id -u)" = 0 ]
            umask 077
            for d in /data/isolation $ROOT $ROOT/$id $dir; do
                [ ! -L "${'$'}d" ] || exit 1
                if [ ! -d "${'$'}d" ]; then mkdir "${'$'}d"; fi
                [ "${'$'}(stat -c %u "${'$'}d")" = 0 ] || exit 1
            done
            tmp=${'$'}(mktemp $dir/.write.XXXXXX)
            trap 'rm -f "${'$'}tmp"' EXIT
            cat > "${'$'}tmp"
            actual=${'$'}(sha256sum "${'$'}tmp")
            [ "${'$'}{actual%% *}" = "$hash" ] || exit 1
            [ ! -L $target ] && [ ! -d $target ] || exit 1
            mv -f "${'$'}tmp" $target
        """.trimIndent()
        RootDeviceSource.command(script, stdin = bytes)
        return target
    }

    private suspend fun copyHostFile(id: String, sourcePath: String, filename: String): String {
        checkSource(sourcePath)
        val script = """
            set -eu
            [ "${'$'}(id -u)" = 0 ]
            umask 077
            src=${RootDeviceSource.shellLiteral(sourcePath)}
            [ -f "${'$'}src" ] && [ ! -L "${'$'}src" ] || { echo '宿主源文件不存在或为符号链接'; exit 1; }
            sz=${'$'}(stat -c %s "${'$'}src")
            [ "${'$'}sz" -le $LIMIT ] || { echo '文件超过 16 MiB'; exit 1; }
            actual=${'$'}(sha256sum "${'$'}src")
            hash=${'$'}{actual%% *}
            dir=$ROOT/$id/${'$'}hash
            for d in /data/isolation $ROOT $ROOT/$id "${'$'}dir"; do
                [ ! -L "${'$'}d" ] || exit 1
                if [ ! -d "${'$'}d" ]; then mkdir "${'$'}d"; fi
                [ "${'$'}(stat -c %u "${'$'}d")" = 0 ] || exit 1
            done
            tgt="${'$'}dir/$filename"
            [ ! -L "${'$'}tgt" ] && [ ! -d "${'$'}tgt" ] || exit 1
            if [ ! -f "${'$'}tgt" ]; then
                tmp=${'$'}(mktemp "${'$'}dir/.write.XXXXXX")
                trap 'rm -f "${'$'}tmp"' EXIT
                cp "${'$'}src" "${'$'}tmp"
                mv -f "${'$'}tmp" "${'$'}tgt"
            fi
            echo "${'$'}tgt"
        """.trimIndent()
        require(AssemblyPlanIds.isValid(id))
        require(filename.matches(Regex("[A-Za-z0-9_][A-Za-z0-9_.-]*"))) { modelText(R.string.iv_filename) { "文件名仅支持英文、数字、点、下划线和连字符" } }
        return RootDeviceSource.command(script, maxOutput = 4096).trim()
    }

    private suspend fun store(id: String, path: String, text: String): String {
        val filename = path.substringAfterLast('/').ifBlank { "mountinfo" }
        return storeBytes(id, filename, text.toByteArray())
    }

    internal fun stripOverrideLines(servelistText: String): String =
        servelistText.lineSequence()
            .filterNot { it.startsWith("O ") }
            .joinToString("\n")
            .trimEnd('\n')

    suspend fun prepare(
        plan: AssemblyPlan,
        draft: String?,
        duplicate: Boolean,
        overrideDrafts: Map<String, String> = emptyMap(),
        overridesChanged: Boolean = false,
        nodeDrafts: Collection<NodeOverride> = emptyList(),
    ): AssemblyPlan =
        withContext(Dispatchers.IO) {
            val mounts = plan.mounts
            NodeTables.checkVirtualTargets(
                nodeDrafts.map { it.path } + mounts.instances.flatMap { it.nodeEdits } +
                    mounts.overrides.map { it.targetPath }, PlanScriptBuilder.effectiveLiveBinds(mounts), mounts.servelist,
            )
            val hasOverrideWork = overrideDrafts.isNotEmpty() || overridesChanged ||
                (duplicate && mounts.overrides.isNotEmpty())
            if (draft == null && !duplicate && !hasOverrideWork && nodeDrafts.isEmpty() &&
                mounts.instances.none { it.nodeRecipe != null }) return@withContext plan
            val mntinfo = if (draft == null && mounts.mntinfo.isBlank()) {
                mounts.mntinfo
            } else if (draft == null && !duplicate) {
                mounts.mntinfo
            } else {
                val text = draft ?: read(mounts.mntinfo)
                BaselineEditor.validateMountInfo(text)
                store(plan.id, mounts.mntinfo, text)
            }

            val finalOverrides = mounts.overrides.map { ov ->
                val inline = overrideDrafts[ov.targetPath]
                val fname = sanitizeFilename(ov.targetPath, "override")
                val stored = when {
                    inline != null -> storeBytes(plan.id, fname, inline.toByteArray())
                    ov.sourcePath.startsWith("$ROOT/${plan.id}/") -> ov.sourcePath
                    ov.sourcePath.isNotBlank() -> copyHostFile(plan.id, ov.sourcePath, fname)
                    else -> error(modelText(R.string.iv_override_missing, ov.targetPath) { "覆写规则 ${ov.targetPath} 缺少源文件或内容" })
                }
                FileOverride(ov.targetPath, stored)
            }

            suspend fun copy(path: String) = if (!duplicate || path.isBlank()) path else store(plan.id, path, read(path))
            val servelist = if (hasOverrideWork) {
                val baseServe = if (mounts.servelist.isNotBlank()) stripOverrideLines(read(mounts.servelist)) else ""
                val oLines = finalOverrides.map { ov ->
                    val inst = matchingInstance(mounts.instances, ov.targetPath)
                        ?: error(modelText(R.string.iv_mount_match, ov.targetPath) { "找不到与 ${ov.targetPath} 匹配的挂载实例" })
                    "O ${inst.scope}\t${ov.targetPath}\t${ov.sourcePath}"
                }
                val combined = buildString {
                    if (baseServe.isNotEmpty()) {
                        append(baseServe)
                        append('\n')
                    }
                    for (line in oLines) {
                        append(line)
                        append('\n')
                    }
                }
                if (combined.isBlank()) "" else storeBytes(plan.id, "serve_list.txt", combined.toByteArray())
            } else {
                copy(mounts.servelist)
            }
            plan.copy(
                mounts = mounts.copy(
                    mntinfo = mntinfo, servelist = servelist, overrides = finalOverrides,
                    instances = NodeTables.save(plan.id, mounts.instances, nodeDrafts, finalOverrides, overrideDrafts.keys),
                ),
                policy = plan.policy.copy(baselinePath = copy(plan.policy.baselinePath)),
            )
        }
}
