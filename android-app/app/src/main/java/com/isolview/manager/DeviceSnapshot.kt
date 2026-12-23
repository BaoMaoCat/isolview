// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import java.io.ByteArrayOutputStream
import java.io.IOException
import java.util.concurrent.TimeUnit
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.isActive
import kotlinx.coroutines.runInterruptible
import kotlinx.coroutines.withContext

internal sealed interface DeviceRead<out T> {
    data class Available<T>(val data: T) : DeviceRead<T>
    data class Unavailable(val reason: String) : DeviceRead<Nothing>
}

internal data class ViewTelemetry(
    val memTotalKb: Long = 0L,
    val memFreeKb: Long = 0L,
    val memAvailKb: Long = 0L,
    val anonKb: Long = 0L,
    val cpu0Khz: Long = 0L,
    val cpu4Khz: Long = 0L,
    val cpu8Khz: Long = 0L,
    val gpuKhz: Long = 0L,
    val storageTotalKb: Long = 0L,
    val storageAvailKb: Long = 0L,
    val utsRelease: String = "",
)

internal data class HostRuntimeFacts(
    val baseBackingFiles: Map<String, String> = emptyMap(),
    val deltaSelinuxContexts: Map<String, String> = emptyMap(),
    val viewMountPoints: Map<Long, Set<String>> = emptyMap(),
    val directViewMounts: Map<Long, Set<String>> = emptyMap(),
    val viewTelemetry: Map<Long, ViewTelemetry> = emptyMap(),
)

internal data class DeviceSnapshot(
    val status: DeviceRead<IsolationStatus>,
    val config: DeviceRead<IsolationConfig>,
    val packageUids: DeviceRead<Map<String, Long>> = DeviceRead.Available(emptyMap()),
    val hostFacts: HostRuntimeFacts = HostRuntimeFacts(),
    val namedViews: Map<String, NamedView>? = null,
    val holders: Map<String, Long> = emptyMap(),
    val mountedBaselines: Map<String, String> = emptyMap(),
    val viewBaseFiles: Map<Long, Map<String, String>> = emptyMap(),
)

internal data class StreamingCommandResult(
    val exitCode: Int,
    val timedOut: Boolean = false,
)

internal object RootDeviceSource {
    private val whitespace = Regex("[ \\t]+")

    suspend fun read(): DeviceSnapshot = withContext(Dispatchers.IO) {
        val raw = tryRead("Root") {
            command(
                script = SNAPSHOT_SCRIPT,
                exitMessages = mapOf(10 to modelText(R.string.iv_root_denied) { "未取得 Root 权限" }),
            )
        }
        when (raw) {
            is DeviceRead.Unavailable -> DeviceSnapshot(raw, raw, raw)
            is DeviceRead.Available -> if (extractSection(raw.data, "VIEWS") == null) {
                val missing = DeviceRead.Unavailable(modelText(R.string.iv_snapshot_incomplete) { "设备快照不完整，无法确认内核能力" })
                DeviceSnapshot(missing, missing, missing)
            } else parseCombinedSnapshot(raw.data)
        }
    }

    internal fun parseCombinedSnapshot(output: String): DeviceSnapshot {
        val statusSec = extractSection(output, "STATUS")
        val configSec = extractSection(output, "CONFIG")
        val pkgsSec = extractSection(output, "PKGS")
        val runtimeSec = extractSection(output, "RUNTIME")

        val statusRead = when {
            statusSec == null -> DeviceRead.Unavailable(modelText(R.string.iv_status_missing) { "status：未收到内核状态快照输出" })
            statusSec.exitCode != 0 -> {
                val detail = statusSec.body.trim().take(160)
                DeviceRead.Unavailable(
                    modelText(R.string.iv_status_read, statusSec.exitCode) { "status：无法读取 /proc/isolation/status（退出码 ${statusSec.exitCode}）" } +
                        if (detail.isEmpty()) "" else "：$detail",
                )
            }
            else -> runCatching {
                IsolationProtocol.parseStatus(stripTrailingSentinel(statusSec.body))
            }.fold(
                onSuccess = { DeviceRead.Available(it) },
                onFailure = { e -> DeviceRead.Unavailable(modelText(R.string.iv_status_protocol, e.message) { "status：协议不匹配（${e.message}）" }) },
            )
        }

        val configRead = when {
            configSec == null -> DeviceRead.Unavailable(modelText(R.string.iv_config_missing) { "config：未收到内核策略输出" })
            configSec.exitCode != 0 -> {
                val detail = configSec.body.trim().take(160)
                DeviceRead.Unavailable(
                    modelText(R.string.iv_config_read, configSec.exitCode) { "config：无法读取 /proc/isolation/config（退出码 ${configSec.exitCode}）" } +
                        if (detail.isEmpty()) "" else "：$detail",
                )
            }
            else -> runCatching {
                IsolationProtocol.parseConfig(stripTrailingSentinel(configSec.body))
            }.fold(
                onSuccess = { DeviceRead.Available(it) },
                onFailure = { e -> DeviceRead.Unavailable(modelText(R.string.iv_config_protocol, e.message) { "config：协议不匹配（${e.message}）" }) },
            )
        }

        val packagesRead = when {
            pkgsSec == null || pkgsSec.exitCode != 0 ->
                DeviceRead.Unavailable(modelText(R.string.iv_packages_read) { "packages.list：无法读取 /data/system/packages.list" })
            else -> DeviceRead.Available(parsePackagesList(pkgsSec.body))
        }

        val facts = if (runtimeSec != null && runtimeSec.exitCode == 0) {
            parseRuntimeFacts(runtimeSec.body)
        } else {
            HostRuntimeFacts()
        }

        val views = extractSection(output, "VIEWS")
        val definitions = when (views?.exitCode) {
            null, 2 -> null
            0 -> runCatching { IsolationProtocol.parseViews(views.body) }.getOrNull()
            else -> null
        }
        val unreadable = views != null && views.exitCode != 2 && definitions == null
        val holders = mutableMapOf<String, Long>()
        val baselines = mutableMapOf<String, String>()
        val baseFiles = mutableMapOf<Long, MutableMap<String, String>>()
        for (line in runtimeSec?.body.orEmpty().lineSequence()) {
            val f = line.split('\t')
            when (f[0]) {
                "HOLDER" -> {
                    if (f.size < 3 || !AssemblyPlanIds.isValid(f[1])) continue
                    holders[f[1]] = f[2].toLongOrNull() ?: continue
                    f.getOrNull(3)?.takeIf(String::isNotBlank)?.let { baselines[f[1]] = it }
                }
                "VBASE" -> if (f.size == 4) {
                    val ns = f[1].toLongOrNull() ?: continue
                    baseFiles.getOrPut(ns) { mutableMapOf() }[unescapeMountPath(f[2])] = f[3]
                }
            }
        }
        return DeviceSnapshot(
            status = if (unreadable) DeviceRead.Unavailable(modelText(R.string.iv_named_read) { "无法读取命名视图，已阻止装配操作" }) else statusRead,
            namedViews = definitions,
            holders = holders,
            mountedBaselines = baselines,
            viewBaseFiles = baseFiles,
            config = configRead,
            packageUids = packagesRead,
            hostFacts = facts,
        )
    }

    internal fun parsePackagesList(text: String): Map<String, Long> {
        val map = LinkedHashMap<String, Long>()
        for (line in text.lineSequence()) {
            val trimmed = line.trim()
            if (trimmed.isEmpty()) continue
            val cols = trimmed.split(whitespace)
            if (cols.size >= 2) {
                val pkg = cols[0]
                val uid = cols[1].toLongOrNull()
                if (pkg.isNotEmpty() && uid != null && uid >= 0L) {
                    map[pkg] = uid
                }
            }
        }
        return map
    }

    internal fun parseRuntimeFacts(text: String): HostRuntimeFacts {
        val baseFiles = LinkedHashMap<String, String>()
        val deltaContexts = LinkedHashMap<String, String>()
        val viewMounts = LinkedHashMap<Long, MutableSet<String>>()
        val isolviewIds = mutableMapOf<Long, MutableSet<String>>()
        val telemetry = LinkedHashMap<Long, ViewTelemetry>()
        data class Mount(val id: String, val parent: String, val path: String)
        val children = mutableMapOf<Long, MutableList<Mount>>()
        val named = mutableSetOf<Long>()
        for (line in text.lineSequence()) {
            val trimmed = line.trim()
            if (trimmed.isEmpty()) continue
            val cols = trimmed.split('\t')
            when (cols.firstOrNull()) {
                "BASE" -> if (cols.size >= 3 && cols[1].isNotEmpty() && cols[2].isNotEmpty()) {
                    baseFiles[normalizePosixPath(unescapeMountPath(cols[1]))] = normalizePosixPath(cols[2])
                }
                "DCTX" -> if (cols.size >= 3 && cols[1].isNotEmpty() && cols[2].isNotEmpty() && cols[2] != "?") {
                    deltaContexts[normalizePosixPath(cols[1])] = cols[2].trim()
                }
                "HOLDER" -> cols.getOrNull(2)?.toLongOrNull()?.let { named.add(it) }
                "VMNT" -> if (cols.size >= 3) {
                    val inum = cols[1].toLongOrNull()
                    val mp = unescapeMountPath(cols[2])
                    if (inum != null && mp.startsWith("/")) {
                        val path = normalizePosixPath(mp)
                        viewMounts.getOrPut(inum) { LinkedHashSet() } += path
                        when (cols.getOrNull(5)) {
                            "1" -> isolviewIds.getOrPut(inum) { mutableSetOf() } += cols[3]
                            "0" -> children.getOrPut(inum) { mutableListOf() } += Mount(cols[3], cols[4], path)
                        }
                    }
                }
                "VTELEM" -> if (cols.size >= 12) {
                    val inum = cols[1].toLongOrNull() ?: continue
                    telemetry[inum] = ViewTelemetry(
                        memTotalKb = cols[2].toLongOrNull() ?: 0L,
                        memFreeKb = cols[3].toLongOrNull() ?: 0L,
                        memAvailKb = cols[4].toLongOrNull() ?: 0L,
                        anonKb = cols[5].toLongOrNull() ?: 0L,
                        cpu0Khz = cols[6].toLongOrNull() ?: 0L,
                        cpu4Khz = cols[7].toLongOrNull() ?: 0L,
                        cpu8Khz = cols[8].toLongOrNull() ?: 0L,
                        gpuKhz = cols[9].toLongOrNull() ?: 0L,
                        storageTotalKb = cols[10].toLongOrNull() ?: 0L,
                        storageAvailKb = cols[11].toLongOrNull() ?: 0L,
                        utsRelease = cols.getOrNull(12).orEmpty().trim(),
                    )
                }
            }
        }
        // The holder retains the underlying host root, including any older
        // mounts below /data. Traverse only edges descending from isolview.
        for (ns in named) {
            val roots = isolviewIds[ns] ?: continue
            val byParent = children[ns].orEmpty().groupBy { it.parent }
            val queue = ArrayDeque(roots)
            val seen = roots.toMutableSet()
            val paths = linkedSetOf<String>()
            while (queue.isNotEmpty()) {
                for (child in byParent[queue.removeFirst()].orEmpty()) {
                    if (seen.add(child.id)) {
                        paths += child.path
                        queue.addLast(child.id)
                    }
                }
            }
            viewMounts[ns] = paths
        }
        return HostRuntimeFacts(
            baseBackingFiles = baseFiles,
            deltaSelinuxContexts = deltaContexts,
            viewMountPoints = viewMounts,
            // Holder mountinfo also contains the old host tree and recursive submounts.
            // Resolve parents after parsing so mountinfo ordering does not matter.
            directViewMounts = isolviewIds.mapValues { (inum, ids) ->
                children[inum].orEmpty().filter { it.parent in ids }.mapTo(linkedSetOf()) { it.path }
            },
            viewTelemetry = telemetry,
        )
    }

    private fun unescapeMountPath(raw: String): String =
        raw.replace("\\040", " ").replace("\\011", "\t").replace("\\134", "\\")

    private data class SectionExtract(val exitCode: Int, val body: String)

    private fun extractSection(text: String, tag: String): SectionExtract? {
        val startMarker = "@@SEC:$tag@@\n"
        val startIdx = text.indexOf(startMarker)
        if (startIdx < 0) {
            val crlfMarker = "@@SEC:$tag@@\r\n"
            val crlfIdx = text.indexOf(crlfMarker)
            if (crlfIdx < 0) return null
            return extractSectionAfter(text, crlfIdx + crlfMarker.length, tag)
        }
        return extractSectionAfter(text, startIdx + startMarker.length, tag)
    }

    private fun extractSectionAfter(text: String, bodyStart: Int, tag: String): SectionExtract? {
        val endRegex = Regex("(?m)^@@END:$tag:(-?\\d+)@@\\r?$")
        val match = endRegex.find(text, bodyStart) ?: return null
        var bodyEnd = match.range.first
        if (bodyEnd > bodyStart && text[bodyEnd - 1] == '\n') {
            bodyEnd--
            if (bodyEnd > bodyStart && text[bodyEnd - 1] == '\r') bodyEnd--
        }
        val code = match.groupValues[1].toIntOrNull() ?: 1
        return SectionExtract(code, text.substring(bodyStart, bodyEnd))
    }

    private fun stripTrailingSentinel(body: String): String =
        if (body.endsWith(".")) body.dropLast(1) else body

    suspend fun namespaceFor(pid: Int): DeviceRead<Long> = withContext(Dispatchers.IO) {
        require(pid > 0)
        tryRead(modelText(R.string.iv_pid_query, pid) { "查询 PID $pid" }) {
            val link = command("readlink /proc/$pid/ns/mnt").trim()
            check(link.startsWith("mnt:[") && link.endsWith("]")) { modelText(R.string.iv_namespace_unknown) { "无法识别挂载命名空间" } }
            checkNotNull(link.substring(5, link.length - 1).toLongOrNull()?.takeIf { it > 0 }) {
                modelText(R.string.iv_namespace_id) { "无法识别命名空间编号" }
            }
        }
    }

    suspend fun setViewTarget(uid: Long, inode: Long, enabled: Boolean, expected: String): DeviceRead<Unit> =
        withContext(Dispatchers.IO) {
            tryRead(if (enabled) modelText(R.string.iv_add_app) { "添加应用" } else modelText(R.string.iv_remove_app) { "移除应用" }) {
                val status = IsolationProtocol.parseStatus(command("cat /proc/isolation/status"))
                check(status.views.any { it.namespaceInode == inode }) { modelText(R.string.iv_view_missing) { "所选视图已不存在" } }
                val updated = IsolationProtocol.setViewTarget(expected, uid, inode, enabled)
                command(
                    "current=\$(cat /proc/isolation/config && printf .) || exit 2; " +
                        "[ \"\$current\" = ${shellLiteral(expected + ".")} ] || exit 3; " +
                        "printf '%s' ${shellLiteral(updated)} > /proc/isolation/config",
                    mapOf(2 to modelText(R.string.iv_policy_read) { "无法复读策略" }, 3 to modelText(R.string.iv_policy_changed) { "策略已变化，未覆盖现有配置" }),
                )
                Unit
            }
        }

    internal fun shellLiteral(text: String): String = "'" + text.replace("'", "'\"'\"'") + "'"

    suspend fun unregister(pid: Int, inode: Long): DeviceRead<Unit> = withContext(Dispatchers.IO) {
        require(pid > 0 && inode > 0)
        tryRead(modelText(R.string.iv_unregister) { "取消注册" }) {
            command(
                "[ \"\$(readlink /proc/$pid/ns/mnt)\" = 'mnt:[$inode]' ] || " +
                    "{ echo 'PID namespace changed or unavailable' >&2; exit 2; }; " +
                    "printf '%s\\n' '-$pid' > /proc/isolation/ns",
            )
            Unit
        }
    }

    suspend fun streamCommand(
        script: String,
        timeoutSeconds: Long = 120L,
        onLine: (String) -> Unit,
    ): StreamingCommandResult = withContext(Dispatchers.IO) {
        val process = try {
            ProcessBuilder("su", "-c", script).redirectErrorStream(true).start()
        } catch (_: IOException) {
            throw IOException(modelText(R.string.iv_su_denied) { "无法启动 su，请检查 Root 管理器授权" })
        }
        try {
            process.outputStream.close()
            val readerJob = async(Dispatchers.IO) {
                process.inputStream.bufferedReader(Charsets.UTF_8).useLines { lines ->
                    var totalChars = 0
                    for (line in lines) {
                        if (!isActive) break
                        totalChars += line.length
                        if (totalChars <= 1024 * 1024) {
                            onLine(line)
                        }
                    }
                }
            }
            val finished = runInterruptible(Dispatchers.IO) {
                process.waitFor(timeoutSeconds, TimeUnit.SECONDS)
            }
            if (!finished) {
                process.destroyForcibly()
                runCatching { readerJob.await() }
                return@withContext StreamingCommandResult(exitCode = -1, timedOut = true)
            }
            readerJob.await()
            StreamingCommandResult(exitCode = process.exitValue(), timedOut = false)
        } finally {
            process.destroyForcibly()
        }
    }

    private suspend fun <T> tryRead(source: String, block: suspend () -> T): DeviceRead<T> = try {
        DeviceRead.Available(block())
    } catch (e: CancellationException) {
        throw e
    } catch (e: IOException) {
        DeviceRead.Unavailable("$source：${e.message}")
    } catch (e: IllegalStateException) {
        DeviceRead.Unavailable("$source：${e.message}")
    } catch (e: IllegalArgumentException) {
        DeviceRead.Unavailable(modelText(R.string.iv_protocol_mismatch, source, e.message) { "$source：协议不匹配（${e.message}）" })
    } catch (_: SecurityException) {
        DeviceRead.Unavailable(modelText(R.string.iv_read_denied, source) { "$source：系统拒绝执行读取命令" })
    }

    internal suspend fun command(
        script: String,
        exitMessages: Map<Int, String> = emptyMap(),
        stdin: ByteArray? = null,
        maxOutput: Int = 2 * 1024 * 1024,
    ): String = coroutineScope {
        val process = try {
            ProcessBuilder("su", "-c", script).redirectErrorStream(true).start()
        } catch (_: IOException) {
            throw IOException(modelText(R.string.iv_su_failed) { "无法启动 su，请检查 Root 管理器" })
        }
        try {
            val writer = async(Dispatchers.IO) {
                process.outputStream.use { stream -> if (stdin != null) stream.write(stdin) }
            }
            val output = async(Dispatchers.IO) {
                process.inputStream.use { input ->
                    val result = ByteArrayOutputStream()
                    val buffer = ByteArray(4096)
                    while (true) {
                        val count = input.read(buffer)
                        if (count < 0) break
                        if (result.size() + count > maxOutput) throw IOException(modelText(R.string.iv_output_limit) { "设备输出超过读取上限" })
                        result.write(buffer, 0, count)
                    }
                    result.toString(Charsets.UTF_8.name())
                }
            }
            val finished = runInterruptible(Dispatchers.IO) { process.waitFor(20, TimeUnit.SECONDS) }
            if (!finished) throw IOException(modelText(R.string.iv_read_timeout) { "读取超时，请检查 Root 授权后重试" })
            val text = output.await()
            if (process.exitValue() != 0) {
                exitMessages[process.exitValue()]?.let { throw IOException(it) }
                val detail = text.trim().take(180)
                throw IOException(modelText(R.string.iv_read_failed, process.exitValue(), if (detail.isEmpty()) "" else "：$detail") { "读取失败（退出码 ${process.exitValue()}）${if (detail.isEmpty()) "" else "：$detail"}" })
            }
            writer.await()
            text
        } finally {
            process.destroyForcibly()
        }
    }

    private val SNAPSHOT_SCRIPT = listOf(
        "[ \"\$(id -u)\" = \"0\" ] || exit 10",
        "printf '@@SEC:STATUS@@\\n'",
        "if [ -r /proc/isolation/status ] && cat /proc/isolation/status; then",
        "  printf '.\\n@@END:STATUS:0@@\\n'",
        "else",
        "  rc=\$?",
        "  [ \"\$rc\" -ne 0 ] || rc=1",
        "  printf 'cannot read /proc/isolation/status\\n@@END:STATUS:%s@@\\n' \"\$rc\"",
        "fi",
        "printf '@@SEC:CONFIG@@\\n'",
        "if [ -r /proc/isolation/config ] && cat /proc/isolation/config; then",
        "  printf '.\\n@@END:CONFIG:0@@\\n'",
        "else",
        "  rc=\$?",
        "  [ \"\$rc\" -ne 0 ] || rc=1",
        "  printf 'cannot read /proc/isolation/config\\n@@END:CONFIG:%s@@\\n' \"\$rc\"",
        "fi",
        "printf '@@SEC:PKGS@@\\n'",
        "if [ -r /data/system/packages.list ]; then",
        "  awk '{print \$1, \$2}' /data/system/packages.list 2>/dev/null",
        "  printf '@@END:PKGS:0@@\\n'",
        "else",
        "  printf '@@END:PKGS:1@@\\n'",
        "fi",
        "printf '@@SEC:VIEWS@@\\n'",
        "if [ ! -e /proc/isolation/views ]; then",
        "  printf '@@END:VIEWS:2@@\\n'",
        "elif cat /proc/isolation/views; then",
        "  printf '@@END:VIEWS:0@@\\n'",
        "else",
        "  printf '@@END:VIEWS:1@@\\n'",
        "fi",
        "printf '@@SEC:RUNTIME@@\\n'",
        "if [ -r /proc/isolation/status ]; then",
        // 1. Delta SELinux contexts from active I rows
        "  for _d in \$(awk -F'\\t' '/^I / { if (NF >= 3 && \$3 != \"\") print \$3 }' /proc/isolation/status 2>/dev/null | sort -u); do",
        "    if [ -d \"\$_d\" ]; then",
        "      _ctx=\$(stat -c %C \"\$_d\" 2>/dev/null || ls -Zd \"\$_d\" 2>/dev/null | awk '{print \$1}')",
        "      [ -n \"\$_ctx\" ] && printf 'DCTX\\t%s\\t%s\\n' \"\$_d\" \"\$_ctx\"",
        "    fi",
        "  done",
        // 2. View VFS mountpoints + loop erofs backing file from live holder/app pid in view mnt ns
        "  _hpid=''",
        "  [ -r /data/local/tmp/.isolview_holder.pid ] && _hpid=\$(awk '{print \$1; exit}' /data/local/tmp/.isolview_holder.pid 2>/dev/null)",
        "  _ns_index=''",
        "  for _vinum in \$(awk '\$1 == \"V\" { print \$2 }' /proc/isolation/status 2>/dev/null); do",
        "    _vpid=''",
        "    for _file in /data/isolation/holders/*.pid; do",
        "      [ -f \"\$_file\" ] && [ ! -L \"\$_file\" ] || continue",
        "      read -r _pid _nsid _start < \"\$_file\" || continue",
        "      [ \"\$_nsid\" = \"\$_vinum\" ] || continue",
        "      case \"\$_pid\" in ''|*[!0-9]*) continue ;; esac",
        "      [ \"\$(readlink \"/proc/\$_pid/ns/mnt\" 2>/dev/null)\" = \"mnt:[\$_vinum]\" ] || continue",
        "      [ -n \"\$_start\" ] && [ \"\$(awk '{print \$22}' \"/proc/\$_pid/stat\" 2>/dev/null)\" = \"\$_start\" ] || continue",
        "      _id=\${_file##*/}; _vpid=\$_pid",
        "      printf 'HOLDER\\t%s\\t%s\\t%s\\n' \"\${_id%.pid}\" \"\$_vinum\" \"\$(sed -n '5p' \"\$_file\")\"",
        "      break",
        "    done",
        "    if [ -n \"\$_vpid\" ]; then :",
        "    elif [ -n \"\$_hpid\" ] && [ \"\$(readlink \"/proc/\$_hpid/ns/mnt\" 2>/dev/null)\" = \"mnt:[\$_vinum]\" ]; then",
        "      _vpid=\"\$_hpid\"",
        "    else",
        "      if [ -z \"\$_ns_index\" ]; then",
        "        _ns_index=\$(stat -Lc '%i %n' /proc/[0-9]*/ns/mnt 2>/dev/null)",
        "      fi",
        "      _vpid=\$(printf '%s\\n' \"\$_ns_index\" | awk -v ns=\"\$_vinum\" '\$1==ns {split(\$2,p,\"/\"); print p[3];exit}')",
        "      if [ -n \"\$_vpid\" ] && [ \"\$(readlink \"/proc/\$_vpid/ns/mnt\" 2>/dev/null)\" != \"mnt:[\$_vinum]\" ]; then",
        "        _vpid=''",
        "      fi",
        "    fi",
        "    if [ -n \"\$_vpid\" ] && [ -r \"/proc/\$_vpid/mountinfo\" ]; then",
        "      awk -v inum=\"\$_vinum\" '{ printf \"VMNT\\t%s\\t%s\\t%s\\t%s\\t%d\\n\", inum, \$5, \$1, \$2, (\$0 ~ / - isolview /) }' \"/proc/\$_vpid/mountinfo\" 2>/dev/null",
        "      awk '{ mp=\$5; for (i=1; i<=NF; i++) if (\$i==\"-\") { fst=\$(i+1); src=\$(i+2); break } if (fst==\"erofs\") print mp, src }' \"/proc/\$_vpid/mountinfo\" 2>/dev/null | while read -r _mp _src; do",
        "        _bn=\${_src##*/}",
        "        if [ -r \"/sys/block/\$_bn/loop/backing_file\" ]; then",
        "          _bf=\$(cat \"/sys/block/\$_bn/loop/backing_file\" 2>/dev/null)",
        "          [ -n \"\$_bf\" ] && printf 'VBASE\\t%s\\t%s\\t%s\\n' \"\$_vinum\" \"\$_mp\" \"\$_bf\"",
        "        fi",
        "      done",
        "      _vt=\$(nsenter -t \"\$_vpid\" -m -- sh -c '",
        "        set -- \$(awk \"/^MemTotal:/{t=\\\$2} /^MemFree:/{f=\\\$2} /^MemAvailable:/{a=\\\$2} /^AnonPages:/{n=\\\$2} END{print t+0, f+0, a+0, n+0}\" /proc/meminfo 2>/dev/null)",
        "        mt=\${1:-0}; mf=\${2:-0}; ma=\${3:-0}; an=\${4:-0}",
        "        c0=\$(cat /sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq 2>/dev/null || echo 0)",
        "        c4=\$(cat /sys/devices/system/cpu/cpufreq/policy4/scaling_cur_freq 2>/dev/null || echo 0)",
        "        c8=\$(cat /sys/devices/system/cpu/cpufreq/policy8/scaling_cur_freq 2>/dev/null || echo 0)",
        "        gp=\$(cat /sys/devices/platform/1f000000.mali/cur_freq 2>/dev/null || echo 0)",
        "        set -- \$(df -kP /data 2>/dev/null | awk \"NR==2{print \\\$2+0, \\\$4+0}\")",
        "        st=\${1:-0}; sa=\${2:-0}",
        "        ut=\$(uname -r 2>/dev/null || true)",
        "        [ \"\$mt\" -gt 0 ] && printf \"%s\\t%s\\t%s\\t%s\\t%s\\t%s\\t%s\\t%s\\t%s\\t%s\\t%s\" \"\$mt\" \"\$mf\" \"\$ma\" \"\$an\" \"\$c0\" \"\$c4\" \"\$c8\" \"\$gp\" \"\$st\" \"\$sa\" \"\$ut\"",
        "      ' 2>/dev/null || true)",
        "      [ -n \"\$_vt\" ] && printf 'VTELEM\\t%s\\t%s\\n' \"\$_vinum\" \"\$_vt\"",
        "    fi",
        "  done",
        // Also check host /proc/self/mountinfo for erofs loop mounts if mounted on host
        "  awk '{ mp=\$5; for (i=1; i<=NF; i++) if (\$i==\"-\") { fst=\$(i+1); src=\$(i+2); break } if (fst==\"erofs\") print mp, src }' /proc/self/mountinfo 2>/dev/null | while read -r _mp _src; do",
        "    _bn=\${_src##*/}",
        "    if [ -r \"/sys/block/\$_bn/loop/backing_file\" ]; then",
        "      _bf=\$(cat \"/sys/block/\$_bn/loop/backing_file\" 2>/dev/null)",
        "      [ -n \"\$_bf\" ] && printf 'BASE\\t%s\\t%s\\n' \"\$_mp\" \"\$_bf\"",
        "    fi",
        "  done",
        "fi",
        "printf '@@END:RUNTIME:0@@\\n'",
    ).joinToString("\n")
}
