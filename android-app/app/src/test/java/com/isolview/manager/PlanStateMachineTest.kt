// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.*
import org.junit.Test

class PlanStateMachineTest {
    private val plan = AssemblyPlanDefaults.createMtDefault("2026-12-12T10:30:00+08:00")
    private val pkgUids = mapOf(
        "bin.mt.plus.canary" to 10046L,
        "com.example.test.app.syscalldemo" to 10346L,
        "com.termux" to 10347L,
    )

    private val matchedStatusV2SixCol = """
        #ISOL_STATUS v3
        cfg_bytes 8081
        cfg_targets 3
        cfg_baseline 158
        uts_have 0
        uts_release${' '}
        uts_version${' '}
        views 1
        V 4026536894 1 4
        I 0:718 /storage	/mnt/base	/data/isolation/delta/mt_default	/data/local/tmp/cap/storage.mnt.fixed	/storage${'\t'}${'\t'}${'\t'}${'\t'}
        I 0:717 /proc	/mnt/base	/data/isolation/delta/mt_default	/data/local/tmp/cap/proc.mnt.slim.fixed	/mnt/.rp	/data/local/tmp/cap/serve_list.txt${'\t'}${'\t'}${'\t'}
        I 0:716 /data	/mnt/base	/data/isolation/delta/mt_default	/data/local/tmp/cap/data.mnt.fixed	/data${'\t'}${'\t'}${'\t'}${'\t'}
        I 0:715 /	/mnt/base	/data/isolation/delta/mt_default	/data/local/tmp/cap/root.mnt.fixed	/mnt/.live	/data/local/tmp/cap/serve_list.txt${'\t'}${'\t'}${'\t'}
        bind 3
        C 10046 4026536894 1 4
        C 10346 4026536894 1 4
        C 10347 4026536894 1 4
        proj 0
    """.trimIndent()

    private fun snapshotOf(
        statusText: String,
        packages: Map<String, Long> = pkgUids,
        facts: HostRuntimeFacts = HostRuntimeFacts(),
    ): DeviceSnapshot = DeviceSnapshot(
        status = DeviceRead.Available(IsolationProtocol.parseStatus(statusText)),
        config = DeviceRead.Available(IsolationProtocol.parseConfig("#BASELINE\n")),
        packageUids = DeviceRead.Available(packages),
        hostFacts = facts,
    )

    @Test
    fun runtimeAppSwitchesStillResolveAfterMembershipChanges() {
        val status = IsolationProtocol.parseStatus(matchedStatusV2SixCol)
        assertEquals(4026536894L, PlanStateMachine.runtimeInode(plan, status))
        val changed = status.copy(bindings = emptyList(), configTargets = 0)
        assertEquals(4026536894L, PlanStateMachine.runtimeInode(plan, changed))
        assertNull(PlanStateMachine.runtimeInode(plan, status.copy(views = emptyList())))
    }

    @Test
    fun runtimeAppSwitchesRejectUnrelatedInactiveOrAmbiguousViews() {
        val status = IsolationProtocol.parseStatus(matchedStatusV2SixCol)
        val view = status.views.single()
        val other = view.copy(namespaceInode = view.namespaceInode + 1)
        assertNull(PlanStateMachine.runtimeInode(plan.copy(delta = plan.delta.copy(directory = "/other")), status))
        assertNull(PlanStateMachine.runtimeInode(plan, status.copy(views = listOf(view.copy(registered = false)))))
        assertNull(PlanStateMachine.runtimeInode(plan, status.copy(views = listOf(view.copy(mountRefs = 0)))))
        assertNull(PlanStateMachine.runtimeInode(plan, status.copy(
            views = listOf(view, other),
            instancesByView = status.instancesByView + (other.namespaceInode to status.instancesByView.getValue(view.namespaceInode)),
        )))
    }

    @Test
    fun reportsUnmountedWhenViewsIsZeroEvenAfterReboot() {
        val statusText = """
            #ISOL_STATUS v3
            cfg_bytes 0
            cfg_targets 0
            cfg_baseline 0
            uts_have 0
            uts_release${' '}
            uts_version${' '}
            views 0
            bind 0
            proj 0
        """.trimIndent()

        val eval = PlanStateMachine.evaluate(plan, snapshotOf(statusText))
        assertTrue(eval is PlanRuntimeEvaluation.Unmounted)
        assertEquals(PlanStateCode.UNMOUNTED, (eval as PlanRuntimeEvaluation.Unmounted).code)
        assertEquals(3, eval.targets.size)
    }

    @Test
    fun reportsMountedMatchedForSixColumnInstancesAndMatchingHostFacts() {
        val facts = HostRuntimeFacts(
            baseBackingFiles = mapOf("/mnt/base" to "/data/local/tmp/base.erofs"),
            deltaSelinuxContexts = mapOf("/data/isolation/delta/mt_default" to "u:object_r:mt_delta_file:s0"),
            viewMountPoints = mapOf(
                4026536894L to plan.mounts.liveBinds.map { it.destination }.toSet() + setOf("/", "/data", "/proc", "/storage"),
            ),
        )
        val eval = PlanStateMachine.evaluate(plan, snapshotOf(matchedStatusV2SixCol, facts = facts))
        assertTrue("Expected MountedMatched but got $eval", eval is PlanRuntimeEvaluation.MountedMatched)
        val matched = eval as PlanRuntimeEvaluation.MountedMatched
        assertEquals(PlanStateCode.MOUNTED_MATCHED, matched.code)
        assertEquals(4026536894L, matched.viewInode)
        assertEquals(4, matched.instanceCount)
        assertEquals(3, matched.activeTargetCount)
    }

    @Test
    fun deletingBindDriftsUntilItsMountDisappears() {
        val inode = 4026536894L
        val path = "/storage/emulated/0/测试"
        val original = plan.copy(mounts = plan.mounts.copy(
            liveBinds = plan.mounts.liveBinds + LiveBind("bind", path, path),
        ))
        val sample = buildString {
            appendLine("VMNT\t$inode\t/storage/emulated\t13\t12\t0")
            appendLine("VMNT\t$inode\t$path\t14\t22\t0")
            appendLine("VMNT\t$inode\t/storage/emulated/0/Android/data/com.termux\t15\t22\t0")
            appendLine("VMNT\t$inode\t/storage\t22\t21\t1")
            appendLine("VMNT\t$inode\t/\t21\t1\t1")
            appendLine("VMNT\t$inode\t/sys/fs/selinux\t100\t99\t0")
            appendLine("VMNT\t$inode\t/data/app/~~abc/com.termux-test\t101\t98\t0")
            appendLine("VMNT\t42\t/other\t102\t22\t0")
            plan.mounts.liveBinds.forEachIndexed { i, bind ->
                appendLine("VMNT\t$inode\t${bind.destination}\t${30 + i}\t21\t0")
            }
        }
        fun snapshot(rows: String) = snapshotOf(matchedStatusV2SixCol, facts = RootDeviceSource.parseRuntimeFacts(rows))
        val mounted = snapshot(sample)
        assertTrue(PlanStateMachine.evaluate(original, mounted) is PlanRuntimeEvaluation.MountedMatched)
        val drift = PlanStateMachine.evaluate(plan, mounted) as PlanRuntimeEvaluation.MountedDrift
        assertEquals(path, drift.drifts.single { it.category == "多余的活体绑定" }.detail.substringAfter("："))
        val removed = snapshot(sample.lines().filterNot { it.contains(path) }.joinToString("\n"))
        assertTrue(PlanStateMachine.evaluate(plan, removed) is PlanRuntimeEvaluation.MountedMatched)
        assertTrue(PlanStateMachine.evaluate(original, removed) is PlanRuntimeEvaluation.MountedDrift)
    }

    @Test
    fun detectsSixColumnOptionDriftsAndHostRuntimeDrifts() {
        // 1. Changing nodes table path or toggling use_servelist triggers MOUNTED_DRIFT
        val changedNodesPlan = plan.copy(
            mounts = plan.mounts.copy(
                instances = plan.mounts.instances.map {
                    if (it.scope == "/proc") it.copy(nodes = "/data/local/tmp/cap/proc.mnt.full.fixed", useServelist = false) else it
                },
            ),
        )
        val evalNodes = PlanStateMachine.evaluate(changedNodesPlan, snapshotOf(matchedStatusV2SixCol))
        assertTrue(evalNodes is PlanRuntimeEvaluation.MountedDrift)
        val nodeDrifts = (evalNodes as PlanRuntimeEvaluation.MountedDrift).drifts
        assertTrue(nodeDrifts.any { it.category.contains("nodes") })
        assertTrue(nodeDrifts.any { it.category.contains("servelist") })

        // 2. Adding or removing target apps locally triggers MOUNTED_DRIFT
        val removedTarget = plan.copy(
            policy = plan.policy.copy(targets = plan.policy.targets.filterNot { it.packageName == "com.termux" }),
        )
        val evalRemoved = PlanStateMachine.evaluate(removedTarget, snapshotOf(matchedStatusV2SixCol))
        assertTrue(evalRemoved is PlanRuntimeEvaluation.MountedDrift)
        assertTrue((evalRemoved as PlanRuntimeEvaluation.MountedDrift).drifts.any {
            it.category == "多余绑定" && it.detail.contains("com.termux")
        })

        // 3. Host runtime detects missing live_bind or base.erofs backing file change
        val badFacts = HostRuntimeFacts(
            baseBackingFiles = mapOf("/mnt/base" to "/data/local/tmp/other_base.erofs"),
            viewMountPoints = mapOf(4026536894L to setOf("/", "/data", "/proc", "/storage")),
        )
        val evalHostDrift = PlanStateMachine.evaluate(plan, snapshotOf(matchedStatusV2SixCol, facts = badFacts))
        assertTrue(evalHostDrift is PlanRuntimeEvaluation.MountedDrift)
        val hostCategories = (evalHostDrift as PlanRuntimeEvaluation.MountedDrift).drifts.map { it.category }
        assertTrue("基础镜像文件" in hostCategories)
        assertTrue("活体绑定缺失" in hostCategories)
    }

    @Test
    fun reportsUnavailableWhenKernelStatusCannotBeRead() {
        val unavailable = DeviceSnapshot(
            status = DeviceRead.Unavailable("status：无法读取 /proc/isolation/status"),
            config = DeviceRead.Unavailable("config：不可读"),
            packageUids = DeviceRead.Unavailable("packages.list：不可读"),
        )
        val eval = PlanStateMachine.evaluate(plan, unavailable)
        assertTrue(eval is PlanRuntimeEvaluation.Unavailable)
        assertEquals(PlanStateCode.UNAVAILABLE, (eval as PlanRuntimeEvaluation.Unavailable).code)
    }

    @Test
    fun parsesCombinedSnapshotWithRuntimeFactsAndExactConfigBytes() {
        val rawConfig = "10046 4026536894\n#BASELINE\next4\t/dev/block/dm-10\t/\t/"
        val combined = buildString {
            append("@@SEC:STATUS@@\n")
            append(matchedStatusV2SixCol)
            append(".\n@@END:STATUS:0@@\n")
            append("@@SEC:CONFIG@@\n")
            append(rawConfig)
            append(".\n@@END:CONFIG:0@@\n")
            append("@@SEC:PKGS@@\n")
            append("bin.mt.plus.canary 10046\ncom.termux 10347\n")
            append("@@END:PKGS:0@@\n")
            append("@@SEC:RUNTIME@@\n")
            append("DCTX\t/data/isolation/delta/mt_default\tu:object_r:mt_delta_file:s0\n")
            append("BASE\t/mnt/base\t/data/local/tmp/base.erofs\n")
            append("VMNT\t4026536894\t/data/app\n")
            append("@@END:RUNTIME:0@@\n")
        }

        val parsed = RootDeviceSource.parseCombinedSnapshot(combined)
        assertTrue(parsed.status is DeviceRead.Available)
        assertEquals(rawConfig, (parsed.config as DeviceRead.Available).data.rawText)
        assertEquals("/data/local/tmp/base.erofs", parsed.hostFacts.baseBackingFiles["/mnt/base"])
        assertEquals("u:object_r:mt_delta_file:s0", parsed.hostFacts.deltaSelinuxContexts["/data/isolation/delta/mt_default"])
        assertEquals(setOf("/data/app"), parsed.hostFacts.viewMountPoints[4026536894L])
    }
}
