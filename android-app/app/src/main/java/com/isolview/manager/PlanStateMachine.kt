// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

internal enum class PlanStateCode {
    UNMOUNTED,
    MOUNTED_MATCHED,
    MOUNTED_DRIFT,
    UNAVAILABLE,
}

internal data class PlanDriftItem(
    val category: String,
    val detail: String,
)

internal data class ResolvedTargetPackage(
    val packageName: String,
    val uid: Long?,
    val boundViewInodes: Set<Long>,
) {
    val installed: Boolean get() = uid != null
    fun isBoundTo(inode: Long): Boolean = inode in boundViewInodes
}

internal sealed interface PlanRuntimeEvaluation {
    val targets: List<ResolvedTargetPackage>

    data class Loading(
        override val targets: List<ResolvedTargetPackage> = emptyList(),
    ) : PlanRuntimeEvaluation

    data class Unavailable(
        val reason: String,
        override val targets: List<ResolvedTargetPackage> = emptyList(),
    ) : PlanRuntimeEvaluation {
        val code: PlanStateCode get() = PlanStateCode.UNAVAILABLE
    }

    data class Unmounted(
        override val targets: List<ResolvedTargetPackage>,
        val residualConfigTargets: Int = 0,
    ) : PlanRuntimeEvaluation {
        val code: PlanStateCode get() = PlanStateCode.UNMOUNTED
    }

    data class MountedMatched(
        val viewInode: Long,
        val instanceCount: Int,
        val totalPlannedInstances: Int,
        val activeTargetCount: Int,
        val totalPlannedTargets: Int,
        override val targets: List<ResolvedTargetPackage>,
    ) : PlanRuntimeEvaluation {
        val code: PlanStateCode get() = PlanStateCode.MOUNTED_MATCHED
    }

    data class MountedDrift(
        val candidateViewInode: Long?,
        val totalActiveViews: Int,
        val drifts: List<PlanDriftItem>,
        override val targets: List<ResolvedTargetPackage>,
    ) : PlanRuntimeEvaluation {
        val code: PlanStateCode get() = PlanStateCode.MOUNTED_DRIFT
    }
}

/**
 * Pure deterministic §5 State Machine:
 * Evaluates `/proc/isolation/status` (including 6-column `I` rows:
 * `scope, base.mount_point, delta.dir, nodes, live, use_servelist ? servelist : ""`)
 * plus host runtime facts against the currently selected [AssemblyPlan].
 */
internal object PlanStateMachine {
    private data class InstanceTuple(
        val scope: String,
        val base: String,
        val delta: String,
        val nodes: String,
        val live: String,
        val servelist: String,
    ) : Comparable<InstanceTuple> {
        override fun compareTo(other: InstanceTuple): Int = compareValuesBy(
            this,
            other,
            InstanceTuple::scope,
            InstanceTuple::base,
            InstanceTuple::delta,
            InstanceTuple::nodes,
            InstanceTuple::live,
            InstanceTuple::servelist,
        )
    }

    fun evaluate(
        plan: AssemblyPlan,
        snapshot: DeviceSnapshot?,
        fallbackPackageUids: Map<String, Long> = emptyMap(),
    ): PlanRuntimeEvaluation {
        val cleanPlan = plan.normalized()
        if (snapshot == null) {
            val initialTargets = cleanPlan.policy.targets.map { target ->
                ResolvedTargetPackage(target.packageName, fallbackPackageUids[target.packageName], emptySet())
            }
            return PlanRuntimeEvaluation.Loading(initialTargets)
        }

        val devicePkgUids = (snapshot.packageUids as? DeviceRead.Available)?.data.orEmpty()
        val mergedPkgUids = LinkedHashMap<String, Long>(fallbackPackageUids.size + devicePkgUids.size).apply {
            putAll(fallbackPackageUids)
            putAll(devicePkgUids)
        }

        return when (val statusRead = snapshot.status) {
            is DeviceRead.Unavailable -> {
                val targets = cleanPlan.policy.targets.map { target ->
                    ResolvedTargetPackage(target.packageName, mergedPkgUids[target.packageName], emptySet())
                }
                PlanRuntimeEvaluation.Unavailable(
                    reason = statusRead.reason,
                    targets = targets,
                )
            }
            is DeviceRead.Available -> if (snapshot.namedViews != null) {
                evaluateNamed(cleanPlan, snapshot, statusRead.data, mergedPkgUids)
            } else evaluateStatus(
                plan = cleanPlan,
                status = statusRead.data,
                pkgUids = mergedPkgUids,
                hostFacts = snapshot.hostFacts,
            )
        }
    }

    private fun evaluateNamed(
        plan: AssemblyPlan,
        snapshot: DeviceSnapshot,
        status: IsolationStatus,
        uids: Map<String, Long>,
    ): PlanRuntimeEvaluation {
        val definition = snapshot.namedViews?.get(plan.id)
        val inode = snapshot.holders[plan.id]
        val targets = plan.policy.targets.map { ResolvedTargetPackage(it.packageName, uids[it.packageName], emptySet()) }
        if (definition == null && inode == null) {
            val occupied = status.instancesByView.values.flatten().any {
                AssemblyPlanValidator.pathsOverlap(it.delta, plan.delta.directory)
            }
            return if (occupied) {
                PlanRuntimeEvaluation.Unavailable(modelText(R.string.iv_delta_busy) { "写层已被其他视图或旧版装配占用，请先核对运行状态" }, targets)
            } else PlanRuntimeEvaluation.Unmounted(targets)
        }
        val view = status.views.singleOrNull { it.namespaceInode == inode }
        if (definition == null || view == null) {
            return PlanRuntimeEvaluation.MountedDrift(
                inode, status.views.size,
                listOf(PlanDriftItem(modelText(R.string.iv_mount_record) { "装配记录" }, modelText(R.string.iv_holder_record) { "未能同时核实视图定义和持有进程，已阻止重复装配" })),
                targets,
            )
        }
        val bindings = status.bindings.filter { it.view.namespaceInode == inode }
        // Named instances inherit the shared service list. Global policy fields
        // belong to the legacy deployment and cannot identify this runtime.
        val hasList = plan.mounts.instances.any { it.useServelist } || plan.mounts.overrides.isNotEmpty()
        val effective = plan.copy(mounts = plan.mounts.copy(
            instances = plan.mounts.instances.map { it.copy(useServelist = hasList) },
        ))
        val local = status.copy(
            views = listOf(view),
            bindings = bindings,
            configTargets = definition.apps,
            instancesByView = status.instancesByView.filterKeys { it == inode },
        )
        val facts = snapshot.hostFacts.copy(baseBackingFiles = snapshot.viewBaseFiles[inode].orEmpty())
        val result = evaluateStatus(effective, local, uids, facts, named = true)
        val issues = mutableListOf<PlanDriftItem>()
        if (snapshot.mountedBaselines[plan.id] != plan.mounts.mntinfo) {
            issues += PlanDriftItem(modelText(R.string.iv_view_table) { "视图挂载表" }, modelText(R.string.iv_table_changed) { "挂载表路径已更改或无法核实，请解除装配后重新装配" })
        }
        if (definition.delta != plan.delta.directory || definition.base != plan.base.mountPoint) {
            issues += PlanDriftItem(modelText(R.string.iv_view_definition) { "视图定义" }, modelText(R.string.iv_paths_differ) { "运行中的基础目录或写层与本地方案不一致" })
        }
        if (view.mountRefs != plan.mounts.physicalInstances.size.toLong() || definition.refs.toLong() != view.mountRefs + 1L) {
            issues += PlanDriftItem(modelText(R.string.iv_mount_refs) { "挂载引用" }, modelText(R.string.iv_reference_count) { "实例数量与视图引用不一致，请刷新后重试" })
        }
        if (issues.isEmpty()) return result
        return PlanRuntimeEvaluation.MountedDrift(
            inode, status.views.size,
            issues + (result as? PlanRuntimeEvaluation.MountedDrift)?.drifts.orEmpty(), result.targets,
        )
    }

    // #134 links named UIDs directly to the mount-backed runtime.
    // Only legacy single-target resolution requires an explicit registration.
    private fun IsolationView.activeFor(named: Boolean) = if (named) mountRefs > 0 else registered

    private fun evaluateStatus(
        plan: AssemblyPlan,
        status: IsolationStatus,
        pkgUids: Map<String, Long>,
        hostFacts: HostRuntimeFacts,
        named: Boolean = false,
    ): PlanRuntimeEvaluation {
        val boundInodesByUid: Map<Long, Set<Long>> = status.bindings
            .filter { it.view.activeFor(named) }
            .groupBy({ it.uid }, { it.view.namespaceInode })
            .mapValues { (_, inodes) -> inodes.toSet() }

        val resolvedTargets = plan.policy.targets.map { target ->
            val uid = pkgUids[target.packageName]
            ResolvedTargetPackage(
                packageName = target.packageName,
                uid = uid,
                boundViewInodes = uid?.let { boundInodesByUid[it] }.orEmpty(),
            )
        }

        if (status.views.isEmpty()) {
            return PlanRuntimeEvaluation.Unmounted(
                targets = resolvedTargets,
                residualConfigTargets = status.configTargets,
            )
        }

        val expectedInstances6 = expectedInstances(plan)
        val expectedUids = resolvedTargets.mapNotNull { it.uid }.toSet()
        val missingPackages = resolvedTargets.filter { it.uid == null }.map { it.packageName }
        val registeredViews = status.views.filter { it.activeFor(named) }

        val utsMatches = named || if (plan.policy.uts.enabled) {
            status.utsAvailable &&
                status.utsRelease == plan.policy.uts.release &&
                status.utsVersion == plan.policy.uts.version
        } else {
            !status.utsAvailable
        }
        val projMatches = named || status.projectIds.toSet() == plan.policy.projectIds.toSet()

        // Host runtime checks (evaluated only when host facts were sampled for that path/view)
        val expectedBaseMp = normalizePosixPath(plan.base.mountPoint)
        val expectedBaseImg = normalizePosixPath(plan.base.imagePath)
        val actualBackingImg = hostFacts.baseBackingFiles[expectedBaseMp]
        val baseImgMatches = actualBackingImg == null || actualBackingImg == expectedBaseImg

        val expectedDelta = normalizePosixPath(plan.delta.directory)
        val actualDeltaCtx = hostFacts.deltaSelinuxContexts[expectedDelta]
        val deltaCtxMatches = actualDeltaCtx == null || selinuxContextsMatch(actualDeltaCtx, plan.delta.selinuxContext)

        if (plan.policy.targets.isNotEmpty() &&
            missingPackages.isEmpty() &&
            expectedInstances6.isNotEmpty() &&
            utsMatches &&
            projMatches &&
            baseImgMatches &&
            deltaCtxMatches &&
            status.bindings.size == status.configTargets
        ) {
            for (view in registeredViews) {
                val rawRows = status.instancesByView[view.namespaceInode].orEmpty()
                val actualInstances = actualInstancesFor(rawRows)
                val boundToView = status.bindings
                    .filter { it.view.namespaceInode == view.namespaceInode && it.view.activeFor(named) }
                    .map { it.uid }
                    .toSet()
                val allBindingsLandOnView = status.bindings.all { it.view.namespaceInode == view.namespaceInode }
                val liveBindsMatch = checkViewLiveBinds(plan, hostFacts, view.namespaceInode).isEmpty()
                val rootOptsMatch = rootOptionDrifts(plan, rawRows).isEmpty()

                if (matchesRegions(plan, view, rawRows) && actualInstances == expectedInstances6 &&
                    boundToView == expectedUids &&
                    allBindingsLandOnView &&
                    liveBindsMatch &&
                    rootOptsMatch
                ) {
                    return PlanRuntimeEvaluation.MountedMatched(
                        viewInode = view.namespaceInode,
                        instanceCount = if (plan.mounts.mergeStatic) view.mountRefs.toInt() else actualInstances.size,
                        totalPlannedInstances = plan.mounts.physicalInstances.size,
                        activeTargetCount = resolvedTargets.size,
                        totalPlannedTargets = plan.policy.targets.size,
                        targets = resolvedTargets,
                    )
                }
            }
        }

        val candidate = chooseCandidateView(status, expectedInstances6, expectedUids)
        val drifts = buildDriftItems(
            plan = plan,
            status = status,
            candidate = candidate,
            named = named,
            expectedInstances6 = expectedInstances6,
            resolvedTargets = resolvedTargets,
            expectedUids = expectedUids,
            missingPackages = missingPackages,
            pkgUids = pkgUids,
            utsMatches = utsMatches,
            projMatches = projMatches,
            hostFacts = hostFacts,
        )

        return PlanRuntimeEvaluation.MountedDrift(
            candidateViewInode = candidate?.namespaceInode,
            totalActiveViews = status.views.size,
            drifts = drifts,
            targets = resolvedTargets,
        )
    }

    private fun selinuxContextsMatch(actual: String, expected: String): Boolean {
        val a = actual.trim()
        val e = expected.trim()
        if (a == e) return true
        // Compare SELinux type component (3rd colon-separated field) in case s0 formatting differs
        val aParts = a.split(':')
        val eParts = e.split(':')
        return aParts.size >= 3 && eParts.size >= 3 &&
            aParts[0] == eParts[0] && aParts[1] == eParts[1] && aParts[2] == eParts[2]
    }

    private fun checkViewLiveBinds(plan: AssemblyPlan, facts: HostRuntimeFacts, inode: Long): List<PlanDriftItem> {
        val mountedPoints = facts.viewMountPoints[inode] ?: return emptyList()
        val issues = mutableListOf<PlanDriftItem>()
        val expected = PlanScriptBuilder.effectiveLiveBinds(plan.mounts).mapTo(linkedSetOf()) { normalizePosixPath(it.destination) }
        val missingDsts = expected - mountedPoints
        if (missingDsts.isNotEmpty()) {
            issues += PlanDriftItem(
                category = modelText(R.string.iv_bind_missing) { "活体绑定缺失" },
                detail = modelText(R.string.iv_not_mounted, missingDsts.joinToString(", ")) { "视图内未挂载：${missingDsts.joinToString(", ")}" },
            )
        }
        val extras = facts.directViewMounts[inode].orEmpty() - expected
        if (extras.isNotEmpty()) {
            // Storage binds are optional when the package's source directory does not exist.
            // Selective /dev submounts are created when /dev is delegated via pt=/dev:dev+reval.
            val faces = plan.mounts.storageFaces.ifEmpty { AssemblyPlanDefaults.standardStorageFaces() }
            val automatic = faces.flatMap { face ->
                plan.policy.targets.map { "/storage/emulated/0/Android/$face/${it.packageName}" }
            }.toSet() + PlanScriptBuilder.selectiveDevSubDestinations(plan.mounts) + "/storage/emulated"
            val stale = extras - automatic
            if (stale.isNotEmpty()) {
                issues += PlanDriftItem(
                    category = modelText(R.string.iv_extra_live) { "多余的活体绑定" },
                    detail = modelText(R.string.iv_extra_paths, stale.sorted().joinToString(", ")) { "当前视图仍挂载了配置中没有的路径：${stale.sorted().joinToString(", ")}" },
                )
            }
        }
        val cleanDelta = normalizePosixPath(plan.delta.directory)
        val forbiddenRoots = buildList {
            addAll(AssemblyPlanValidator.ForbiddenLiveBindRoots)
            if (cleanDelta.startsWith("/") && cleanDelta != "/") add(cleanDelta)
        }.distinct()
        val forbiddenMounted = forbiddenRoots.filter { banned ->
            mountedPoints.any { mp -> mp == banned || mp.startsWith("$banned/") }
        }
        if (forbiddenMounted.isNotEmpty()) {
            issues += PlanDriftItem(
                category = modelText(R.string.iv_sensitive) { "敏感目录暴露" },
                detail = modelText(R.string.iv_forbidden, forbiddenMounted.joinToString(", ")) { "当前视图仍挂载了禁止暴露的敏感路径：${forbiddenMounted.joinToString(", ")}" },
            )
        }
        return issues
    }

    private fun expectedInstances(plan: AssemblyPlan) = plan.mounts.instances.map { inst ->
        val virtual = plan.mounts.virtualBaseImage.isNotBlank() &&
            plan.mounts.virtualBaseMountPoint.isNotBlank() &&
            inst.scope in listOf("/proc", "/sys") && inst in plan.mounts.rootRegions
        InstanceTuple(
            scope = normalizePosixPath(inst.scope),
            base = normalizePosixPath(if (virtual) plan.mounts.virtualBaseMountPoint else plan.base.mountPoint),
            delta = normalizePosixPath(plan.delta.directory),
            nodes = normalizePosixPath(inst.nodes),
            live = normalizePosixPath(inst.live),
            servelist = if (inst.useServelist) normalizePosixPath(plan.mounts.servelist) else "",
        )
    }.sorted()

    // App membership changes independently of the identity of the running view.
    fun runtimeInode(plan: AssemblyPlan, status: IsolationStatus): Long? {
        val expected = expectedInstances(plan.normalized())
        if (expected.isEmpty()) return null
        return status.views.singleOrNull { view ->
            if (!view.registered || view.mountRefs <= 0L) return@singleOrNull false
            val rows = status.instancesByView[view.namespaceInode].orEmpty()
            matchesRegions(plan, view, rows) &&
                actualInstancesFor(rows) == expected &&
                rootOptionDrifts(plan.normalized(), rows).isEmpty()
        }?.namespaceInode
    }

    private fun rootOptionDrifts(plan: AssemblyPlan, rawRows: List<IsolationMountInstance>): List<PlanDriftItem> {
        val root = rawRows.singleOrNull { normalizePosixPath(it.scope) == "/" } ?: return emptyList()
        val drifts = mutableListOf<PlanDriftItem>()
        val expectedBootId = plan.mounts.bootId
        if (root.bootId != expectedBootId) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_shared_boot) { "单源 boot_id" },
                detail = modelText(R.string.iv_actual_expected, root.bootId.ifEmpty { appText(R.string.iv_disabled) }, expectedBootId.ifEmpty { appText(R.string.iv_disabled) }) { "运行视图为 ${root.bootId.ifEmpty { "未启用" }}，本视图为 ${expectedBootId.ifEmpty { "未启用" }}" },
            )
        }
        val expectedDyn = plan.mounts.dyn.toStatusSpec()
        if (root.dynSpec != expectedDyn) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_dynamic) { "动态文件偏置 (dyn)" },
                detail = modelText(R.string.iv_actual_expected, root.dynSpec.ifEmpty { appText(R.string.iv_disabled) }, expectedDyn.ifEmpty { appText(R.string.iv_disabled) }) { "运行视图为 ${root.dynSpec.ifEmpty { "未启用" }}，本视图为 ${expectedDyn.ifEmpty { "未启用" }}" },
            )
        }
        val expectedSpace = plan.mounts.space.toStatusSpec()
        if (root.spaceSpec != expectedSpace) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_pool) { "虚拟存储池 (space)" },
                detail = modelText(R.string.iv_actual_expected, root.spaceSpec.ifEmpty { appText(R.string.iv_disabled) }, expectedSpace.ifEmpty { appText(R.string.iv_disabled) }) { "运行视图为 ${root.spaceSpec.ifEmpty { "未启用" }}，本视图为 ${expectedSpace.ifEmpty { "未启用" }}" },
            )
        }
        return drifts
    }

    private fun matchesRegions(plan: AssemblyPlan, view: IsolationView, rows: List<IsolationMountInstance>): Boolean {
        if (!plan.mounts.mergeStatic) return true
        val root = rows.singleOrNull { it.scope == "/" } ?: return false
        val merged = plan.mounts.mergedScopes + "/"
        return view.mountRefs == plan.mounts.physicalInstances.size.toLong() &&
            rows.map { it.device }.distinct().size.toLong() == view.mountRefs &&
            rows.all { (it.scope in merged) == (it.device == root.device) }
    }

    private fun actualInstancesFor(rows: List<IsolationMountInstance>): List<InstanceTuple> = rows.map { inst ->
        InstanceTuple(
            scope = normalizePosixPath(inst.scope),
            base = normalizePosixPath(inst.base),
            delta = normalizePosixPath(inst.delta),
            nodes = normalizePosixPath(inst.nodes),
            live = normalizePosixPath(inst.live),
            servelist = normalizePosixPath(inst.servelist),
        )
    }.sorted()

    private fun chooseCandidateView(
        status: IsolationStatus,
        expectedInstances6: List<InstanceTuple>,
        expectedUids: Set<Long>,
    ): IsolationView? {
        if (status.views.isEmpty()) return null
        val expectedScopes = expectedInstances6.map { it.scope }.toSet()
        return status.views.maxWithOrNull(
            compareBy<IsolationView> { it.registered }
                .thenBy { view ->
                    status.instancesByView[view.namespaceInode].orEmpty()
                        .count { normalizePosixPath(it.scope) in expectedScopes }
                }
                .thenBy { view ->
                    status.bindings.count { it.view.namespaceInode == view.namespaceInode && it.uid in expectedUids }
                }
                .thenBy { it.mountRefs },
        )
    }

    private fun buildDriftItems(
        plan: AssemblyPlan,
        status: IsolationStatus,
        candidate: IsolationView?,
        named: Boolean,
        expectedInstances6: List<InstanceTuple>,
        resolvedTargets: List<ResolvedTargetPackage>,
        expectedUids: Set<Long>,
        missingPackages: List<String>,
        pkgUids: Map<String, Long>,
        utsMatches: Boolean,
        projMatches: Boolean,
        hostFacts: HostRuntimeFacts,
    ): List<PlanDriftItem> {
        val drifts = mutableListOf<PlanDriftItem>()

        if (candidate == null || !candidate.activeFor(named)) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_view_registration) { "视图注册" },
                detail = modelText(R.string.iv_unregistered_only, status.views.size) { "内核当前仅有 ${status.views.size} 个未注册挂载视图，尚无已注册视图" },
            )
        } else {
            val rawRows = status.instancesByView[candidate.namespaceInode].orEmpty()
            if (!matchesRegions(plan, candidate, rawRows)) {
                drifts += PlanDriftItem(modelText(R.string.iv_merged_regions) { "合并区域" }, modelText(R.string.iv_regions_mismatch) { "区域归属或挂载引用与方案不一致" })
            }
            val actual = actualInstancesFor(rawRows)
            val expected = expectedInstances6
            if (actual != expected) {
                val actualBases = actual.map { it.base }.filter { it.isNotEmpty() }.distinct()
                val actualDeltas = actual.map { it.delta }.filter { it.isNotEmpty() }.distinct()
                val expectedBases = expected.map { it.base }.distinct()
                val expectedDelta = normalizePosixPath(plan.delta.directory)

                if (actualBases.isNotEmpty() && actualBases.toSet() != expectedBases.toSet()) {
                    drifts += PlanDriftItem(
                        category = modelText(R.string.iv_base_mount) { "基础镜像挂载点" },
                        detail = modelText(R.string.iv_actual_expected, actualBases.joinToString(", "), expectedBases.joinToString(", ")) { "运行视图为 ${actualBases.joinToString(", ")}，本视图为 ${expectedBases.joinToString(", ")}" },
                    )
                }
                if (actualDeltas.isNotEmpty() && actualDeltas != listOf(expectedDelta)) {
                    drifts += PlanDriftItem(
                        category = modelText(R.string.iv_delta_directory) { "写层目录 (delta)" },
                        detail = modelText(R.string.iv_actual_expected, actualDeltas.joinToString(", "), expectedDelta) { "运行视图为 ${actualDeltas.joinToString(", ")}，本视图为 $expectedDelta" },
                    )
                }
                val expectedScopes = expected.map { it.scope }
                val actualScopes = actual.map { it.scope }
                if (actualScopes != expectedScopes) {
                    drifts += PlanDriftItem(
                        category = modelText(R.string.iv_scope) { "挂载实例范围" },
                        detail = modelText(R.string.iv_scope_diff, actual.size, actualScopes, expected.size, expectedScopes) { "运行视图挂载 ${actual.size} 个 $actualScopes，本视图期望 ${expected.size} 个 $expectedScopes" },
                    )
                } else {
                    val actualByScope = actual.associateBy { it.scope }
                    for (exp in expected) {
                        val act = actualByScope[exp.scope] ?: continue
                        if (act.nodes != exp.nodes) {
                            drifts += PlanDriftItem(
                                category = modelText(R.string.iv_nodes_scope, exp.scope) { "节点表 (${exp.scope} nodes)" },
                                detail = modelText(R.string.iv_actual_expected, act.nodes.ifEmpty { "—" }, exp.nodes) { "运行视图为 ${act.nodes.ifEmpty { "—" }}，本视图为 ${exp.nodes}" },
                            )
                        }
                        if (act.live != exp.live) {
                            drifts += PlanDriftItem(
                                category = modelText(R.string.iv_live_scope, exp.scope) { "委托源 (${exp.scope} live)" },
                                detail = modelText(R.string.iv_actual_expected, act.live.ifEmpty { "—" }, exp.live.ifEmpty { "—" }) { "运行视图为 ${act.live.ifEmpty { "—" }}，本视图为 ${exp.live.ifEmpty { "—" }}" },
                            )
                        }
                        if (act.servelist != exp.servelist) {
                            drifts += PlanDriftItem(
                                category = modelText(R.string.iv_serve_scope, exp.scope) { "服务清单 (${exp.scope} servelist)" },
                                detail = modelText(R.string.iv_actual_expected, act.servelist.ifEmpty { appText(R.string.iv_disabled) }, exp.servelist.ifEmpty { appText(R.string.iv_disabled) }) { "运行视图为 ${act.servelist.ifEmpty { "未启用" }}，本视图为 ${exp.servelist.ifEmpty { "未启用" }}" },
                            )
                        }
                    }
                }
            }

            drifts += rootOptionDrifts(plan, rawRows)
            drifts += checkViewLiveBinds(plan, hostFacts, candidate.namespaceInode)
        }

        val expectedBaseMp = normalizePosixPath(plan.base.mountPoint)
        val expectedBaseImg = normalizePosixPath(plan.base.imagePath)
        val actualBackingImg = hostFacts.baseBackingFiles[expectedBaseMp]
        if (actualBackingImg != null && actualBackingImg != expectedBaseImg) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_base_image) { "基础镜像文件" },
                detail = modelText(R.string.iv_backing_image, expectedBaseMp, actualBackingImg, expectedBaseImg) { "当前 $expectedBaseMp 后端镜像为 $actualBackingImg，本视图期望 $expectedBaseImg" },
            )
        }

        val expectedDelta = normalizePosixPath(plan.delta.directory)
        val actualDeltaCtx = hostFacts.deltaSelinuxContexts[expectedDelta]
        if (actualDeltaCtx != null && !selinuxContextsMatch(actualDeltaCtx, plan.delta.selinuxContext)) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_delta_selinux) { "写层 SELinux" },
                detail = modelText(R.string.iv_context_diff, actualDeltaCtx, plan.delta.selinuxContext) { "真盘标签为 $actualDeltaCtx，本视图期望 ${plan.delta.selinuxContext}" },
            )
        }

        if (plan.policy.targets.isEmpty()) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_targets) { "目标应用" },
                detail = modelText(R.string.iv_empty_targets) { "本视图尚未配置任何目标应用包名" },
            )
        }
        if (missingPackages.isNotEmpty()) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_uninstalled) { "未安装目标" },
                detail = modelText(R.string.iv_packages_missing, missingPackages.joinToString(", ")) { "设备上未找到：${missingPackages.joinToString(", ")}" },
            )
        }

        val targetInode = candidate?.takeIf { it.activeFor(named) }?.namespaceInode
        val boundToCandidate = if (targetInode != null) {
            status.bindings
                .filter { it.view.namespaceInode == targetInode && it.view.activeFor(named) }
                .map { it.uid }
                .toSet()
        } else {
            emptySet()
        }

        val unboundExpectedPackages = resolvedTargets.filter { it.uid != null && it.uid !in boundToCandidate }
        if (unboundExpectedPackages.isNotEmpty()) {
            val labels = unboundExpectedPackages.joinToString(", ") { "${it.packageName} (UID ${it.uid})" }
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_unbound) { "目标未绑定" },
                detail = modelText(R.string.iv_inactive_targets, labels) { "尚未在当前视图生效：$labels" },
            )
        }

        val allBoundUids = status.bindings.map { it.uid }.toSet()
        val extraBoundUids = allBoundUids - expectedUids
        if (extraBoundUids.isNotEmpty()) {
            val pkgsByUid = pkgUids.entries.groupBy({ it.value }, { it.key })
            val labels = extraBoundUids.sorted().joinToString(", ") { uid ->
                val names = pkgsByUid[uid].orEmpty()
                if (names.isEmpty()) "UID $uid" else "${names.first()} (UID $uid)"
            }
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_extra_bind) { "多余绑定" },
                detail = modelText(R.string.iv_bound_other, labels) { "内核仍绑定非本视图目标：$labels" },
            )
        }

        if (targetInode != null && status.bindings.any { it.view.namespaceInode != targetInode }) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_cross_bind) { "跨视图绑定" },
                detail = modelText(R.string.iv_cross_uid) { "部分 UID 绑定到了其他视图 ns_inum" },
            )
        }

        if (status.configTargets != status.bindings.size) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_policy_pending) { "策略未落点" },
                detail = modelText(R.string.iv_target_diff, status.configTargets, status.bindings.size) { "内核策略目标数 cfg_targets=${status.configTargets}，实际落点 bind=${status.bindings.size}" },
            )
        }

        if (!utsMatches) {
            val actualDesc = if (status.utsAvailable) modelText(R.string.iv_enabled_release, status.utsRelease) { "已启用 (${status.utsRelease})" } else modelText(R.string.iv_disabled) { "未启用" }
            val expectedDesc = if (plan.policy.uts.enabled) modelText(R.string.iv_enable_release, plan.policy.uts.release) { "启用 (${plan.policy.uts.release})" } else modelText(R.string.iv_off) { "关闭" }
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_uts) { "UTS 伪装" },
                detail = modelText(R.string.iv_uts_diff, actualDesc, expectedDesc) { "内核当前$actualDesc，本视图期望$expectedDesc" },
            )
        }

        if (!projMatches) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_project_ids) { "隐藏项目 ID" },
                detail = modelText(R.string.iv_project_diff, status.projectIds.sorted(), plan.policy.projectIds.sorted()) { "内核当前 ${status.projectIds.sorted()}，本视图期望 ${plan.policy.projectIds.sorted()}" },
            )
        }

        if (drifts.isEmpty()) {
            drifts += PlanDriftItem(
                category = modelText(R.string.iv_runtime) { "运行态差异" },
                detail = modelText(R.string.iv_remount) { "当前运行视图与本视图参数不完全一致，请重新装配" },
            )
        }
        return drifts
    }
}
