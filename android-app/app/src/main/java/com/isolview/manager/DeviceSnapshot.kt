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

internal data class HostRuntimeFacts(
    val baseBackingFiles: Map<String, String> = emptyMap(),
    val deltaSelinuxContexts: Map<String, String> = emptyMap(),
    val viewMountPoints: Map<Long, Set<String>> = emptyMap(),
    val directViewMounts: Map<Long, Set<String>> = emptyMap(),
)

internal data class DeviceSnapshot(
    val status: DeviceRead<IsolationStatus>,
    val config: DeviceRead<IsolationConfig>,
    val packageUids: DeviceRead<Map<String, Long>> = DeviceRead.Available(emptyMap()),
    val hostFacts: HostRuntimeFacts = HostRuntimeFacts(),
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
                exitMessages = mapOf(10 to "未取得 Root 权限"),
            )
        }
        when (raw) {
            is DeviceRead.Unavailable -> DeviceSnapshot(raw, raw, raw)
            is DeviceRead.Available -> parseCombinedSnapshot(raw.data)
        }
    }

    internal fun parseCombinedSnapshot(output: String): DeviceSnapshot {
        val statusSec = extractSection(output, "STATUS")
        val configSec = extractSection(output, "CONFIG")
        val pkgsSec = extractSection(output, "PKGS")
        val runtimeSec = extractSection(output, "RUNTIME")

        val statusRead = when {
            statusSec == null -> DeviceRead.Unavailable("status：未收到内核状态快照输出")
            statusSec.exitCode != 0 -> {
                val detail = statusSec.body.trim().take(160)
                DeviceRead.Unavailable(
                    "status：无法读取 /proc/isolation/status（退出码 ${statusSec.exitCode}）" +
                        if (detail.isEmpty()) "" else "：$detail",
                )
            }
            else -> runCatching {
                IsolationProtocol.parseStatus(stripTrailingSentinel(statusSec.body))
            }.fold(
                onSuccess = { DeviceRead.Available(it) },
                onFailure = { e -> DeviceRead.Unavailable("status：协议不匹配（${e.message}）") },
            )
        }

        val configRead = when {
            configSec == null -> DeviceRead.Unavailable("config：未收到内核策略输出")
            configSec.exitCode != 0 -> {
                val detail = configSec.body.trim().take(160)
                DeviceRead.Unavailable(
                    "config：无法读取 /proc/isolation/config（退出码 ${configSec.exitCode}）" +
                        if (detail.isEmpty()) "" else "：$detail",
                )
            }
            else -> runCatching {
                IsolationProtocol.parseConfig(stripTrailingSentinel(configSec.body))
            }.fold(
                onSuccess = { DeviceRead.Available(it) },
                onFailure = { e -> DeviceRead.Unavailable("config：协议不匹配（${e.message}）") },
            )
        }

        val packagesRead = when {
            pkgsSec == null || pkgsSec.exitCode != 0 ->
                DeviceRead.Unavailable("packages.list：无法读取 /data/system/packages.list")
            else -> DeviceRead.Available(parsePackagesList(pkgsSec.body))
        }

        val facts = if (runtimeSec != null && runtimeSec.exitCode == 0) {
            parseRuntimeFacts(runtimeSec.body)
        } else {
            HostRuntimeFacts()
        }

        return DeviceSnapshot(
            status = statusRead,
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
        val children = mutableMapOf<Long, MutableList<Pair<String, String>>>()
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
                "VMNT" -> if (cols.size >= 3) {
                    val inum = cols[1].toLongOrNull()
                    val mp = unescapeMountPath(cols[2])
                    if (inum != null && mp.startsWith("/")) {
                        val path = normalizePosixPath(mp)
                        viewMounts.getOrPut(inum) { LinkedHashSet() } += path
                        when (cols.getOrNull(5)) {
                            "1" -> isolviewIds.getOrPut(inum) { mutableSetOf() } += cols[3]
                            "0" -> children.getOrPut(inum) { mutableListOf() } += cols[4] to path
                        }
                    }
                }
            }
        }
        return HostRuntimeFacts(
            baseBackingFiles = baseFiles,
            deltaSelinuxContexts = deltaContexts,
            viewMountPoints = viewMounts,
            // Holder mountinfo also contains the old host tree and recursive submounts.
            // Resolve parents after parsing so mountinfo ordering does not matter.
            directViewMounts = isolviewIds.mapValues { (inum, ids) ->
                children[inum].orEmpty().filter { it.first in ids }.mapTo(linkedSetOf()) { it.second }
            },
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
        tryRead("查询 PID $pid") {
            val link = command("readlink /proc/$pid/ns/mnt").trim()
            check(link.startsWith("mnt:[") && link.endsWith("]")) { "无法识别挂载命名空间" }
            checkNotNull(link.substring(5, link.length - 1).toLongOrNull()?.takeIf { it > 0 }) {
                "无法识别命名空间编号"
            }
        }
    }

    suspend fun setViewTarget(uid: Long, inode: Long, enabled: Boolean, expected: String): DeviceRead<Unit> =
        withContext(Dispatchers.IO) {
            tryRead(if (enabled) "添加应用" else "移除应用") {
                val status = IsolationProtocol.parseStatus(command("cat /proc/isolation/status"))
                check(status.views.any { it.namespaceInode == inode }) { "所选视图已不存在" }
                val updated = IsolationProtocol.setViewTarget(expected, uid, inode, enabled)
                command(
                    "current=\$(cat /proc/isolation/config && printf .) || exit 2; " +
                        "[ \"\$current\" = ${shellLiteral(expected + ".")} ] || exit 3; " +
                        "printf '%s' ${shellLiteral(updated)} > /proc/isolation/config",
                    mapOf(2 to "无法复读策略", 3 to "策略已变化，未覆盖现有配置"),
                )
                Unit
            }
        }

    internal fun shellLiteral(text: String): String = "'" + text.replace("'", "'\"'\"'") + "'"

    suspend fun unregister(pid: Int, inode: Long): DeviceRead<Unit> = withContext(Dispatchers.IO) {
        require(pid > 0 && inode > 0)
        tryRead("取消注册") {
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
    ): StreamingCommandResult = coroutineScope {
        val process = try {
            ProcessBuilder("su", "-c", script).redirectErrorStream(true).start()
        } catch (_: IOException) {
            throw IOException("无法启动 su，请检查 Root 管理器授权")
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
                return@coroutineScope StreamingCommandResult(exitCode = -1, timedOut = true)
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
        DeviceRead.Unavailable("$source：协议不匹配（${e.message}）")
    } catch (_: SecurityException) {
        DeviceRead.Unavailable("$source：系统拒绝执行读取命令")
    }

    private suspend fun command(script: String, exitMessages: Map<Int, String> = emptyMap()): String = coroutineScope {
        val process = try {
            ProcessBuilder("su", "-c", script).redirectErrorStream(true).start()
        } catch (_: IOException) {
            throw IOException("无法启动 su，请检查 Root 管理器")
        }
        try {
            process.outputStream.close()
            val output = async(Dispatchers.IO) {
                process.inputStream.use { input ->
                    val result = ByteArrayOutputStream()
                    val buffer = ByteArray(4096)
                    while (true) {
                        val count = input.read(buffer)
                        if (count < 0) break
                        if (result.size() + count > 2 * 1024 * 1024) throw IOException("设备输出超过 2 MiB")
                        result.write(buffer, 0, count)
                    }
                    result.toString(Charsets.UTF_8.name())
                }
            }
            val finished = runInterruptible(Dispatchers.IO) { process.waitFor(20, TimeUnit.SECONDS) }
            if (!finished) throw IOException("读取超时，请检查 Root 授权后重试")
            val text = output.await()
            if (process.exitValue() != 0) {
                exitMessages[process.exitValue()]?.let { throw IOException(it) }
                val detail = text.trim().take(180)
                throw IOException("读取失败（退出码 ${process.exitValue()}）${if (detail.isEmpty()) "" else "：$detail"}")
            }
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
        "  for _vinum in \$(awk '\$1 == \"V\" { print \$2 }' /proc/isolation/status 2>/dev/null); do",
        "    _vpid=''",
        "    if [ -n \"\$_hpid\" ] && [ \"\$(readlink \"/proc/\$_hpid/ns/mnt\" 2>/dev/null)\" = \"mnt:[\$_vinum]\" ]; then",
        "      _vpid=\"\$_hpid\"",
        "    else",
        "      for _ns in /proc/[0-9]*/ns/mnt; do",
        "        if [ \"\$(readlink \"\$_ns\" 2>/dev/null)\" = \"mnt:[\$_vinum]\" ]; then",
        "          _t=\${_ns#/proc/}; _vpid=\${_t%/ns/mnt}; break",
        "        fi",
        "      done",
        "    fi",
        "    if [ -n \"\$_vpid\" ] && [ -r \"/proc/\$_vpid/mountinfo\" ]; then",
        "      awk -v inum=\"\$_vinum\" '{ printf \"VMNT\\t%s\\t%s\\t%s\\t%s\\t%d\\n\", inum, \$5, \$1, \$2, (\$0 ~ / - isolview /) }' \"/proc/\$_vpid/mountinfo\" 2>/dev/null",
        "      awk '{ mp=\$5; for (i=1; i<=NF; i++) if (\$i==\"-\") { fst=\$(i+1); src=\$(i+2); break } if (fst==\"erofs\") print mp, src }' \"/proc/\$_vpid/mountinfo\" 2>/dev/null | while read -r _mp _src; do",
        "        _bn=\${_src##*/}",
        "        if [ -r \"/sys/block/\$_bn/loop/backing_file\" ]; then",
        "          _bf=\$(cat \"/sys/block/\$_bn/loop/backing_file\" 2>/dev/null)",
        "          [ -n \"\$_bf\" ] && printf 'BASE\\t%s\\t%s\\n' \"\$_mp\" \"\$_bf\"",
        "        fi",
        "      done",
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
