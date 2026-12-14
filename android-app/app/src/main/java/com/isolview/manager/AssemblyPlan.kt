// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import android.annotation.SuppressLint
import android.content.Context
import java.io.File
import java.time.OffsetDateTime
import java.time.temporal.ChronoUnit

internal data class PlanTarget(val packageName: String)

internal data class PlanUts(
    val enabled: Boolean = false,
    val release: String = "",
    val version: String = "",
)

internal data class PlanInstance(
    val scope: String,
    val targetSubpath: String,
    val nodes: String,
    val live: String,
    val useServelist: Boolean,
)

internal data class LiveBind(
    val mode: String,
    val source: String,
    val destination: String,
)

internal data class PlanPolicy(
    val targets: List<PlanTarget>,
    val baselinePath: String,
    val uts: PlanUts,
    val projectIds: List<Long>,
)

internal data class PlanBase(
    val imagePath: String,
    val mountPoint: String,
    val expectedMd5: String,
)

internal data class PlanMounts(
    val mntinfo: String,
    val servelist: String,
    val instances: List<PlanInstance>,
    val liveBinds: List<LiveBind>,
    val storageFaces: List<String>,
)

internal data class PlanDelta(
    val directory: String,
    val selinuxContext: String,
)

internal data class PlanOptions(
    val stopAfterMount: Boolean = true,
    val stopBeforeUmount: Boolean = true,
)

internal data class AssemblyPlan(
    val schemaVersion: Int = 1,
    val id: String,
    val name: String,
    val updatedAt: String,
    val policy: PlanPolicy,
    val base: PlanBase,
    val mounts: PlanMounts,
    val delta: PlanDelta,
    val options: PlanOptions,
) {
    fun normalized(): AssemblyPlan = copy(
        id = AssemblyPlanIds.sanitize(id),
        name = name.trim().ifEmpty { id },
        policy = policy.copy(
            targets = policy.targets
                .map { PlanTarget(it.packageName.trim()) }
                .filter { it.packageName.isNotEmpty() }
                .distinctBy { it.packageName },
            baselinePath = normalizePosixPath(policy.baselinePath),
            uts = policy.uts.copy(
                release = policy.uts.release.trim(),
                version = policy.uts.version.trim(),
            ),
            projectIds = policy.projectIds.distinct(),
        ),
        base = base.copy(
            imagePath = normalizePosixPath(base.imagePath),
            mountPoint = normalizePosixPath(base.mountPoint),
            expectedMd5 = base.expectedMd5.trim().lowercase(),
        ),
        mounts = mounts.copy(
            mntinfo = normalizePosixPath(mounts.mntinfo),
            servelist = normalizePosixPath(mounts.servelist),
            instances = mounts.instances.map { inst ->
                val cleanScope = normalizePosixPath(inst.scope)
                val cleanSub = inst.targetSubpath.trim().let { raw ->
                    when {
                        raw.isEmpty() || raw == "/" -> ""
                        else -> "/" + raw.trim('/')
                    }
                }
                inst.copy(
                    scope = cleanScope,
                    targetSubpath = cleanSub,
                    nodes = normalizePosixPath(inst.nodes),
                    live = inst.live.trim().let { if (it.isEmpty()) "" else normalizePosixPath(it) },
                )
            },
            liveBinds = mounts.liveBinds.map { bind ->
                bind.copy(
                    mode = if (bind.mode.trim() == "bind") "bind" else "rbind",
                    source = normalizePosixPath(bind.source),
                    destination = normalizePosixPath(bind.destination),
                )
            },
            storageFaces = mounts.storageFaces.map { it.trim() }.filter { it.isNotEmpty() }.distinct(),
        ),
        delta = delta.copy(
            directory = normalizePosixPath(delta.directory),
            selinuxContext = delta.selinuxContext.trim(),
        ),
    )
}

internal fun normalizePosixPath(path: String): String {
    val trimmed = path.trim()
    if (trimmed.isEmpty()) return ""
    if (trimmed == "/") return "/"
    return trimmed.trimEnd('/').ifEmpty { "/" }
}

internal object AssemblyPlanIds {
    private val validId = Regex("^[a-zA-Z0-9][a-zA-Z0-9_-]{0,63}$")

    fun isValid(id: String): Boolean = validId.matches(id)

    fun sanitize(raw: String): String {
        val cleaned = raw.trim()
            .replace(Regex("[^a-zA-Z0-9_-]"), "_")
            .trim('_')
            .take(64)
        return if (cleaned.isNotEmpty() && cleaned[0].isLetterOrDigit()) cleaned else "profile_${System.currentTimeMillis() % 100000}"
    }

    fun nextId(existingIds: Set<String>, prefix: String = "profile"): String {
        var idx = 1
        while (true) {
            val candidate = "${prefix}_$idx"
            if (candidate !in existingIds) return candidate
            idx++
        }
    }
}

internal object AssemblyPlanDefaults {
    fun standardInstances(): List<PlanInstance> = listOf(
        PlanInstance(
            scope = "/",
            targetSubpath = "",
            nodes = "/data/local/tmp/cap/root.mnt.fixed",
            live = "/mnt/.live",
            useServelist = true,
        ),
        PlanInstance(
            scope = "/data",
            targetSubpath = "/data",
            nodes = "/data/local/tmp/cap/data.mnt.fixed",
            live = "/data",
            useServelist = false,
        ),
        PlanInstance(
            scope = "/proc",
            targetSubpath = "/proc",
            nodes = "/data/local/tmp/cap/proc.mnt.slim.fixed",
            live = "/mnt/.rp",
            useServelist = true,
        ),
        PlanInstance(
            scope = "/storage",
            targetSubpath = "/storage",
            nodes = "/data/local/tmp/cap/storage.mnt.fixed",
            live = "/storage",
            useServelist = false,
        ),
    )

    // §2 & §7.1: 12 live_binds (strictly excludes /data/local/tmp, /data/adb, /data/isolation, and delta.dir)
    @SuppressLint("SdCardPath")
    fun standardLiveBinds(): List<LiveBind> = listOf(
        LiveBind("rbind", "/data/app", "/data/app"),
        LiveBind("rbind", "/sys", "/sys"),
        LiveBind("rbind", "/dev", "/dev"),
        LiveBind("rbind", "/apex", "/apex"),
        LiveBind("rbind", "/vendor", "/vendor"),
        LiveBind("bind", "/system", "/system"),
        LiveBind("bind", "/linkerconfig", "/linkerconfig"),
        LiveBind("bind", "/data/fonts", "/data/fonts"),
        LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        LiveBind("rbind", "/data/user/0", "/data/data"),
        LiveBind("rbind", "/data/user/0", "/data/user/0"),
        LiveBind("rbind", "/data/user_de/0", "/data/user_de/0"),
    )

    fun standardStorageFaces(): List<String> = listOf("data", "obb", "media")

    fun defaultDeltaDir(profileId: String): String = "/data/isolation/delta/${AssemblyPlanIds.sanitize(profileId)}"

    fun createMtDefault(now: String = currentTimestamp()): AssemblyPlan = AssemblyPlan(
        schemaVersion = 1,
        id = "mt_default",
        name = "MT + Termux 标准隔离",
        updatedAt = now,
        policy = PlanPolicy(
            targets = listOf(
                PlanTarget("bin.mt.plus.canary"),
                PlanTarget("com.example.test.app.syscalldemo"),
                PlanTarget("com.termux"),
            ),
            baselinePath = "/data/isolation/mount_baseline.txt",
            uts = PlanUts(enabled = false, release = "", version = ""),
            projectIds = emptyList(),
        ),
        base = PlanBase(
            imagePath = "/data/local/tmp/base.erofs",
            mountPoint = "/mnt/base",
            expectedMd5 = "",
        ),
        mounts = PlanMounts(
            mntinfo = "/data/local/tmp/cap/mountinfo",
            servelist = "/data/local/tmp/cap/serve_list.txt",
            instances = standardInstances(),
            liveBinds = standardLiveBinds(),
            storageFaces = standardStorageFaces(),
        ),
        delta = PlanDelta(
            directory = "/data/isolation/delta/mt_default",
            selinuxContext = "u:object_r:mt_delta_file:s0",
        ),
        options = PlanOptions(
            stopAfterMount = true,
            stopBeforeUmount = true,
        ),
    )

    fun createBlank(
        id: String = "plan_default",
        name: String = "新建视图",
        now: String = currentTimestamp(),
    ): AssemblyPlan = createMtDefault(now).copy(
        id = id,
        name = name,
        policy = PlanPolicy(
            targets = emptyList(),
            baselinePath = "/data/isolation/mount_baseline.txt",
            uts = PlanUts(),
            projectIds = emptyList(),
        ),
        delta = PlanDelta(
            directory = defaultDeltaDir(id),
            selinuxContext = "u:object_r:mt_delta_file:s0",
        ),
    )

    fun currentTimestamp(): String = OffsetDateTime.now().truncatedTo(ChronoUnit.SECONDS).toString()
}

internal object AssemblyPlanValidator {
    private val pkgPattern = Regex("^[a-zA-Z][a-zA-Z0-9_]*(\\.[a-zA-Z0-9_]+)+$")
    private val md5Pattern = Regex("^[0-9a-fA-F]{32}$")
    // §7.3: ART IsKernelVersionAtLeast requires major.minor.patch...
    private val kernelReleasePattern = Regex("^\\d+\\.\\d+\\.\\d+.*$")
    private val unsafePathChars = charArrayOf('\n', '\r', '\u0000', '\t')
    // §7.1: Strictly forbidden host directories in mounts.live_binds
    val ForbiddenLiveBindRoots = listOf("/data/local/tmp", "/data/adb", "/data/isolation")

    fun validateBind(bind: LiveBind, deltaDir: String, label: String = "绑定"): List<String> {
        val errors = mutableListOf<String>()
        val cleanDelta = normalizePosixPath(deltaDir)
        if (bind.mode != "bind" && bind.mode != "rbind") errors += "$label mode 仅支持 bind 或 rbind"
        checkAbsPath(bind.source, "$label src", errors)
        checkAbsPath(bind.destination, "$label dst", errors)
        val src = normalizePosixPath(bind.source)
        val dst = normalizePosixPath(bind.destination)
        for (path in listOf(src, dst)) {
            if ("//" in path || path.split('/').any { it == "." || it == ".." }) {
                errors += "$label 路径包含空段、. 或 ..：$path"
            }
        }
        for (forbidden in ForbiddenLiveBindRoots) {
            if (pathsOverlap(src, forbidden) || pathsOverlap(dst, forbidden)) {
                errors += "$label 违反安全边界（§7.1）：严禁挂载敏感目录 $forbidden（当前 ${bind.source} → ${bind.destination}）"
            }
        }
        if (cleanDelta.startsWith("/") && cleanDelta != "/" &&
            (pathsOverlap(src, cleanDelta) || pathsOverlap(dst, cleanDelta))
        ) {
            errors += "$label 违反安全边界（§7.1）：严禁在视图内挂载写层所在路径 $cleanDelta"
        }
        return errors
    }

    /** Validate a plan prior to saving locally. Allows empty target_packages while drafting. */
    fun validateForSave(plan: AssemblyPlan): List<String> {
        val errors = mutableListOf<String>()
        if (!AssemblyPlanIds.isValid(plan.id)) {
            errors += "视图 ID 仅允许字母、数字、下划线与连字符，且须以字母或数字开头"
        }
        if (plan.name.isBlank()) {
            errors += "视图名称不能为空"
        }
        for (target in plan.policy.targets) {
            if (!pkgPattern.matches(target.packageName)) {
                errors += "非法应用包名：${target.packageName}"
            }
        }
        checkAbsPath(plan.policy.baselinePath, "基线路径 (baseline_path)", errors)
        if (plan.policy.uts.enabled) {
            val rel = plan.policy.uts.release
            val ver = plan.policy.uts.version
            if (rel.isBlank()) {
                errors += "启用 UTS 时 release 不能为空"
            } else if (!kernelReleasePattern.matches(rel)) {
                errors += "UTS release 须符合内核版本格式 major.minor.patch...（如 6.1.172-...），否则会触发 ART 崩溃"
            }
            if (rel.length >= 65 || '\n' in rel || '\r' in rel) errors += "UTS release 须少于 65 字符且单行"
            if (ver.length >= 65 || '\n' in ver || '\r' in ver) errors += "UTS version 须少于 65 字符且单行"
        }
        if (plan.policy.projectIds.size > 64) {
            errors += "项目隐藏 ID (proj_hide_ids) 最多支持 64 项"
        }
        if (plan.policy.projectIds.any { it < 0 }) {
            errors += "项目隐藏 ID 必须为非负整数"
        }
        checkAbsPath(plan.base.imagePath, "基础镜像路径 (base.image_path)", errors)
        checkAbsPath(plan.base.mountPoint, "基础镜像挂载点 (base.mount_point)", errors, forbidComma = true)
        if (plan.base.expectedMd5.isNotBlank() && !md5Pattern.matches(plan.base.expectedMd5.trim())) {
            errors += "expected_md5 须为 32 位十六进制字符串或留空"
        }
        checkAbsPath(plan.mounts.mntinfo, "mountinfo 表路径", errors, forbidComma = true)
        if (plan.mounts.instances.any { it.useServelist } || plan.mounts.servelist.isNotBlank()) {
            checkAbsPath(plan.mounts.servelist, "servelist 路径", errors, forbidComma = true)
        }
        if (plan.mounts.instances.isEmpty()) {
            errors += "至少需要配置 1 个 isolview 挂载实例（需包含根 / 实例）"
        } else {
            val rootCount = plan.mounts.instances.count { it.scope == "/" && it.targetSubpath.isEmpty() }
            if (rootCount != 1) {
                errors += "instances 必须恰好包含 1 个根实例（scope=\"/\", target_subpath=\"\"）"
            }
            for ((idx, inst) in plan.mounts.instances.withIndex()) {
                val label = "实例 #${idx + 1} (${inst.scope})"
                checkAbsPath(inst.scope, "$label scope", errors, forbidComma = true)
                if (inst.targetSubpath.isNotEmpty()) {
                    checkAbsPath(inst.targetSubpath, "$label target_subpath", errors)
                }
                checkAbsPath(inst.nodes, "$label nodes 表", errors, forbidComma = true)
                if (inst.live.isNotBlank()) {
                    checkAbsPath(inst.live, "$label live 路径", errors, forbidComma = true)
                }
            }
        }

        checkAbsPath(plan.delta.directory, "写层目录 (delta.dir)", errors, forbidComma = true)
        if (plan.delta.directory == "/" || plan.delta.directory.count { it == '/' } < 2) {
            errors += "写层目录层级过浅，拒绝使用系统顶层目录"
        }
        if (plan.delta.selinuxContext.isBlank() || plan.delta.selinuxContext.any { it.isWhitespace() }) {
            errors += "delta.selinux_context 不能为空或包含空白字符"
        }

        for ((idx, bind) in plan.mounts.liveBinds.withIndex()) {
            errors += validateBind(bind, plan.delta.directory, "live_binds #${idx + 1}")
        }

        val allowedFaces = setOf("data", "obb", "media")
        for (face in plan.mounts.storageFaces) {
            if (face !in allowedFaces) {
                errors += "不支持的 target_storage_faces 项：$face（仅支持 data / obb / media）"
            }
        }
        return errors
    }

    /** Additional strict check required before executing §3 Mount. */
    fun validateForMount(plan: AssemblyPlan): List<String> {
        val errors = validateForSave(plan).toMutableList()
        if (plan.policy.targets.isEmpty()) {
            errors += "视图尚未选择任何目标应用 (target_packages 为空)"
        }
        return errors
    }

    /** True if [a] and [b] refer to the same directory or one is an ancestor of the other (excluding root `/`). */
    internal fun pathsOverlap(a: String, b: String): Boolean {
        if (a.isEmpty() || b.isEmpty() || a == "/" || b == "/") return false
        return a == b || a.startsWith("$b/") || b.startsWith("$a/")
    }

    private fun checkAbsPath(path: String, label: String, errors: MutableList<String>, forbidComma: Boolean = false) {
        if (!path.startsWith("/")) {
            errors += "$label 必须是以 / 开头的绝对路径"
            return
        }
        if (unsafePathChars.any { it in path }) {
            errors += "$label 包含非法控制字符"
        }
        if (forbidComma && ',' in path) {
            errors += "$label 不能包含逗号（mount -o 选项分隔符）"
        }
    }
}

/**
 * Pure-Kotlin JSON codec for [AssemblyPlan] matching §2 Schema v1.
 * Explicitly forbids runtime/ephemeral fields (`ns_inum`, `holder_pid`, `is_mounted`, `last_result`).
 */
internal object AssemblyPlanCodec {
    val ForbiddenKeys = setOf("ns_inum", "holder_pid", "is_mounted", "last_result")

    fun encode(plan: AssemblyPlan, pretty: Boolean = true): String {
        val clean = plan.normalized()
        val obj = linkedMapOf<String, Any?>(
            "schema_version" to clean.schemaVersion,
            "id" to clean.id,
            "name" to clean.name,
            "updated_at" to clean.updatedAt,
            "policy" to linkedMapOf<String, Any?>(
                "target_packages" to clean.policy.targets.map { it.packageName },
                "baseline_path" to clean.policy.baselinePath,
                "uts" to linkedMapOf<String, Any?>(
                    "enabled" to clean.policy.uts.enabled,
                    "release" to clean.policy.uts.release,
                    "version" to clean.policy.uts.version,
                ),
                "proj_hide_ids" to clean.policy.projectIds,
            ),
            "base" to linkedMapOf<String, Any?>(
                "image_path" to clean.base.imagePath,
                "mount_point" to clean.base.mountPoint,
                "expected_md5" to clean.base.expectedMd5,
            ),
            "mounts" to linkedMapOf<String, Any?>(
                "mntinfo" to clean.mounts.mntinfo,
                "servelist" to clean.mounts.servelist,
                "instances" to clean.mounts.instances.map { inst ->
                    linkedMapOf<String, Any?>(
                        "scope" to inst.scope,
                        "target_subpath" to inst.targetSubpath,
                        "nodes" to inst.nodes,
                        "live" to inst.live,
                        "use_servelist" to inst.useServelist,
                    )
                },
                "live_binds" to clean.mounts.liveBinds.map { bind ->
                    linkedMapOf<String, Any?>(
                        "mode" to bind.mode,
                        "src" to bind.source,
                        "dst" to bind.destination,
                    )
                },
                "target_storage_faces" to clean.mounts.storageFaces,
            ),
            "delta" to linkedMapOf<String, Any?>(
                "dir" to clean.delta.directory,
                "selinux_context" to clean.delta.selinuxContext,
            ),
            "options" to linkedMapOf<String, Any?>(
                "force_stop_targets_after_mount" to clean.options.stopAfterMount,
                "force_stop_targets_before_umount" to clean.options.stopBeforeUmount,
            ),
        )
        return SimpleJson.stringify(obj, if (pretty) 2 else 0)
    }

    fun decode(text: String, rejectForbiddenFields: Boolean = true): AssemblyPlan {
        val root = SimpleJson.parseObject(text)
        if (rejectForbiddenFields) {
            val found = findForbiddenKeys(root)
            require(found.isEmpty()) {
                "视图 JSON 包含禁止持久化的运行态字段：${found.sorted().joinToString(", ")}"
            }
        }
        val policy = root.obj("policy")
        val uts = policy.optObj("uts")
        val base = root.obj("base")
        val mounts = root.obj("mounts")
        val delta = root.obj("delta")
        val options = root.optObj("options")

        return AssemblyPlan(
            schemaVersion = root.optInt("schema_version", 1),
            id = root.str("id"),
            name = root.str("name"),
            updatedAt = root.optStr("updated_at", ""),
            policy = PlanPolicy(
                targets = policy.arr("target_packages").map { PlanTarget(it as? String ?: error("target_packages 项须为字符串")) },
                baselinePath = policy.str("baseline_path"),
                uts = PlanUts(
                    enabled = uts?.optBool("enabled", false) ?: false,
                    release = uts?.optStr("release", "") ?: "",
                    version = uts?.optStr("version", "") ?: "",
                ),
                projectIds = policy.optArr("proj_hide_ids").map {
                    (it as? Number)?.toLong() ?: error("proj_hide_ids 项须为整数")
                },
            ),
            base = PlanBase(
                imagePath = base.str("image_path"),
                mountPoint = base.str("mount_point"),
                expectedMd5 = base.optStr("expected_md5", ""),
            ),
            mounts = PlanMounts(
                mntinfo = mounts.str("mntinfo"),
                servelist = mounts.optStr("servelist", ""),
                instances = mounts.arr("instances").map { item ->
                    val o = item.asObj("instances[]")
                    PlanInstance(
                        scope = o.str("scope"),
                        targetSubpath = o.optStr("target_subpath", ""),
                        nodes = o.str("nodes"),
                        live = o.optStr("live", ""),
                        useServelist = o.optBool("use_servelist", false),
                    )
                },
                liveBinds = mounts.arr("live_binds").map { item ->
                    val o = item.asObj("live_binds[]")
                    LiveBind(
                        mode = o.str("mode"),
                        source = o.str("src"),
                        destination = o.str("dst"),
                    )
                },
                storageFaces = mounts.optArr("target_storage_faces").map {
                    it as? String ?: error("target_storage_faces 项须为字符串")
                }.ifEmpty { AssemblyPlanDefaults.standardStorageFaces() },
            ),
            delta = PlanDelta(
                directory = delta.str("dir"),
                selinuxContext = delta.str("selinux_context"),
            ),
            options = PlanOptions(
                stopAfterMount = options?.optBool("force_stop_targets_after_mount", true) ?: true,
                stopBeforeUmount = options?.optBool("force_stop_targets_before_umount", true) ?: true,
            ),
        ).normalized()
    }

    private fun findForbiddenKeys(node: Any?): Set<String> {
        val found = mutableSetOf<String>()
        when (node) {
            is Map<*, *> -> for ((k, v) in node) {
                if (k is String && k in ForbiddenKeys) found += k
                found += findForbiddenKeys(v)
            }
            is List<*> -> node.forEach { found += findForbiddenKeys(it) }
        }
        return found
    }

    @Suppress("UNCHECKED_CAST")
    private fun Any?.asObj(context: String): Map<String, Any?> =
        this as? Map<String, Any?> ?: throw IllegalArgumentException("$context 须为 JSON 对象")

    private fun Map<String, Any?>.obj(key: String): Map<String, Any?> =
        this[key].asObj(key)

    @Suppress("UNCHECKED_CAST")
    private fun Map<String, Any?>.optObj(key: String): Map<String, Any?>? =
        this[key] as? Map<String, Any?>

    private fun Map<String, Any?>.arr(key: String): List<Any?> =
        this[key] as? List<Any?> ?: throw IllegalArgumentException("缺少数组字段：$key")

    private fun Map<String, Any?>.optArr(key: String): List<Any?> =
        (this[key] as? List<Any?>).orEmpty()

    private fun Map<String, Any?>.str(key: String): String =
        this[key] as? String ?: throw IllegalArgumentException("缺少字符串字段：$key")

    private fun Map<String, Any?>.optStr(key: String, default: String): String =
        this[key] as? String ?: default

    private fun Map<String, Any?>.optInt(key: String, default: Int): Int =
        (this[key] as? Number)?.toInt() ?: default

    private fun Map<String, Any?>.optBool(key: String, default: Boolean): Boolean =
        this[key] as? Boolean ?: default
}

// File-backed repository storing profiles strictly under `<filesDir>/profiles/<profile_id>.json`.
// Never touches `/proc/isolation/` nodes or mounts (§1 Principle 1).
internal class AssemblyPlanDirectoryRepository(private val profilesDir: File) {
    private val selectedFile get() = File(profilesDir, ".selected_id")

    fun loadAll(): List<AssemblyPlan> {
        if (!profilesDir.isDirectory) return emptyList()
        return profilesDir.listFiles { file ->
            file.isFile && file.name.endsWith(".json") && !file.name.startsWith(".")
        }.orEmpty().mapNotNull { file ->
            runCatching {
                AssemblyPlanCodec.decode(file.readText(Charsets.UTF_8), rejectForbiddenFields = false)
            }.getOrNull()
        }.sortedWith(compareBy<AssemblyPlan> { it.id != "mt_default" }.thenBy(String.CASE_INSENSITIVE_ORDER) { it.name })
    }

    fun ensureInitialized(): List<AssemblyPlan> {
        val existing = loadAll()
        if (existing.isNotEmpty()) {
            // Migrate early preview mt_default that still had /data/local/tmp rbind + /data/local/tmp/mt_delta
            return existing.map { plan ->
                if (plan.id == "mt_default" &&
                    plan.delta.directory == "/data/local/tmp/mt_delta" &&
                    plan.mounts.liveBinds.any { it.source == "/data/local/tmp" }
                ) {
                    save(
                        plan.copy(
                            mounts = plan.mounts.copy(
                                liveBinds = plan.mounts.liveBinds.filterNot { it.source == "/data/local/tmp" },
                            ),
                            delta = plan.delta.copy(directory = "/data/isolation/delta/mt_default"),
                        ),
                    )
                } else {
                    plan
                }
            }
        }
        val seeded = AssemblyPlanDefaults.createMtDefault()
        save(seeded)
        setSelectedId(seeded.id)
        return listOf(seeded)
    }

    fun save(plan: AssemblyPlan): AssemblyPlan {
        val normalized = plan.normalized().copy(
            updatedAt = plan.updatedAt.ifBlank { AssemblyPlanDefaults.currentTimestamp() },
        )
        require(AssemblyPlanIds.isValid(normalized.id)) { "非法视图 ID：${normalized.id}" }
        profilesDir.mkdirs()
        val target = profileFile(normalized.id)
        val tmp = File(profilesDir, ".${normalized.id}.json.tmp")
        tmp.writeText(AssemblyPlanCodec.encode(normalized, pretty = true), Charsets.UTF_8)
        if (!tmp.renameTo(target)) {
            target.writeText(tmp.readText(Charsets.UTF_8), Charsets.UTF_8)
            tmp.delete()
        }
        return normalized
    }

    fun delete(id: String) {
        if (!AssemblyPlanIds.isValid(id)) return
        profileFile(id).delete()
    }

    fun profileFile(id: String): File {
        require(AssemblyPlanIds.isValid(id)) { "非法视图 ID：$id" }
        return File(profilesDir, "$id.json")
    }

    fun getSelectedId(): String? = runCatching {
        if (selectedFile.isFile) selectedFile.readText(Charsets.UTF_8).trim().takeIf { it.isNotEmpty() } else null
    }.getOrNull()

    fun setSelectedId(id: String) {
        profilesDir.mkdirs()
        selectedFile.writeText(id.trim(), Charsets.UTF_8)
    }
}

internal class AssemblyPlanStore(context: Context) {
    private val profilesDir = File(context.filesDir, "profiles")
    private val repo = AssemblyPlanDirectoryRepository(profilesDir)

    init {
        migrateLegacyPreferencesIfNeeded(context)
    }

    fun profilesDirectoryPath(): String = profilesDir.absolutePath

    fun loadAll(): List<AssemblyPlan> = repo.ensureInitialized()

    fun save(plan: AssemblyPlan): AssemblyPlan = repo.save(plan)

    fun delete(id: String) = repo.delete(id)

    fun getSelectedId(): String? = repo.getSelectedId()

    fun setSelectedId(id: String) = repo.setSelectedId(id)

    private fun migrateLegacyPreferencesIfNeeded(context: Context) {
        val legacy = context.getSharedPreferences("assembly_plans", Context.MODE_PRIVATE)
        val ids = legacy.getStringSet("ids", emptySet()).orEmpty()
        if (ids.isEmpty()) return
        for (id in ids) {
            val raw = legacy.getString("plan:$id", null) ?: continue
            runCatching {
                val decoded = AssemblyPlanCodec.decode(raw, rejectForbiddenFields = false)
                if (!repo.profileFile(decoded.id).exists()) {
                    repo.save(decoded)
                }
            }
        }
        legacy.edit().clear().apply()
    }
}

/** Minimal RFC 8259 JSON parser & pretty-printer with zero Android runtime stub dependencies. */
internal object SimpleJson {
    fun parseObject(text: String): Map<String, Any?> {
        val parser = Parser(text)
        val value = parser.parseValue()
        parser.skipWhitespace()
        require(parser.isAtEnd()) { "JSON 尾部存在多余字符" }
        @Suppress("UNCHECKED_CAST")
        return value as? Map<String, Any?> ?: throw IllegalArgumentException("根节点必须是 JSON 对象")
    }

    fun stringify(value: Any?, indentStep: Int = 2): String = buildString {
        writeValue(this, value, indentStep, 0)
    }

    private fun writeValue(out: StringBuilder, value: Any?, indentStep: Int, depth: Int) {
        when (value) {
            null -> out.append("null")
            is Boolean -> out.append(if (value) "true" else "false")
            is Number -> out.append(value.toString())
            is String -> writeString(out, value)
            is Map<*, *> -> {
                if (value.isEmpty()) {
                    out.append("{}")
                    return
                }
                out.append('{')
                val entries = value.entries.toList()
                entries.forEachIndexed { idx, (k, v) ->
                    if (indentStep > 0) {
                        out.append('\n').append(" ".repeat((depth + 1) * indentStep))
                    }
                    writeString(out, k.toString())
                    out.append(if (indentStep > 0) ": " else ":")
                    writeValue(out, v, indentStep, depth + 1)
                    if (idx < entries.lastIndex) out.append(',')
                }
                if (indentStep > 0) {
                    out.append('\n').append(" ".repeat(depth * indentStep))
                }
                out.append('}')
            }
            is Iterable<*> -> {
                val list = value.toList()
                if (list.isEmpty()) {
                    out.append("[]")
                    return
                }
                out.append('[')
                list.forEachIndexed { idx, item ->
                    if (indentStep > 0) {
                        out.append('\n').append(" ".repeat((depth + 1) * indentStep))
                    }
                    writeValue(out, item, indentStep, depth + 1)
                    if (idx < list.lastIndex) out.append(',')
                }
                if (indentStep > 0) {
                    out.append('\n').append(" ".repeat(depth * indentStep))
                }
                out.append(']')
            }
            else -> writeString(out, value.toString())
        }
    }

    private fun writeString(out: StringBuilder, value: String) {
        out.append('"')
        for (ch in value) {
            when (ch) {
                '"' -> out.append("\\\"")
                '\\' -> out.append("\\\\")
                '\b' -> out.append("\\b")
                '\u000C' -> out.append("\\f")
                '\n' -> out.append("\\n")
                '\r' -> out.append("\\r")
                '\t' -> out.append("\\t")
                else -> if (ch.code < 0x20) {
                    out.append("\\u").append(ch.code.toString(16).padStart(4, '0'))
                } else {
                    out.append(ch)
                }
            }
        }
        out.append('"')
    }

    private class Parser(private val src: String) {
        private var pos = 0

        fun isAtEnd(): Boolean = pos >= src.length

        fun skipWhitespace() {
            while (pos < src.length && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\n' || src[pos] == '\r')) {
                pos++
            }
        }

        fun parseValue(): Any? {
            skipWhitespace()
            require(pos < src.length) { "JSON 意外结束" }
            return when (src[pos]) {
                '{' -> parseObj()
                '[' -> parseArr()
                '"' -> parseStr()
                't' -> { expectLiteral("true"); true }
                'f' -> { expectLiteral("false"); false }
                'n' -> { expectLiteral("null"); null }
                '-', in '0'..'9' -> parseNum()
                else -> throw IllegalArgumentException("位置 $pos 遇到非法字符 '${src[pos]}'")
            }
        }

        private fun parseObj(): Map<String, Any?> {
            pos++
            skipWhitespace()
            val map = linkedMapOf<String, Any?>()
            if (pos < src.length && src[pos] == '}') {
                pos++
                return map
            }
            while (true) {
                skipWhitespace()
                require(pos < src.length && src[pos] == '"') { "位置 $pos 期望对象键名字符串" }
                val key = parseStr()
                skipWhitespace()
                require(pos < src.length && src[pos] == ':') { "位置 $pos 期望 ':'" }
                pos++
                map[key] = parseValue()
                skipWhitespace()
                require(pos < src.length) { "JSON 对象未闭合" }
                when (src[pos]) {
                    ',' -> pos++
                    '}' -> { pos++; return map }
                    else -> throw IllegalArgumentException("位置 $pos 期望 ',' 或 '}'")
                }
            }
        }

        private fun parseArr(): List<Any?> {
            pos++
            skipWhitespace()
            val list = mutableListOf<Any?>()
            if (pos < src.length && src[pos] == ']') {
                pos++
                return list
            }
            while (true) {
                list += parseValue()
                skipWhitespace()
                require(pos < src.length) { "JSON 数组未闭合" }
                when (src[pos]) {
                    ',' -> pos++
                    ']' -> { pos++; return list }
                    else -> throw IllegalArgumentException("位置 $pos 期望 ',' 或 ']'")
                }
            }
        }

        private fun parseStr(): String {
            pos++
            val sb = StringBuilder()
            while (pos < src.length) {
                val ch = src[pos++]
                when (ch) {
                    '"' -> return sb.toString()
                    '\\' -> {
                        require(pos < src.length) { "字符串转义意外结束" }
                        when (val esc = src[pos++]) {
                            '"', '\\', '/' -> sb.append(esc)
                            'b' -> sb.append('\b')
                            'f' -> sb.append('\u000C')
                            'n' -> sb.append('\n')
                            'r' -> sb.append('\r')
                            't' -> sb.append('\t')
                            'u' -> {
                                require(pos + 4 <= src.length) { "非法 Unicode 转义" }
                                val hex = src.substring(pos, pos + 4)
                                pos += 4
                                sb.append(hex.toInt(16).toChar())
                            }
                            else -> throw IllegalArgumentException("非法转义字符 \\$esc")
                        }
                    }
                    else -> sb.append(ch)
                }
            }
            throw IllegalArgumentException("JSON 字符串未闭合")
        }

        private fun parseNum(): Number {
            val start = pos
            if (src[pos] == '-') pos++
            while (pos < src.length && src[pos] in '0'..'9') pos++
            var isFloat = false
            if (pos < src.length && src[pos] == '.') {
                isFloat = true
                pos++
                while (pos < src.length && src[pos] in '0'..'9') pos++
            }
            if (pos < src.length && (src[pos] == 'e' || src[pos] == 'E')) {
                isFloat = true
                pos++
                if (pos < src.length && (src[pos] == '+' || src[pos] == '-')) pos++
                while (pos < src.length && src[pos] in '0'..'9') pos++
            }
            val token = src.substring(start, pos)
            return if (isFloat) {
                token.toDoubleOrNull() ?: throw IllegalArgumentException("非法数字：$token")
            } else {
                token.toLongOrNull() ?: throw IllegalArgumentException("非法整数：$token")
            }
        }

        private fun expectLiteral(lit: String) {
            require(src.startsWith(lit, pos)) { "位置 $pos 期望 $lit" }
            pos += lit.length
        }
    }
}
