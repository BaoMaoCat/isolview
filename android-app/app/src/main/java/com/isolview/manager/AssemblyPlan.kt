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
    // Editor metadata only. The kernel receives the materialized nodes path.
    val nodeEdits: List<String> = emptyList(),
    val addedNodes: List<String> = emptyList(),
    val nodeRecipe: NodeRecipe? = null,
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

internal data class FileOverride(
    val targetPath: String,
    val sourcePath: String,
)

internal data class PlanDynConfig(
    val enabled: Boolean = false,
    val memTotalMb: Int = 0,
    val uptimeOffSec: Int = 0,
    val battCap: Int = 0,
    val tempOffMc: Int = 0,
    val gpuBias: Int = 0,
) {
    fun toStatusSpec(): String =
        if (!enabled) "" else "1,$memTotalMb,$uptimeOffSec,$battCap,$tempOffMc,$gpuBias"
}

internal data class PlanSpaceConfig(
    val enabled: Boolean = false,
    val totalMb: Int = 0,
    val baseMb: Int = 0,
    val rsvMb: Int = 128,
    val enforce: Boolean = false,
    val clampPhys: Boolean = false,
) {
    fun toStatusSpec(): String =
        if (!enabled || totalMb <= 0) "" else "1,$totalMb,$baseMb,$rsvMb,${if (enforce) 1 else 0},${if (clampPhys) 1 else 0}"
}

internal data class PlanMounts(
    val mntinfo: String,
    val servelist: String,
    val instances: List<PlanInstance>,
    val liveBinds: List<LiveBind>,
    val storageFaces: List<String>,
    val overrides: List<FileOverride> = emptyList(),
    val mergeStatic: Boolean = false,
    val mergeProcSys: Boolean = false,
    val mergeDataStorage: Boolean = false,
    val replaceApkBind: Boolean = false,
    val replaceSystemPassthrough: Boolean = false,
    val ptHides: List<String> = emptyList(),
    val bootId: String = "",
    val dyn: PlanDynConfig = PlanDynConfig(),
    val space: PlanSpaceConfig = PlanSpaceConfig(),
    val virtualBaseImage: String = "",
    val virtualBaseMountPoint: String = "",
) {
    val mergedScopes get() = when {
        !mergeStatic -> emptyList()
        mergeDataStorage -> AssemblyPlanDefaults.partitionScopes + listOf("/proc", "/sys", "/data", "/storage")
        mergeProcSys -> AssemblyPlanDefaults.partitionScopes + listOf("/proc", "/sys")
        else -> AssemblyPlanDefaults.partitionScopes
    }
    val staticRegions get() = if (mergeStatic) instances.filter { it.scope in AssemblyPlanDefaults.partitionScopes } else emptyList()
    val rootRegions get() = if (mergeStatic) instances.filter { it.scope in mergedScopes } else emptyList()
    val physicalInstances get() = instances.filterNot { it.scope in mergedScopes }
}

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
            overrides = mounts.overrides
                .map { FileOverride(normalizePosixPath(it.targetPath), normalizePosixPath(it.sourcePath)) }
                .filter { it.targetPath.isNotEmpty() }
                .distinctBy { it.targetPath },
            ptHides = mounts.ptHides
                .map { normalizePosixPath(it) }
                .filter { it.isNotEmpty() }
                .distinct(),
            virtualBaseImage = normalizePosixPath(mounts.virtualBaseImage),
            virtualBaseMountPoint = normalizePosixPath(mounts.virtualBaseMountPoint),
            bootId = mounts.bootId.trim().lowercase(),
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
    const val snapshotDir = "/data/local/tmp/static-16937301"
    val snapshotBase = PlanBase("$snapshotDir/base.erofs", "/mnt/base-16937301", "")
    val partitionScopes = listOf("/system", "/vendor", "/product", "/system_ext", "/vendor_dlkm", "/system_dlkm")
    private val partitionInstances = partitionScopes.map { path ->
        PlanInstance(path, path, "$snapshotDir/cap$path.mnt.fixed", path, false)
    }
    private val sysInstance = PlanInstance("/sys", "/sys", "$snapshotDir/dynamic/sys.mnt.fixed", "/sys", true)
    // Preserve the essential pseudo-fs submounts; static /sys nodes live in virtual.erofs.
    private val sysBinds = listOf(
        "/sys/fs/cgroup", "/sys/fs/selinux", "/sys/kernel/tracing",
    ).map { LiveBind("bind", it, it) }

    private fun withSysBinds(binds: List<LiveBind>): List<LiveBind> {
        val kept = binds.filterNot { it.destination == "/sys" && it.source == "/sys" }
        return sysBinds.filter { spec -> kept.none { it.destination == spec.destination } } + kept
    }

    private val partitionBinds = listOf(
        LiveBind("rbind", "/vendor", "/vendor"),
        LiveBind("bind", "/system", "/system"),
    )

    fun standardInstances() = coreInstances().map { instance ->
        val folder = if (instance.scope == "/") "cap" else "dynamic"
        instance.copy(nodes = "$snapshotDir/$folder/${instance.nodes.substringAfterLast('/')}")
    } + partitionInstances + sysInstance

    fun withPartitionSnapshots(instances: List<PlanInstance>, binds: List<LiveBind>): Pair<List<PlanInstance>, List<LiveBind>> {
        val standard = standardInstances().associateBy { it.scope }
        val updated = instances.map { instance ->
            val spec = standard[instance.scope]
            if (spec != null && instance.nodes == "/data/local/tmp/cap/${spec.nodes.substringAfterLast('/')}") {
                instance.copy(nodes = spec.nodes)
            } else instance
        }
        val missing = (partitionInstances + sysInstance).filter { spec ->
            instances.none { it.scope == spec.scope || it.targetSubpath == spec.targetSubpath }
        }
        return (updated + missing) to withSysBinds(binds.filterNot {
            it.source == it.destination && it.destination in partitionScopes
        })
    }

    private fun coreInstances(): List<PlanInstance> = listOf(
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

    fun standardLiveBinds(instances: List<PlanInstance> = standardInstances()): List<LiveBind> {
        val binds = legacyLiveBinds().filterNot { bind ->
            bind in partitionBinds && instances.any { it.targetSubpath == bind.destination }
        }
        return if (instances.any { it.targetSubpath == "/sys" }) withSysBinds(binds) else binds
    }

    @SuppressLint("SdCardPath")
    private fun legacyLiveBinds(): List<LiveBind> = listOf(
        LiveBind("rbind", "/data/app", "/data/app"),
        LiveBind("rbind", "/sys", "/sys"),
        LiveBind("rbind", "/dev", "/dev"),
        LiveBind("rbind", "/apex", "/apex"),
        *partitionBinds.toTypedArray(),
        LiveBind("bind", "/linkerconfig", "/linkerconfig"),
        LiveBind("bind", "/data/fonts", "/data/fonts"),
        LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        LiveBind("rbind", "/data/user/0", "/data/data"),
        LiveBind("rbind", "/data/user/0", "/data/user/0"),
        LiveBind("rbind", "/data/user_de/0", "/data/user_de/0"),
    )

    fun standardStorageFaces(): List<String> = listOf("data", "obb", "media")

    fun defaultDeltaDir(profileId: String): String = "/data/isolation/delta/${AssemblyPlanIds.sanitize(profileId)}"

    // Keep the original four-instance MT profile available for legacy configurations.
    fun createMtDefault(now: String = currentTimestamp()): AssemblyPlan = AssemblyPlan(
        schemaVersion = 1,
        id = "mt_default",
        name = modelText(R.string.iv_mt_default) { "MT + Termux 标准隔离" },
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
            instances = coreInstances(),
            liveBinds = legacyLiveBinds(),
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

    fun createStandard(now: String = currentTimestamp()): AssemblyPlan {
        val plan = createMtDefault(now)
        return plan.copy(base = snapshotBase, mounts = plan.mounts.copy(
            instances = standardInstances(), liveBinds = standardLiveBinds(),
        ))
    }

    fun createBlank(
        id: String = "plan_default",
        name: String = modelText(R.string.iv_new_view) { "新建视图" },
        now: String = currentTimestamp(),
    ): AssemblyPlan = createStandard(now).copy(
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
    private val uuidPattern = Regex("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$")
    // §7.3: ART IsKernelVersionAtLeast requires major.minor.patch...
    private val kernelReleasePattern = Regex("^\\d+\\.\\d+\\.\\d+.*$")
    private val unsafePathChars = charArrayOf('\n', '\r', '\u0000', '\t')
    // §7.1: Strictly forbidden host directories in mounts.live_binds
    val ForbiddenLiveBindRoots = listOf("/data/local/tmp", "/data/adb", "/data/isolation")

    fun validateBind(bind: LiveBind, deltaDir: String, label: String = modelText(R.string.iv_bind) { "绑定" }): List<String> {
        val errors = mutableListOf<String>()
        val cleanDelta = normalizePosixPath(deltaDir)
        if (bind.mode != "bind" && bind.mode != "rbind") errors += modelText(R.string.iv_bind_mode, label) { "$label mode 仅支持 bind 或 rbind" }
        checkAbsPath(bind.source, "$label src", errors)
        checkAbsPath(bind.destination, "$label dst", errors)
        val src = normalizePosixPath(bind.source)
        val dst = normalizePosixPath(bind.destination)
        for (path in listOf(src, dst)) {
            if ("//" in path || path.split('/').any { it == "." || it == ".." }) {
                errors += modelText(R.string.iv_invalid_segment, label, path) { "$label 路径包含空段、. 或 ..：$path" }
            }
        }
        for (forbidden in ForbiddenLiveBindRoots) {
            if (pathsOverlap(src, forbidden) || pathsOverlap(dst, forbidden)) {
                errors += modelText(R.string.iv_sensitive_bind, label, forbidden, bind.source, bind.destination) { "$label 违反安全边界（§7.1）：严禁挂载敏感目录 $forbidden（当前 ${bind.source} → ${bind.destination}）" }
            }
        }
        if (cleanDelta.startsWith("/") && cleanDelta != "/" &&
            (pathsOverlap(src, cleanDelta) || pathsOverlap(dst, cleanDelta))
        ) {
            errors += modelText(R.string.iv_delta_bind, label, cleanDelta) { "$label 违反安全边界（§7.1）：严禁在视图内挂载写层所在路径 $cleanDelta" }
        }
        return errors
    }

    /** Validate a plan prior to saving locally. Allows empty target_packages while drafting. */
    fun validateForSave(plan: AssemblyPlan): List<String> {
        val errors = mutableListOf<String>()
        if (!AssemblyPlanIds.isValid(plan.id)) {
            errors += modelText(R.string.iv_invalid_id) { "视图 ID 仅允许字母、数字、下划线与连字符，且须以字母或数字开头" }
        }
        if (plan.name.isBlank()) {
            errors += modelText(R.string.iv_empty_name) { "视图名称不能为空" }
        }
        for (target in plan.policy.targets) {
            if (!pkgPattern.matches(target.packageName)) {
                errors += modelText(R.string.iv_invalid_package, target.packageName) { "非法应用包名：${target.packageName}" }
            }
        }
        checkAbsPath(plan.policy.baselinePath, modelText(R.string.iv_baseline_path) { "基线路径 (baseline_path)" }, errors)
        if (plan.policy.uts.enabled) {
            val rel = plan.policy.uts.release
            val ver = plan.policy.uts.version
            if (rel.isBlank()) {
                errors += modelText(R.string.iv_empty_release) { "启用 UTS 时 release 不能为空" }
            } else if (!kernelReleasePattern.matches(rel)) {
                errors += modelText(R.string.iv_release_format) { "UTS release 须符合内核版本格式 major.minor.patch...（如 6.1.172-...），否则会触发 ART 崩溃" }
            }
            if (rel.length >= 65 || '\n' in rel || '\r' in rel) errors += modelText(R.string.iv_release_length) { "UTS release 须少于 65 字符且单行" }
            if (',' in rel) errors += modelText(R.string.iv_release_comma) { "UTS release 不能包含逗号（mount -o 选项分隔符）" }
            if (ver.length >= 65 || '\n' in ver || '\r' in ver) errors += modelText(R.string.iv_version_length) { "UTS version 须少于 65 字符且单行" }
            if (',' in ver) errors += modelText(R.string.iv_version_comma) { "UTS version 不能包含逗号（mount -o 选项分隔符）" }
        }
        if (plan.policy.projectIds.size > 64) {
            errors += modelText(R.string.iv_project_limit) { "项目隐藏 ID (proj_hide_ids) 最多支持 64 项" }
        }
        if (plan.policy.projectIds.any { it < 0 }) {
            errors += modelText(R.string.iv_project_number) { "项目隐藏 ID 必须为非负整数" }
        }
        checkAbsPath(plan.base.imagePath, modelText(R.string.iv_image_path) { "基础镜像路径 (base.image_path)" }, errors)
        checkAbsPath(plan.base.mountPoint, modelText(R.string.iv_image_mount) { "基础镜像挂载点 (base.mount_point)" }, errors, forbidComma = true)
        if (plan.base.expectedMd5.isNotBlank() && !md5Pattern.matches(plan.base.expectedMd5.trim())) {
            errors += modelText(R.string.iv_md5) { "expected_md5 须为 32 位十六进制字符串或留空" }
        }
        checkAbsPath(plan.mounts.mntinfo, modelText(R.string.iv_mountinfo_path) { "mountinfo 表路径" }, errors, forbidComma = true)
        if (plan.mounts.instances.any { it.useServelist } || plan.mounts.servelist.isNotBlank()) {
            checkAbsPath(plan.mounts.servelist, modelText(R.string.iv_servelist_path) { "servelist 路径" }, errors, forbidComma = true)
        }
        if (plan.mounts.replaceApkBind && !plan.mounts.mergeDataStorage) {
            errors += modelText(R.string.iv_apps_root) { "内核动态透传 /data/app 需要先启用单根模式（合并 /data 和 /storage）" }
        }
        if (plan.mounts.replaceSystemPassthrough && !plan.mounts.mergeDataStorage) {
            errors += modelText(R.string.iv_system_root) { "内核透传 /linkerconfig、/data/fonts、/apex 需要先启用单根模式（合并 /data 和 /storage）" }
        }
        if (plan.mounts.ptHides.size > 64) {
            errors += modelText(R.string.iv_hide_limit) { "透传隐藏路径 (pt_hides) 最多支持 64 项" }
        }
        if (plan.mounts.ptHides.isNotEmpty() && !plan.mounts.replaceSystemPassthrough) {
            errors += modelText(R.string.iv_hide_requires) { "使用 pt_hides 路径隐藏需要先启用内核系统透传 (replace_system_passthrough)" }
        }
        val ptRoots = PlanScriptBuilder.systemPassthroughRoots(plan.mounts.liveBinds)
        for (hide in plan.mounts.ptHides) {
            checkAbsPath(hide, modelText(R.string.iv_hidden_path) { "透传隐藏路径 (pt_hides)" }, errors, forbidComma = true)
            if ("//" in hide || hide.split('/').any { it == "." || it == ".." }) {
                errors += modelText(R.string.iv_hidden_invalid, hide) { "透传隐藏路径包含空段、. 或 ..：$hide" }
            }
            if (ptRoots.none { root -> hide.startsWith("$root/") }) {
                errors += modelText(R.string.iv_hidden_root, hide) { "透传隐藏路径必须位于已启用的透传根目录下：$hide" }
            }
        }
        if (plan.mounts.bootId.isNotBlank()) {
            val cleanBootId = plan.mounts.bootId.trim().lowercase()
            if (!uuidPattern.matches(cleanBootId)) {
                errors += modelText(R.string.iv_boot_format) { "boot_id 须为标准 UUID（xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx）" }
            }
            if (!plan.mounts.replaceSystemPassthrough || "/dev" !in ptRoots) {
                errors += modelText(R.string.iv_boot_dev) { "启用单源 boot_id 需要先启用内核系统透传并包含 /dev，以确保 /dev/ashmem<boot_id> 联动生效" }
            }
            if (plan.mounts.overrides.any { it.targetPath == "/proc/sys/kernel/random/boot_id" }) {
                errors += modelText(R.string.iv_boot_conflict) { "已启用内核单源 boot_id，请移除静态文件覆写中的 /proc/sys/kernel/random/boot_id 以免冲突" }
            }
        }
        if (plan.mounts.dyn.enabled) {
            val d = plan.mounts.dyn
            if (!plan.mounts.mergeProcSys) {
                errors += modelText(R.string.iv_dyn_root) { "启用动态文件偏置 (dyn) 需要先将 /proc 和 /sys 合入根实例" }
            }
            if (d.memTotalMb !in 0..262144) {
                errors += modelText(R.string.iv_dyn_memory) { "动态内存总量 (dyn_mem_mb) 须在 0–262144 MiB 之间" }
            }
            if (d.battCap !in 0..100) {
                errors += modelText(R.string.iv_dyn_battery) { "动态电量目标 (dyn_batt_cap) 须在 0–100 之间（0 表示不覆写）" }
            }
            if (d.gpuBias !in 0..100) {
                errors += modelText(R.string.iv_dyn_gpu) { "GPU 负载偏置 (dyn_gpu_bias) 须在 0–100 之间" }
            }
        }
        if (plan.mounts.space.enabled) {
            val s = plan.mounts.space
            if (!plan.mounts.mergeDataStorage) {
                errors += modelText(R.string.iv_space_root) { "启用虚拟存储池 (space) 需要先启用单根模式（合并 /data 和 /storage）" }
            }
            if (s.totalMb !in 1..16777216) {
                errors += modelText(R.string.iv_space_size) { "虚拟存储池总容量 (space_mb) 须在 1–16777216 MiB 之间" }
            }
            if (s.baseMb !in 0..16777216) {
                errors += modelText(R.string.iv_space_used) { "虚拟存储池基础已用 (space_base_mb) 须在 0–16777216 MiB 之间" }
            }
            if (s.rsvMb !in 0..1048576) {
                errors += modelText(R.string.iv_space_reserved) { "虚拟存储池保留空间 (space_rsv_mb) 须在 0–1048576 MiB 之间" }
            }
            if (s.baseMb > s.totalMb) {
                errors += modelText(R.string.iv_used_exceeds) { "虚拟存储池基础已用 (space_base_mb) 不能超过总容量 (space_mb)" }
            }
            if (s.rsvMb > s.totalMb) {
                errors += modelText(R.string.iv_reserved_exceeds) { "虚拟存储池保留空间 (space_rsv_mb) 不能超过总容量 (space_mb)" }
            }
        }
        if (plan.mounts.mergeDataStorage) {
            if (!plan.mounts.mergeStatic || !plan.mounts.mergeProcSys) {
                errors += modelText(R.string.iv_merge_first) { "合并 /data 和 /storage 前需先合并静态分区及 /proc、/sys" }
            }
            val remaining = plan.mounts.physicalInstances.associate { it.scope to it.targetSubpath }
            if (remaining != mapOf("/" to "")) {
                errors += modelText(R.string.iv_root_only) { "单根模式要求仅保留根 / 一个挂载点" }
            }
        } else if (plan.mounts.mergeProcSys) {
            if (!plan.mounts.mergeStatic) errors += modelText(R.string.iv_merge_static) { "合并 /proc 和 /sys 前需先合并静态分区" }
            val remaining = plan.mounts.physicalInstances.associate { it.scope to it.targetSubpath }
            if (remaining != mapOf("/" to "", "/data" to "/data", "/storage" to "/storage")) {
                errors += modelText(R.string.iv_three_roots) { "三实例模式要求保留根、/data 和 /storage 三个挂载点" }
            }
        }
        if (plan.mounts.mergeStatic) {
            val instances = plan.mounts.instances
            if (instances.distinctBy { it.scope }.size != instances.size ||
                instances.distinctBy { it.targetSubpath }.size != instances.size) {
                errors += modelText(R.string.iv_unique_scopes) { "合并时各区域的 scope 和挂载目标必须唯一" }
            }
            for (scope in plan.mounts.mergedScopes) {
                val region = instances.singleOrNull { it.scope == scope }
                val live = if (scope == "/proc") "/mnt/.rp" else scope
                if (region == null || region.targetSubpath != scope || region.live != live) {
                    errors += modelText(R.string.iv_merge_target, scope, scope, live) { "合并 $scope 要求目标为 $scope，live 为 $live" }
                } else if (':' in region.nodes) {
                    errors += modelText(R.string.iv_nodes_colon, scope) { "$scope 的节点表路径不能含冒号" }
                }
            }
        }
        if (plan.mounts.instances.isEmpty()) {
            errors += modelText(R.string.iv_instance_required) { "至少需要配置 1 个 isolview 挂载实例（需包含根 / 实例）" }
        } else {
            val rootCount = plan.mounts.instances.count { it.scope == "/" && it.targetSubpath.isEmpty() }
            if (rootCount != 1) {
                errors += modelText(R.string.iv_one_root) { "instances 必须恰好包含 1 个根实例（scope=\"/\", target_subpath=\"\"）" }
            }
            for ((idx, inst) in plan.mounts.instances.withIndex()) {
                val label = modelText(R.string.iv_instance, idx + 1, inst.scope) { "实例 #${idx + 1} (${inst.scope})" }
                checkAbsPath(inst.scope, "$label scope", errors, forbidComma = true)
                if (inst.targetSubpath.isNotEmpty()) {
                    checkAbsPath(inst.targetSubpath, "$label target_subpath", errors)
                }
                if ((inst.targetSubpath in AssemblyPlanDefaults.partitionScopes || inst.targetSubpath == "/sys" ||
                    (plan.mounts.mergeProcSys && inst.targetSubpath == "/proc") ||
                    (plan.mounts.mergeDataStorage && (inst.targetSubpath == "/data" || inst.targetSubpath == "/storage"))) &&
                    plan.mounts.liveBinds.any { it.destination == inst.targetSubpath }) {
                    errors += modelText(R.string.iv_bind_conflict, label) { "$label 与同路径的活体绑定冲突，请移除重复挂载" }
                }
                checkAbsPath(inst.nodes, modelText(R.string.iv_node_table, label) { "$label nodes 表" }, errors, forbidComma = true)
                if (inst.live.isNotBlank()) {
                    checkAbsPath(inst.live, modelText(R.string.iv_live_path, label) { "$label live 路径" }, errors, forbidComma = true)
                }
            }
        }

        checkAbsPath(plan.delta.directory, modelText(R.string.iv_delta_dir) { "写层目录 (delta.dir)" }, errors, forbidComma = true)
        if (plan.delta.directory == "/" || plan.delta.directory.count { it == '/' } < 2) {
            errors += modelText(R.string.iv_delta_shallow) { "写层目录层级过浅，拒绝使用系统顶层目录" }
        }
        if (plan.delta.selinuxContext.isBlank() || plan.delta.selinuxContext.any { it.isWhitespace() }) {
            errors += modelText(R.string.iv_delta_label) { "delta.selinux_context 不能为空或包含空白字符" }
        }

        for ((idx, bind) in plan.mounts.liveBinds.withIndex()) {
            errors += validateBind(bind, plan.delta.directory, "live_binds #${idx + 1}")
        }

        val allowedFaces = setOf("data", "obb", "media")
        for (face in plan.mounts.storageFaces) {
            if (face !in allowedFaces) {
                errors += modelText(R.string.iv_unsupported_face, face) { "不支持的 target_storage_faces 项：$face（仅支持 data / obb / media）" }
            }
        }
        return errors
    }

    /** Additional strict check required before executing §3 Mount. */
    fun validateForMount(plan: AssemblyPlan): List<String> {
        val errors = validateForSave(plan).toMutableList()
        if (plan.policy.targets.isEmpty()) {
            errors += modelText(R.string.iv_no_targets) { "视图尚未选择任何目标应用 (target_packages 为空)" }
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
            errors += modelText(R.string.iv_absolute, label) { "$label 必须是以 / 开头的绝对路径" }
            return
        }
        if (unsafePathChars.any { it in path }) {
            errors += modelText(R.string.iv_control_chars, label) { "$label 包含非法控制字符" }
        }
        if (forbidComma && ',' in path) {
            errors += modelText(R.string.iv_comma, label) { "$label 不能包含逗号（mount -o 选项分隔符）" }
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
                "merge_static" to clean.mounts.mergeStatic,
                "merge_proc_sys" to clean.mounts.mergeProcSys,
                "merge_data_storage" to clean.mounts.mergeDataStorage,
                "replace_apk_bind" to clean.mounts.replaceApkBind,
                "replace_system_passthrough" to clean.mounts.replaceSystemPassthrough,
                "virtual_base_image" to clean.mounts.virtualBaseImage,
                "virtual_base_mount_point" to clean.mounts.virtualBaseMountPoint,
                "pt_hides" to clean.mounts.ptHides,
                "instances" to clean.mounts.instances.map { inst ->
                    linkedMapOf<String, Any?>(
                        "scope" to inst.scope,
                        "target_subpath" to inst.targetSubpath,
                        "nodes" to inst.nodes,
                        "live" to inst.live,
                        "use_servelist" to inst.useServelist,
                    ).apply {
                        if (inst.nodeEdits.isNotEmpty()) put("node_edits", inst.nodeEdits)
                        if (inst.addedNodes.isNotEmpty()) put("added_nodes", inst.addedNodes)
                        inst.nodeRecipe?.let { recipe ->
                            put("node_recipe", linkedMapOf(
                                "source" to recipe.source,
                                "source_sha256" to recipe.sourceHash,
                                "copy_sha256" to recipe.copyHash,
                                "rules_sha256" to recipe.rulesHash,
                                "rules" to recipe.rules.map { rule ->
                                    linkedMapOf("path" to rule.path, "values" to rule.values.mapKeys { it.key.toString() })
                                },
                            ))
                        }
                    }
                },
                "live_binds" to clean.mounts.liveBinds.map { bind ->
                    linkedMapOf<String, Any?>(
                        "mode" to bind.mode,
                        "src" to bind.source,
                        "dst" to bind.destination,
                    )
                },
                "target_storage_faces" to clean.mounts.storageFaces,
                "overrides" to clean.mounts.overrides.map { ov ->
                    linkedMapOf<String, Any?>(
                        "target_path" to ov.targetPath,
                        "source_path" to ov.sourcePath,
                    )
                },
                "boot_id" to clean.mounts.bootId,
                "dyn" to linkedMapOf<String, Any?>(
                    "enabled" to clean.mounts.dyn.enabled,
                    "mem_total_mb" to clean.mounts.dyn.memTotalMb,
                    "uptime_off_sec" to clean.mounts.dyn.uptimeOffSec,
                    "batt_cap" to clean.mounts.dyn.battCap,
                    "temp_off_mc" to clean.mounts.dyn.tempOffMc,
                    "gpu_bias" to clean.mounts.dyn.gpuBias,
                ),
                "space" to linkedMapOf<String, Any?>(
                    "enabled" to clean.mounts.space.enabled,
                    "total_mb" to clean.mounts.space.totalMb,
                    "base_mb" to clean.mounts.space.baseMb,
                    "rsv_mb" to clean.mounts.space.rsvMb,
                    "enforce" to clean.mounts.space.enforce,
                    "clamp_phys" to clean.mounts.space.clampPhys,
                ),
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
                modelText(R.string.iv_runtime_json, found.sorted().joinToString(", ")) { "视图 JSON 包含禁止持久化的运行态字段：${found.sorted().joinToString(", ")}" }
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
                targets = policy.arr("target_packages").map { PlanTarget(it as? String ?: error(modelText(R.string.iv_package_string) { "target_packages 项须为字符串" })) },
                baselinePath = policy.str("baseline_path"),
                uts = PlanUts(
                    enabled = uts?.optBool("enabled", false) ?: false,
                    release = uts?.optStr("release", "") ?: "",
                    version = uts?.optStr("version", "") ?: "",
                ),
                projectIds = policy.optArr("proj_hide_ids").map {
                    (it as? Number)?.toLong() ?: error(modelText(R.string.iv_project_int) { "proj_hide_ids 项须为整数" })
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
                mergeStatic = mounts.optBool("merge_static", false),
                mergeProcSys = mounts.optBool("merge_proc_sys", false),
                mergeDataStorage = mounts.optBool("merge_data_storage", false),
                replaceApkBind = mounts.optBool("replace_apk_bind", false),
                replaceSystemPassthrough = mounts.optBool("replace_system_passthrough", false),
                virtualBaseImage = mounts.optStr("virtual_base_image", ""),
                virtualBaseMountPoint = mounts.optStr("virtual_base_mount_point", ""),
                ptHides = mounts.optArr("pt_hides").map { it as? String ?: error(modelText(R.string.iv_hidden_string) { "pt_hides 项须为字符串" }) },
                instances = mounts.arr("instances").map { item ->
                    val o = item.asObj("instances[]")
                    PlanInstance(
                        scope = o.str("scope"),
                        targetSubpath = o.optStr("target_subpath", ""),
                        nodes = o.str("nodes"),
                        live = o.optStr("live", ""),
                        useServelist = o.optBool("use_servelist", false),
                        nodeEdits = o.optArr("node_edits").map { it as? String ?: error(modelText(R.string.iv_node_invalid) { "无效的节点路径" }) },
                        nodeRecipe = o.optObj("node_recipe")?.let { recipe ->
                            NodeRecipe(
                                recipe.str("source"), recipe.optStr("source_sha256", ""),
                                recipe.optStr("copy_sha256", ""), recipe.optStr("rules_sha256", ""),
                                recipe.arr("rules").map { entry ->
                                    val rule = entry.asObj("rules[]")
                                    NodeRule(rule.str("path"), rule.obj("values").map { (k, v) ->
                                        k.toInt() to (v as? String ?: error(modelText(R.string.iv_node_attr) { "无效节点属性" }))
                                    }.toMap())
                                },
                            )
                        },
                        addedNodes = o.optArr("added_nodes").map { it as? String ?: error(modelText(R.string.iv_node_new_invalid) { "无效的新增节点路径" }) },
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
                    it as? String ?: error(modelText(R.string.iv_face_string) { "target_storage_faces 项须为字符串" })
                }.ifEmpty { AssemblyPlanDefaults.standardStorageFaces() },
                overrides = mounts.optArr("overrides").map { item ->
                    val o = item.asObj("overrides[]")
                    FileOverride(
                        targetPath = o.str("target_path"),
                        sourcePath = o.str("source_path"),
                    )
                },
                bootId = mounts.optStr("boot_id", ""),
                dyn = mounts.optObj("dyn")?.let { d ->
                    PlanDynConfig(
                        enabled = d.optBool("enabled", false),
                        memTotalMb = d.optInt("mem_total_mb", 0),
                        uptimeOffSec = d.optInt("uptime_off_sec", 0),
                        battCap = d.optInt("batt_cap", 0),
                        tempOffMc = d.optInt("temp_off_mc", 0),
                        gpuBias = d.optInt("gpu_bias", 0),
                    )
                } ?: PlanDynConfig(),
                space = mounts.optObj("space")?.let { s ->
                    PlanSpaceConfig(
                        enabled = s.optBool("enabled", false),
                        totalMb = s.optInt("total_mb", 0),
                        baseMb = s.optInt("base_mb", 0),
                        rsvMb = s.optInt("rsv_mb", 128),
                        enforce = s.optBool("enforce", false),
                        clampPhys = s.optBool("clamp_phys", false),
                    )
                } ?: PlanSpaceConfig(),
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
        this as? Map<String, Any?> ?: throw IllegalArgumentException(modelText(R.string.iv_json_object, context) { "$context 须为 JSON 对象" })

    private fun Map<String, Any?>.obj(key: String): Map<String, Any?> =
        this[key].asObj(key)

    @Suppress("UNCHECKED_CAST")
    private fun Map<String, Any?>.optObj(key: String): Map<String, Any?>? =
        this[key] as? Map<String, Any?>

    private fun Map<String, Any?>.arr(key: String): List<Any?> =
        this[key] as? List<Any?> ?: throw IllegalArgumentException(modelText(R.string.iv_array_missing, key) { "缺少数组字段：$key" })

    private fun Map<String, Any?>.optArr(key: String): List<Any?> =
        (this[key] as? List<Any?>).orEmpty()

    private fun Map<String, Any?>.str(key: String): String =
        this[key] as? String ?: throw IllegalArgumentException(modelText(R.string.iv_string_missing, key) { "缺少字符串字段：$key" })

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
        val seeded = AssemblyPlanDefaults.createStandard()
        save(seeded)
        setSelectedId(seeded.id)
        return listOf(seeded)
    }

    fun save(plan: AssemblyPlan): AssemblyPlan {
        val normalized = plan.normalized().copy(
            updatedAt = plan.updatedAt.ifBlank { AssemblyPlanDefaults.currentTimestamp() },
        )
        require(AssemblyPlanIds.isValid(normalized.id)) { modelText(R.string.iv_id_invalid, normalized.id) { "非法视图 ID：${normalized.id}" } }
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
        require(AssemblyPlanIds.isValid(id)) { modelText(R.string.iv_id_invalid, id) { "非法视图 ID：$id" } }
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
        require(parser.isAtEnd()) { modelText(R.string.iv_trailing_json) { "JSON 尾部存在多余字符" } }
        @Suppress("UNCHECKED_CAST")
        return value as? Map<String, Any?> ?: throw IllegalArgumentException(modelText(R.string.iv_json_root) { "根节点必须是 JSON 对象" })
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
            require(pos < src.length) { modelText(R.string.iv_json_end) { "JSON 意外结束" } }
            return when (src[pos]) {
                '{' -> parseObj()
                '[' -> parseArr()
                '"' -> parseStr()
                't' -> { expectLiteral("true"); true }
                'f' -> { expectLiteral("false"); false }
                'n' -> { expectLiteral("null"); null }
                '-', in '0'..'9' -> parseNum()
                else -> throw IllegalArgumentException(modelText(R.string.iv_json_character, pos, src[pos]) { "位置 $pos 遇到非法字符 '${src[pos]}'" })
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
                require(pos < src.length && src[pos] == '"') { modelText(R.string.iv_json_key, pos) { "位置 $pos 期望对象键名字符串" } }
                val key = parseStr()
                skipWhitespace()
                require(pos < src.length && src[pos] == ':') { modelText(R.string.iv_json_colon, pos) { "位置 $pos 期望 ':'" } }
                pos++
                map[key] = parseValue()
                skipWhitespace()
                require(pos < src.length) { modelText(R.string.iv_json_unclosed) { "JSON 对象未闭合" } }
                when (src[pos]) {
                    ',' -> pos++
                    '}' -> { pos++; return map }
                    else -> throw IllegalArgumentException(modelText(R.string.iv_json_brace, pos) { "位置 $pos 期望 ',' 或 '}'" })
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
                require(pos < src.length) { modelText(R.string.iv_array_unclosed) { "JSON 数组未闭合" } }
                when (src[pos]) {
                    ',' -> pos++
                    ']' -> { pos++; return list }
                    else -> throw IllegalArgumentException(modelText(R.string.iv_json_bracket, pos) { "位置 $pos 期望 ',' 或 ']'" })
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
                        require(pos < src.length) { modelText(R.string.iv_escape_end) { "字符串转义意外结束" } }
                        when (val esc = src[pos++]) {
                            '"', '\\', '/' -> sb.append(esc)
                            'b' -> sb.append('\b')
                            'f' -> sb.append('\u000C')
                            'n' -> sb.append('\n')
                            'r' -> sb.append('\r')
                            't' -> sb.append('\t')
                            'u' -> {
                                require(pos + 4 <= src.length) { modelText(R.string.iv_unicode) { "非法 Unicode 转义" } }
                                val hex = src.substring(pos, pos + 4)
                                pos += 4
                                sb.append(hex.toInt(16).toChar())
                            }
                            else -> throw IllegalArgumentException(modelText(R.string.iv_escape, esc) { "非法转义字符 \\$esc" })
                        }
                    }
                    else -> sb.append(ch)
                }
            }
            throw IllegalArgumentException(modelText(R.string.iv_string_end) { "JSON 字符串未闭合" })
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
                token.toDoubleOrNull() ?: throw IllegalArgumentException(modelText(R.string.iv_number, token) { "非法数字：$token" })
            } else {
                token.toLongOrNull() ?: throw IllegalArgumentException(modelText(R.string.iv_integer, token) { "非法整数：$token" })
            }
        }

        private fun expectLiteral(lit: String) {
            require(src.startsWith(lit, pos)) { modelText(R.string.iv_expected, pos, lit) { "位置 $pos 期望 $lit" } }
            pos += lit.length
        }
    }
}

internal fun AssemblyPlan.duplicateAs(newId: String): AssemblyPlan = copy(
    id = newId,
    name = modelText(R.string.iv_copy, name) { "$name (副本)" },
    policy = policy.copy(targets = emptyList()),
    delta = delta.copy(directory = AssemblyPlanDefaults.defaultDeltaDir(newId)),
)

internal fun validateOwnership(
    plan: AssemblyPlan,
    plans: List<AssemblyPlan>,
    uids: Map<String, Long>,
    owners: Map<Long, String>,
) {
    val others = plans.filterNot { it.id == plan.id }
    for (other in others) {
        require(!AssemblyPlanValidator.pathsOverlap(plan.delta.directory, other.delta.directory)) {
            modelText(R.string.iv_delta_overlap, other.name) { "写层与视图「${other.name}」重叠，请选择独立目录" }
        }
    }
    for (target in plan.policy.targets) {
        val uid = uids[target.packageName]
        val owner = uid?.let(owners::get)
        require(owner == null || owner == plan.id) { modelText(R.string.iv_uid_owner, uid, owner) { "UID $uid 已归属 $owner" } }
        require(others.none { target in it.policy.targets }) { modelText(R.string.iv_package_owner, target.packageName) { "应用 ${target.packageName} 已归属其他视图" } }
    }
}
