// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

internal val nodeLabels get() = linkedMapOf(
    4 to "UID", 5 to "GID", 23 to modelText(R.string.iv_selinux_label) { "SELinux 标签（可选）" }, 7 to "inode",
    11 to modelText(R.string.iv_atime) { "访问时间（秒）" }, 12 to modelText(R.string.iv_atime_ns) { "访问纳秒" }, 13 to modelText(R.string.iv_mtime) { "修改时间（秒）" }, 14 to modelText(R.string.iv_mtime_ns) { "修改纳秒" },
    15 to modelText(R.string.iv_ctime) { "状态变更时间（秒）" }, 16 to modelText(R.string.iv_ctime_ns) { "变更纳秒" }, 17 to modelText(R.string.iv_btime) { "创建时间（秒）" }, 18 to modelText(R.string.iv_btime_ns) { "创建纳秒" },
    19 to "statx mask", 20 to modelText(R.string.iv_attributes) { "属性" }, 21 to modelText(R.string.iv_attribute_mask) { "属性掩码" },
)

// Indices include the leading E token of the v3 row.
internal data class NodeOverride(
    val instance: PlanInstance, val path: String, val original: String?,
    val fields: List<String>, val reference: String, val blockSize: Long,
    val linked: Boolean = false,
) {
    val created get() = original == null
    val permissions get() = (fields[3].toInt() and 4095).toString(8).padStart(4, '0')

    fun sized(bytes: Long): NodeOverride {
        require(bytes in 0..16777216L) { modelText(R.string.iv_override_size) { "覆写文件超过 16 MiB" } }
        // procfs stat size and allocated blocks are independent of the bytes served.
        if (instance.scope == "/proc") return this
        return copy(fields = fields.toMutableList().apply {
            this[8] = bytes.toString()
            this[9] = if (instance.scope == "/sys") "0" else (((bytes + blockSize - 1) / blockSize) * (blockSize / 512)).toString()
        })
    }

    fun edited(mode: String, values: Map<Int, String>): NodeOverride {
        require(mode.matches(Regex("[0-7]{3,4}"))) { modelText(R.string.iv_mode) { "权限需为 3 或 4 位八进制数" } }
        val row = fields.toMutableList()
        row[3] = (32768 + mode.toInt(8)).toString()
        for ((i, v) in values) {
            val valid = when (i) {
                4, 5, 19 -> v.toUIntOrNull() != null
                7 -> v.toLongOrNull() in 1L..4294967295L || v == fields[7]
                11, 13, 15, 17 -> v.toLongOrNull() != null
                12, 14, 16, 18 -> v.toIntOrNull() in 0..999999999
                20, 21 -> v.toULongOrNull() != null
                23 -> v.isEmpty() || v.matches(Regex("u:object_r:[A-Za-z0-9_]+:s[0-9]+[A-Za-z0-9_:,.-]*"))
                else -> false
            }
            require(valid && !v.startsWith('+')) { modelText(R.string.iv_node_field, nodeLabels[i]) { "请检查${nodeLabels[i]} 的格式或取值范围" } }
            row[i] = v
        }
        return copy(fields = row)
    }
}

// Only replay attributes explicitly changed on existing files. Content IDs and
// other snapshot-owned fields always come from the latest source table.
internal data class NodeRule(val path: String, val values: Map<Int, String>) {
    fun applyTo(base: NodeOverride): NodeOverride {
        require(path == base.path)
        val keys = nodeLabels.keys + 3
        require(keys.containsAll(values.keys) && (!base.created || values.keys == keys)) { modelText(R.string.iv_node_rule, path) { "节点规则不完整：$path" } }
        return base.edited(values[3] ?: base.permissions, values - 3)
    }

    companion object {
        fun capture(edit: NodeOverride, previous: NodeRule?, added: Boolean): NodeRule {
            val old = edit.original?.trimEnd()?.split(Regex("[ \t]+"))
            val values = previous?.values.orEmpty().toMutableMap()
            for (i in nodeLabels.keys + 3) {
                if (added || old == null || old.getOrNull(i).orEmpty() != edit.fields[i]) {
                    values[i] = if (i == 3) edit.permissions else edit.fields[i]
                }
            }
            return NodeRule(edit.path, values)
        }
    }
}

internal data class NodeRecipe(
    val source: String,
    val sourceHash: String = "",
    val copyHash: String = "",
    val rulesHash: String = "",
    val rules: List<NodeRule> = emptyList(),
) {
    fun digest(inst: PlanInstance, files: List<FileOverride>): String {
        val md = java.security.MessageDigest.getInstance("SHA-256")
        fun field(value: String) {
            val bytes = value.toByteArray()
            md.update("${bytes.size}:".toByteArray())
            md.update(bytes)
        }
        field(source)
        field(inst.scope)
        for (rule in rules.sortedBy { it.path }) {
            field(rule.path)
            if (rule.path in inst.addedNodes) {
                field("add")
                field(files.singleOrNull { it.targetPath == rule.path }?.sourcePath ?: error(modelText(R.string.iv_linked_file, rule.path) { "缺少关联文件：${rule.path}" }))
            } else field("edit")
            field(rule.values.size.toString())
            for ((key, value) in rule.values.toSortedMap()) {
                field(key.toString())
                field(value)
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    fun matches(original: String, copy: String?, digest: String) =
        original == sourceHash && copy != null && copy == copyHash && digest == rulesHash
}

internal object NodeTables {
    private fun quote(value: String) = RootDeviceSource.shellLiteral(value)
    private fun escape(path: String) = BaselineRepository.escapeNodePath(path)

    fun validatePath(path: String, scope: String? = null) {
        BaselineRepository.checkSource(path)
        require(escape(path).toByteArray().size < 4096 && path.split('/').all { it.toByteArray().size <= 255 }) {
            modelText(R.string.iv_node_length) { "节点路径或文件名过长" }
        }
        if (path == "/proc" || path.startsWith("/proc/")) {
            require(scope == "/proc" && path != "/proc") { modelText(R.string.iv_proc_instance) { "需要独立的 /proc 挂载实例和文件路径" } }
            val first = path.removePrefix("/proc/").substringBefore('/')
            require(first !in setOf("self", "thread-self", "net") && !first.all { it in '0'..'9' }) {
                modelText(R.string.iv_dynamic_node, path) { "动态进程目录或链接不支持静态节点编辑：$path" }
            }
        }
        if (path == "/sys" || path.startsWith("/sys/")) {
            require(scope == "/sys" && path != "/sys") { modelText(R.string.iv_sys_instance) { "需要独立的 /sys 挂载实例和文件路径" } }
        }
        require(path != "/dev" && !path.startsWith("/dev/")) {
            modelText(R.string.iv_special_fs) { "特殊文件系统仅支持已有文件的内容覆写" }
        }
        require(path != "/data/user/0" && !path.startsWith("/data/user/0/")) { modelText(R.string.iv_canonical_data) { "请使用规范路径 /data/data" } }
    }

    internal fun checkProcDelegation(path: String, binds: List<LiveBind>, serve: String) {
        val bind = binds.firstOrNull {
            val dst = normalizePosixPath(it.destination)
            path == dst || path.startsWith("$dst/")
        }
        require(bind == null) { modelText(R.string.iv_shadowed, path) { "宿主绑定会遮住该节点：$path" } }
        // A live file can be detached by the kernel's O row. A live parent bypasses tree lookup.
        val parent = serve.lineSequence().filter { it.startsWith("L /proc/") || it.startsWith("L /sys/") }
            .map { it.substring(2).trimEnd('/') }.firstOrNull { path.startsWith("$it/") }
        require(parent == null) { modelText(R.string.iv_forwarded, parent, path) { "父目录 $parent 已全委托给宿主，不支持静态节点：$path" } }
    }

    suspend fun checkVirtualTargets(paths: Collection<String>, binds: List<LiveBind>, servelist: String) {
        val targets = paths.filter { it.startsWith("/proc/") || it.startsWith("/sys/") }.distinct()
        if (targets.isEmpty()) return
        val serve = if (servelist.isBlank()) "" else BaselineRepository.read(servelist)
        targets.forEach { checkProcDelegation(it, binds, serve) }
    }

    // Scan on device to avoid loading a potentially 512 MiB table into Compose.
    internal val scan = """
        BEGIN { t=ENVIRON["TARGET"]; p=ENVIRON["PARENT"]; ref=ENVIRON["REF"]; ext=ENVIRON["EXT"] }
        NR==1 && §1=="#ISOL_ENTRIES" && §2=="v3" { version=1 }
        §1=="M" { bs=§9 }
        §1=="E" {
            if (§8+0 < 4294967296 && §8+0 > high) high=§8+0
            if (§2==p) parent=int(§4/4096)==4
            if (§2==t) { hit=§0; hits++ }
            if (ref!="") { if (§2==ref) chosen=§0; next }
            if (int(§4/4096)!=8) next
            dir=§2; sub(/\/[^\/]*§/,"",dir)
            if (dir=="") dir="/"
            if (dir!=p) next
            rank=(ext!="" && substr(§2,length(§2)-length(ext)+1)==ext) ? 2 : 1
            key=rank SUBSEP §4 SUBSEP §5 SUBSEP §6 SUBSEP §24
            count[key]++
            if (rank>best || (rank==best && count[key]>freq)) {
                best=rank; freq=count[key]; chosen=§0
            }
        }
        END {
            if (!version || !bs) { print "需要 v3 节点表和有效 M 行"; exit 1 }
            if (hits>1) { print "节点路径重复"; exit 1 }
            printf "%d %.0f %s\n%s\n%s\n",parent,high,bs,hit,chosen
        }
    """.trimIndent().replace('§', '$')

    suspend fun sourceSize(path: String): Long = withContext(Dispatchers.IO) {
        BaselineRepository.checkSource(path)
        RootDeviceSource.command("stat -c %s ${quote(path)}").trim().toLong()
    }

    suspend fun lookup(
        instances: List<PlanInstance>, path: String, reference: String, pending: Collection<NodeOverride>,
    ): NodeOverride = withContext(Dispatchers.IO) {
        val inst = BaselineRepository.matchingInstance(instances, path) ?: error(modelText(R.string.iv_no_instance) { "无匹配的挂载实例" })
        validatePath(path, inst.scope)
        val file = normalizePosixPath(inst.nodes)
        BaselineRepository.checkSource(file)
        if (reference.isNotEmpty()) {
            validatePath(reference, inst.scope)
            require(BaselineRepository.matchingInstance(instances, reference) == inst) { modelText(R.string.iv_reference_instance) { "参考节点须在同一实例内" } }
        }
        val parent = path.substringBeforeLast('/').ifEmpty { "/" }
        val ext = path.substringAfterLast('/').substringAfterLast('.', "").let { if (it.isEmpty()) "" else ".$it" }
        val script = """
            set -eu
            f=${quote(file)}
            [ -f "${'$'}f" ] && [ ! -L "${'$'}f" ] || { echo '节点表不存在或为符号链接'; exit 1; }
            export TARGET=${quote(escape(path))} PARENT=${quote(escape(parent))} REF=${quote(escape(reference))} EXT=${quote(escape(ext))}
            awk ${quote(scan)} "${'$'}f"
            if command -v matchpathcon >/dev/null 2>&1; then
                matchpathcon -n ${quote(path)} 2>/dev/null || true
            fi
        """.trimIndent()
        fromScan(inst, path, reference, pending, RootDeviceSource.command(script).lines())
    }

    internal fun fromScan(
        inst: PlanInstance, path: String, reference: String, pending: Collection<NodeOverride>, output: List<String>,
    ): NodeOverride {
        val (parent, high, bs) = output[0].split(' ')
        val block = bs.toLong()
        require(block in 512..1048576 && block % 512 == 0L) { modelText(R.string.iv_block_size) { "无效的文件系统块大小" } }
        require(parent == "1") { modelText(R.string.iv_missing_parent, path.substringBeforeLast('/').ifEmpty { "/" }) { "请先补齐父目录 ${path.substringBeforeLast('/').ifEmpty { "/" }}" } }
        val hit = output[1].ifBlank { null }
        val template = output[2].ifBlank { null }
        if (reference.isNotEmpty()) require(template != null) { modelText(R.string.iv_reference_missing) { "未找到指定的参考节点" } }
        fun parse(line: String): MutableList<String> {
            val row = line.trimEnd().split(Regex("[ \t]+")).toMutableList()
            require(row.size in 23..24 && row[3].toInt() shr 12 == 8 && '\uFFFD' !in line) { modelText(R.string.iv_regular_v3) { "仅支持有效的 v3 普通文件节点" } }
            if (row.size == 23) row.add("")
            return row
        }
        val now = System.currentTimeMillis()
        val row = when {
            hit != null -> parse(hit)
            template != null -> parse(template)
            else -> MutableList(24) { "0" }.apply {
                this[0] = "E"; this[3] = "33188"; this[19] = "2047"; this[23] = ""
                for (i in listOf(11, 13, 15)) {
                    this[i] = (now / 1000).toString()
                    this[i+1] = (now % 1000 * 1000000).toString()
                }
            }
        }
        val ref = if (template != null && (hit == null || reference.isNotBlank())) parse(template) else null
        if (hit == null) {
            val next = maxOf(high.toLong(), pending.filter { it.instance == inst && it.path != path }
                .mapNotNull { it.fields[7].toLongOrNull()?.takeIf { n -> n < 4294967296L } }.maxOrNull() ?: 0L) + 1
            require(next < 4294967296L) { modelText(R.string.iv_inode_limit) { "无可分配的 inode" } }
            row[1] = escape(path); row[2] = "f"; row[6] = "1"; row[7] = next.toString()
            for (i in listOf(8, 9, 10, 22)) row[i] = "0"
        }
        if (hit == null && inst.scope in setOf("/proc", "/sys") && ref == null) {
            row[3] = "33060" // regular 0444
            row[23] = if (inst.scope == "/sys") "u:object_r:sysfs:s0" else "u:object_r:proc:s0"
        }
        if (ref != null) {
            row[3] = (32768 + (ref[3].toInt() and 511)).toString()
            for (i in listOf(4, 5, 23) + (11..21)) row[i] = ref[i]
        }
        val label = output.getOrNull(3)?.trim().orEmpty()
        if (hit == null && label.startsWith("u:object_r:") && label.none { it.isWhitespace() }) row[23] = label
        return NodeOverride(inst, path, hit, row, ref?.get(1).orEmpty(), block)
    }

    // stdin contains pairs of original and replacement lines. Never interpolate paths into awk code.
    internal val merge = """
        FILENAME=="-" {
            if (NR%2) { old=§0; next }
            path=§2
            before[path]=old; after[path]=§0
            if (old=="") {
                added[++n]=path
                dir=path; sub(/\/[^\/]*§/,"",dir)
                parents[dir=="" ? "/" : dir]=1
            }
            if (§1=="D") next
            split(old,a)
            if (old=="" || a[8]!=§8) {
                if ((§8+0) in reserved) bad=1
                reserved[§8+0]=1
            }
            next
        }
        FNR==1 && (§1!="#ISOL_ENTRIES" || §2!="v3") { bad=1 }
        §1=="E" {
            if ((§8+0) in reserved) bad=1
            if ((§2 in parents) && int(§4/4096)==4) delete parents[§2]
            if (§2 in after) {
                if (before[§2]!=§0 || seen[§2]++) bad=1
                if (substr(after[§2],1,2)!="D ") print after[§2]
                next
            }
        }
        { print }
        END {
            for (p in parents) bad=1
            for (p in before) if (before[p]!="" && !seen[p]) bad=1
            if (bad) exit 42
            for (i=1;i<=n;i++) print after[added[i]]
        }
    """.trimIndent().replace('§', '$')

    private suspend fun hash(path: String): String? {
        BaselineRepository.checkSource(path)
        val result = RootDeviceSource.command("""
            f=${quote(path)}
            if [ -f "${'$'}f" ] && [ ! -L "${'$'}f" ]; then sha256sum < "${'$'}f"; fi
        """.trimIndent()).trim()
        if (result.isEmpty()) return null
        return result.substringBefore(' ').also {
            require(it.matches(Regex("[0-9a-f]{64}"))) { modelText(R.string.iv_node_hash, path) { "无法校验节点表 $path" } }
        }
    }

    suspend fun prepareMount(plan: AssemblyPlan): AssemblyPlan {
        val mounts = plan.mounts
        checkVirtualTargets(mounts.instances.flatMap { it.nodeEdits + it.addedNodes } +
            mounts.overrides.map { it.targetPath }, PlanScriptBuilder.effectiveLiveBinds(mounts), mounts.servelist)
        val instances = save(plan.id, mounts.instances, emptyList(), mounts.overrides, emptySet(), mounting = true)
        return plan.copy(mounts = mounts.copy(instances = instances))
    }

    suspend fun save(
        id: String, instances: List<PlanInstance>, drafts: Collection<NodeOverride>, files: List<FileOverride>,
        changedContent: Set<String>, mounting: Boolean = false,
    ): List<PlanInstance> = withContext(Dispatchers.IO) {
        require(AssemblyPlanIds.isValid(id))
        val groups = drafts.groupBy { edit ->
            val inst = BaselineRepository.matchingInstance(instances, edit.path)
            require(inst != null && inst.scope == normalizePosixPath(edit.instance.scope) &&
                inst.nodes == normalizePosixPath(edit.instance.nodes)) { modelText(R.string.iv_instance_changed, edit.path) { "挂载实例已变化，请重新编辑 ${edit.path}" } }
            inst
        }
        instances.map { inst ->
            val edits = groups[inst].orEmpty()
            val paths = inst.nodeEdits + inst.addedNodes
            if (paths.isEmpty() && edits.isEmpty() && inst.nodeRecipe == null) return@map inst
            val recipe = inst.nodeRecipe ?: if (paths.isEmpty()) NodeRecipe(inst.nodes) else
                error(modelText(R.string.iv_old_table, inst.scope) { "旧版视图缺少原表路径，请在挂载管理中编辑 ${inst.scope} 实例并填写原始节点表" })
            require(recipe.source != inst.nodes || paths.isEmpty()) { modelText(R.string.iv_copy_as_source) { "不能将节点副本用作原表" } }
            val rules = recipe.rules.associateBy { it.path }.toMutableMap()
            if (paths.isNotEmpty() && rules.isEmpty() && !mounting && recipe.copyHash.isEmpty()) {
                // Legacy profiles only stored paths. Require the user-selected source and intact old copy.
                val expected = inst.nodes.substringAfterLast('/').removeSuffix(".mnt.fixed")
                require(hash(inst.nodes) == expected) { modelText(R.string.iv_copy_missing, inst.nodes) { "旧版副本缺失或损坏，无法提取覆写规则：${inst.nodes}" } }
                for (path in paths) {
                    val saved = lookup(listOf(inst), path, "", emptyList())
                    require(!saved.created) { modelText(R.string.iv_legacy_node, path) { "旧版副本缺少节点：$path" } }
                    rules[path] = NodeRule.capture(saved, null, true)
                }
            } else {
                require(recipe.rules.size == rules.size && paths.size == rules.size && paths.toSet() == rules.keys) {
                    modelText(R.string.iv_node_list, inst.scope) { "节点规则与路径清单不一致：${inst.scope}" }
                }
            }
            val added = inst.addedNodes.toMutableSet()
            if (!mounting) {
                val removed = added - files.map { it.targetPath }.toSet()
                added.removeAll(removed)
                removed.forEach { rules.remove(it) }
            }
            for (edit in edits) {
                if (edit.created) added.add(edit.path)
                rules[edit.path] = NodeRule.capture(edit, rules[edit.path], edit.path in added)
            }
            val sourceHash = hash(recipe.source) ?: error(modelText(R.string.iv_node_source, recipe.source) { "原始节点表不存在或为符号链接：${recipe.source}" })
            if (rules.isEmpty()) return@map inst.copy(nodes = recipe.source, nodeEdits = emptyList(),
                addedNodes = emptyList(), nodeRecipe = null)
            val updated = inst.copy(nodeEdits = (rules.keys - added).toList(), addedNodes = added.toList())
            val next = recipe.copy(rules = rules.values.toList())
            for (path in rules.keys) {
                validatePath(path, inst.scope)
                require(BaselineRepository.matchingInstance(instances, path) == inst) { modelText(R.string.iv_node_moved, path) { "节点所属挂载实例已变化：$path" } }
            }
            val digest = next.digest(updated, files)
            val dir = "/data/isolation/profiles/$id"
            if (inst.nodes == "$dir/${recipe.copyHash}.mnt.fixed" && changedContent.none { it in added } &&
                recipe.matches(sourceHash, hash(inst.nodes), digest)) return@map inst

            val base = inst.copy(nodes = recipe.source)
            val patch = buildString {
                for (rule in rules.values) {
                    val path = rule.path
                    try {
                        val original = lookup(listOf(base), path, "", emptyList())
                        require(original.created == (path in added)) {
                            if (original.created) modelText(R.string.iv_node_gone) { "原节点已消失" } else modelText(R.string.iv_node_exists) { "原表已有同名节点" }
                        }
                        val applied = rule.applyTo(original)
                        val final = if (original.created) {
                            applied.sized(sourceSize(files.single { it.targetPath == path }.sourcePath))
                        } else applied
                        appendLine(original.original.orEmpty())
                        appendLine(final.fields.joinToString(" ").trimEnd())
                    } catch (e: kotlinx.coroutines.CancellationException) {
                        throw e
                    } catch (e: Exception) {
                        error(modelText(R.string.iv_node_conflict, path, e.message) { "节点覆写冲突 $path：${e.message}" })
                    }
                }
            }
            val root = "/data/isolation/profiles"
            val script = """
                set -eu
                [ "${'$'}(id -u)" = 0 ]
                umask 077
                src=${quote(recipe.source)}
                [ -f "${'$'}src" ] && [ ! -L "${'$'}src" ]
                for d in /data/isolation $root $dir; do
                    [ ! -L "${'$'}d" ] || exit 1
                    [ -d "${'$'}d" ] || mkdir "${'$'}d"
                    [ "${'$'}(stat -c %u "${'$'}d")" = 0 ] || exit 1
                done
                tmp=${'$'}(mktemp $dir/.nodes.XXXXXX)
                trap 'rm -f "${'$'}tmp"' EXIT
                awk ${quote(merge)} - "${'$'}src" > "${'$'}tmp"
                [ -s "${'$'}tmp" ] && [ "${'$'}(stat -c %s "${'$'}tmp")" -le 536870912 ] || exit 1
                hash=${'$'}(sha256sum "${'$'}tmp")
                dst=$dir/${'$'}{hash%% *}.mnt.fixed
                [ ! -L "${'$'}dst" ] && [ ! -d "${'$'}dst" ] || exit 1
                [ "${'$'}dst" != "${'$'}src" ] || exit 1
                verify=${'$'}(sha256sum < "${'$'}src")
                [ "${'$'}{verify%% *}" = "$sourceHash" ] || { echo '重建期间原表变化，请重试'; exit 1; }
                if [ ! -f "${'$'}dst" ] || ! cmp -s "${'$'}tmp" "${'$'}dst"; then
                    mv -f "${'$'}tmp" "${'$'}dst"
                fi
                echo "${'$'}dst"
            """.trimIndent()
            val dest = RootDeviceSource.command(script, mapOf(42 to modelText(R.string.iv_patch_failed, rules.keys.joinToString()) { "节点表已变化、父目录缺失或 inode 冲突：${rules.keys.joinToString()}" }), patch.toByteArray()).trim()
            require(dest.matches(Regex("$dir/[0-9a-f]{64}\\.mnt\\.fixed"))) { modelText(R.string.iv_copy_path) { "节点副本路径异常" } }
            val copyHash = dest.substringAfterLast('/').removeSuffix(".mnt.fixed")
            require(hash(dest) == copyHash) { modelText(R.string.iv_copy_checksum, dest) { "节点副本校验失败：$dest" } }
            updated.copy(nodes = dest, nodeRecipe = next.copy(
                sourceHash = sourceHash, copyHash = copyHash, rulesHash = digest,
            ))
        }
    }
}
