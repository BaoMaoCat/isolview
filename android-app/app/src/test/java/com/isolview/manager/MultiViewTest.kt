// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.*
import org.junit.Test

class MultiViewTest {
    private val a = AssemblyPlanDefaults.createMtDefault()
    private val b = a.duplicateAs("second")
    private val uids = a.policy.targets.mapIndexed { i, t -> t.packageName to 10000L + i }.toMap()
    private val ns = IsolationView(45, true, 4)
    private val other = IsolationView(46, true, 1)
    private val definition = NamedView(a.id, a.base.mountPoint, a.mounts.instances.first().nodes, a.delta.directory, 3, 5)
    private val status = IsolationStatus(
        0, 0, 0, true, "global", "", listOf(ns, other),
        uids.values.map { IsolationBinding(it, ns) } + IsolationBinding(20001, other), listOf(7),
        mapOf(45L to a.mounts.instances.map {
            IsolationMountInstance("0:1", it.scope, a.base.mountPoint, a.delta.directory,
                it.nodes, it.live, a.mounts.servelist)
        }),
    )
    private val snapshot = DeviceSnapshot(
        DeviceRead.Available(status), DeviceRead.Available(IsolationProtocol.parseConfig("#BASELINE\n")),
        DeviceRead.Available(uids), namedViews = mapOf(a.id to definition),
        holders = mapOf(a.id to 45L), mountedBaselines = mapOf(a.id to a.mounts.mntinfo),
    )

    @Test fun unrelatedViewsAndGlobalPolicyDoNotCauseDrift() {
        val match = PlanStateMachine.evaluate(a, snapshot)
        assertTrue(match.toString(), match is PlanRuntimeEvaluation.MountedMatched)
        assertTrue(PlanStateMachine.evaluate(b, snapshot) is PlanRuntimeEvaluation.Unmounted)
    }

    @Test fun holderAndBaselineMustMatch() {
        for (bad in listOf(snapshot.copy(holders = emptyMap()), snapshot.copy(holders = mapOf(a.id to 46L)),
            snapshot.copy(mountedBaselines = mapOf(a.id to "/previous/mountinfo")))) {
            assertTrue(PlanStateMachine.evaluate(a, bad) is PlanRuntimeEvaluation.MountedDrift)
        }
    }

    @Test fun definitionsAndHolderReadback() {
        val row = "alpha\t/base\t/map\t/delta\tapps=1\trefs=2"
        val snap = RootDeviceSource.parseCombinedSnapshot(
            "@@SEC:VIEWS@@\n$row\n@@END:VIEWS:0@@\n@@SEC:RUNTIME@@\n" +
                "HOLDER\talpha\t987\t/a/mountinfo\nVBASE\t987\t/base\t/img\n@@END:RUNTIME:0@@\n",
        )
        assertEquals(987L, snap.holders["alpha"])
        assertEquals("/img", snap.viewBaseFiles[987L]?.get("/base"))
        assertEquals(1, snap.namedViews?.get("alpha")?.apps)
        assertEquals("/a/mountinfo", snap.mountedBaselines["alpha"])
        assertTrue(IsolationProtocol.parseViews("").isEmpty())
        for (bad in listOf("$row\n$row", "xx", row.replace("apps=1", "apps=-1"))) {
            assertThrows(IllegalArgumentException::class.java) { IsolationProtocol.parseViews(bad) }
        }
    }

    @Test fun copyAndSaveCannotShareWritableDataOrUids() {
        assertTrue(b.policy.targets.isEmpty())
        assertNotEquals(a.delta.directory, b.delta.directory)
        validateOwnership(b, listOf(a), uids, emptyMap())
        assertThrows(IllegalArgumentException::class.java) {
            validateOwnership(b.copy(delta = a.delta), listOf(a), uids, emptyMap())
        }
        assertThrows(IllegalArgumentException::class.java) {
            validateOwnership(b.copy(policy = a.policy), listOf(a), uids, emptyMap())
        }
    }

    @Test fun reassemblyPreflightIsReadOnly() {
        val script = PlanScriptBuilder.buildMountScript(a, named = true, preflightOnly = true)
        assertTrue(script.contains("step_ok 0"))
        assertFalse(script.contains("trap 'rollback_on_exit' EXIT"))
        assertFalse(script.contains("define name="))
        assertFalse(script.contains("unshare -m"))
        assertFalse(script.contains("rm -rf"))
        assertFalse(script.contains("am force-stop"))
    }

    @Test fun immutableFilesKeepBasenameAndRejectTraversal() {
        fun file(id: String, content: String) = BaselineRepository.destination(id, "mountinfo", content.toByteArray())
        assertTrue(file("one", "A").endsWith("/mountinfo"))
        assertNotEquals(file("one", "A"), file("two", "A"))
        assertNotEquals(file("one", "A"), file("one", "B"))
        assertThrows(IllegalArgumentException::class.java) { file("../escape", "A") }
        assertThrows(IllegalArgumentException::class.java) { BaselineRepository.checkSource("/tmp/../other") }
    }

    @Test fun privateMountTemplateIsCheckedBeforeBindingNamedTargets() {
        val standard = AssemblyPlanDefaults.createStandard()
        val plan = standard.copy(mounts = standard.mounts.copy(
            mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
        ))
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        val check = script.indexOf("parent[dirs[i]]!=root")
        assertTrue(check > script.indexOf("ck move bb_mount"))
        assertTrue(script.indexOf("bind name=%s uid=%s", check) > check)
        assertTrue("count[dirs[i]]!=1" in script)
        assertFalse("parent[dirs[i]]!=root" in PlanScriptBuilder.buildMountScript(plan))
    }

    @Test fun singleRootReplacesApkBindWithKernelWhitelist() {
        val standard = AssemblyPlanDefaults.createStandard()
        val mounts = standard.mounts.copy(
            mergeStatic = true, mergeProcSys = true, mergeDataStorage = true, replaceApkBind = true,
        )
        val plan = standard.copy(mounts = mounts)
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        assertTrue(AssemblyPlanValidator.validateForMount(plan).isEmpty())
        assertTrue(AssemblyPlanValidator.validateForMount(plan.copy(mounts = mounts.copy(mergeDataStorage = false))).isNotEmpty())
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertEquals(1, script.lines().count { "mount -t isolview" in it })
        for (target in plan.policy.targets) {
            assertTrue("apk_pkg=${target.packageName}" in script)
        }
        assertFalse(".isolview-apks" in script)
        assertFalse("apk_stage" in script)
        assertFalse("apk_bind" in script)
        assertFalse("cmd package path" in script)
        assertTrue("/mnt/.new/data/data" in script)
        assertTrue("/mnt/.new/data/user/0" in script)
        assertTrue("/mnt/.new/data/user_de/0" in script)
        assertTrue("/mnt/.new/storage/emulated/0/Android/data/" in script)
    }

    @Test fun singleRootReplacesSystemPassthroughWithPtRules() {
        val standard = AssemblyPlanDefaults.createStandard()
        val extraBinds = listOf(
            LiveBind("bind", "/linkerconfig", "/linkerconfig"),
            LiveBind("bind", "/data/fonts", "/data/fonts"),
            LiveBind("rbind", "/apex", "/apex"),
            LiveBind("rbind", "/dev", "/dev"),
            LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        )
        val binds = standard.mounts.liveBinds.filterNot {
            it.destination in setOf("/linkerconfig", "/data/fonts", "/apex", "/dev", "/proc/sys/kernel/random/boot_id")
        } + extraBinds
        val mounts = standard.mounts.copy(
            liveBinds = binds,
            mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
            replaceApkBind = true, replaceSystemPassthrough = true,
        )
        val plan = standard.copy(mounts = mounts)
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        assertTrue(AssemblyPlanValidator.validateForMount(plan).isEmpty())
        assertTrue(AssemblyPlanValidator.validateForMount(plan.copy(mounts = mounts.copy(mergeDataStorage = false))).isNotEmpty())
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertTrue("pt=/linkerconfig:ro+reval" in script)
        assertTrue("pt=/data/fonts:ro+rmmap+reval" in script)
        assertTrue("pt=/apex:ro+xmnt+rmmap+reval" in script)
        for (dir in listOf(
            "/sys/devices/virtual/block", "/sys/class/block", "/sys/block",
            "/sys/dev/block", "/sys/class/net", "/sys/devices/virtual/net",
            "/sys/bus/usb/devices",
        )) {
            assertFalse("pt=$dir:ro+reval" in script)
            assertFalse("/mnt/.new$dir" in script)
        }
        assertFalse("/mnt/.new/linkerconfig" in script)
        assertFalse("/mnt/.new/data/fonts" in script)
        assertFalse("/mnt/.new/apex" in script)
        assertFalse("/mnt/.new/proc/sys/kernel/random/boot_id" in script)
        assertFalse("--rbind '/dev'" in script)
        assertFalse("bb_mount --bind /dev /mnt/.new/dev" in script)
        assertTrue("pt=/dev:dev+wl+reval" in script)
        assertTrue("/dev/pts" in script)
        assertTrue("/dev/binderfs" in script)
        assertTrue("/mnt/.new/sys/fs/selinux" in script)
        assertTrue("/mnt/.new/data/data" in script)
        assertTrue("/mnt/.new/storage/emulated/0/Android/data/" in script)
    }

    @Test fun singleRootMountMergesAllElevenRegions() {
        val standard = AssemblyPlanDefaults.createStandard()
        val mounts = standard.mounts.copy(mergeStatic = true, mergeProcSys = true, mergeDataStorage = true)
        val plan = standard.copy(mounts = mounts)
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        assertTrue(AssemblyPlanValidator.validateForMount(plan).isEmpty())
        assertEquals(listOf("/"), mounts.physicalInstances.map { it.scope })
        assertEquals(10, mounts.rootRegions.size)
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertEquals(1, script.lines().count { "mount -t isolview" in it })
        assertTrue("want 1" in script && "rows!=11" in script)
        assertTrue("--bind /proc /mnt/.rp" in script)
        for (region in mounts.rootRegions) assertTrue("region=${region.scope}:${region.nodes}" in script)
        for (bad in listOf(
            mounts.copy(mergeStatic = false),
            mounts.copy(mergeProcSys = false),
            mounts.copy(instances = mounts.instances.filterNot { it.scope == "/data" }),
            mounts.copy(instances = mounts.instances.filterNot { it.scope == "/storage" }),
            mounts.copy(instances = mounts.instances.map { if (it.scope == "/storage") it.copy(live = "/mnt/.live") else it }),
            mounts.copy(liveBinds = mounts.liveBinds + LiveBind("bind", "/data", "/data")),
        )) {
            assertTrue(AssemblyPlanValidator.validateForMount(plan.copy(mounts = bad)).isNotEmpty())
        }
        val rows = mounts.instances.map {
            IsolationMountInstance("0:0", it.scope, plan.base.mountPoint, plan.delta.directory,
                it.nodes, it.live, mounts.servelist)
        }
        fun evaluate(input: List<IsolationMountInstance>, refs: Int = 2) = PlanStateMachine.evaluate(plan,
            snapshot.copy(namedViews = mapOf(plan.id to definition.copy(base = plan.base.mountPoint, refs = refs)),
                status = DeviceRead.Available(status.copy(views = listOf(ns.copy(mountRefs = 1)), instancesByView = mapOf(45L to input)))))
        val result = evaluate(rows)
        assertTrue(result.toString(), result is PlanRuntimeEvaluation.MountedMatched)
        assertEquals(1, (result as PlanRuntimeEvaluation.MountedMatched).instanceCount)
        assertTrue(evaluate(rows, 4) is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.map { if (it.scope == "/data") it.copy(device = "0:1") else it })
            is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.map { if (it.scope == "/storage") it.copy(device = "0:2") else it })
            is PlanRuntimeEvaluation.MountedDrift)
    }

    @Test fun mergedDynamicRegionsKeepLiveRootsAndNativeBinds() {
        val standard = AssemblyPlanDefaults.createStandard()
        val mounts = standard.mounts.copy(mergeStatic = true, mergeProcSys = true)
        val plan = standard.copy(mounts = mounts)
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        assertTrue(AssemblyPlanValidator.validateForMount(plan).isEmpty())
        assertEquals(listOf("/", "/data", "/storage"), mounts.physicalInstances.map { it.scope })
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertEquals(3, script.lines().count { "mount -t isolview" in it })
        assertTrue("want 3" in script && "rows!=11" in script)
        assertTrue("--bind /proc /mnt/.rp" in script)
        for (region in mounts.rootRegions) assertTrue("region=${region.scope}:${region.nodes}" in script)
        val binds = mounts.liveBinds.filter { it.destination.startsWith("/sys/") || it.destination.endsWith("/boot_id") }
        assertEquals(4, binds.size)
        binds.forEach { assertTrue("/mnt/.new${it.destination}" in script) }
        for (bad in listOf(mounts.copy(mergeStatic = false),
            mounts.copy(instances = mounts.instances.filterNot { it.scope == "/storage" }),
            mounts.copy(instances = mounts.instances.filterNot { it.scope == "/sys" }),
            mounts.copy(instances = mounts.instances.map { if (it.scope == "/proc") it.copy(live = "/proc") else it }))) {
            assertTrue(AssemblyPlanValidator.validateForMount(plan.copy(mounts = bad)).isNotEmpty())
        }
        val rows = mounts.instances.map {
            val index = mounts.physicalInstances.indexOf(it).coerceAtLeast(0)
            IsolationMountInstance("0:$index", it.scope, plan.base.mountPoint, plan.delta.directory,
                it.nodes, it.live, mounts.servelist)
        }
        fun evaluate(input: List<IsolationMountInstance>, refs: Int = 4) = PlanStateMachine.evaluate(plan,
            snapshot.copy(namedViews = mapOf(plan.id to definition.copy(base = plan.base.mountPoint, refs = refs)),
                status = DeviceRead.Available(status.copy(views = listOf(ns.copy(mountRefs = 3)), instancesByView = mapOf(45L to input)))))
        val result = evaluate(rows)
        assertTrue(result.toString(), result is PlanRuntimeEvaluation.MountedMatched)
        assertEquals(3, (result as PlanRuntimeEvaluation.MountedMatched).instanceCount)
        assertTrue(evaluate(rows, 6) is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.map { if (it.scope == "/sys") it.copy(device = "0:1") else it })
            is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.map { if (it.scope == "/proc") it.copy(live = "/proc") else it })
            is PlanRuntimeEvaluation.MountedDrift)
    }

    @Test fun mergedStaticMountsKeepElevenTablesAndFiveReferences() {
        val legacy = AssemblyPlanDefaults.createStandard()
        val plan = legacy.copy(mounts = legacy.mounts.copy(mergeStatic = true))
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        assertTrue(AssemblyPlanValidator.validateForMount(plan).isEmpty())
        assertEquals(11, legacy.mounts.physicalInstances.size)
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertEquals(5, script.lines().count { "mount -t isolview" in it })
        for (region in plan.mounts.staticRegions) {
            assertTrue("region=${region.scope}:${region.nodes}" in script)
            assertTrue("缺少 T0 节点表 (${region.scope})" in script)
        }
        assertTrue("want 5" in script)
        assertTrue("rows!=11" in script)
        val view = ns.copy(mountRefs = 5)
        val rows = plan.mounts.instances.map {
            val index = plan.mounts.physicalInstances.indexOf(it).coerceAtLeast(0)
            IsolationMountInstance("0:$index", it.scope, plan.base.mountPoint, plan.delta.directory,
                it.nodes, it.live, plan.mounts.servelist)
        }
        fun evaluate(input: List<IsolationMountInstance>, refs: Int = 6) = PlanStateMachine.evaluate(plan,
            snapshot.copy(namedViews = mapOf(plan.id to definition.copy(base = plan.base.mountPoint, refs = refs)),
                status = DeviceRead.Available(status.copy(views = listOf(view), instancesByView = mapOf(45L to input)))))
        val match = evaluate(rows)
        assertTrue(match.toString(), match is PlanRuntimeEvaluation.MountedMatched)
        assertEquals(5, (match as PlanRuntimeEvaluation.MountedMatched).instanceCount)
        assertTrue(evaluate(rows, 12) is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.filterNot { it.scope == "/vendor" }) is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.map { if (it.scope == "/vendor") it.copy(device = "0:1") else it })
            is PlanRuntimeEvaluation.MountedDrift)
        assertTrue(evaluate(rows.map { if (it.scope == "/product") it.copy(nodes = "/other") else it })
            is PlanRuntimeEvaluation.MountedDrift)
        for (bad in listOf(plan.mounts.instances.filterNot { it.scope == "/vendor" },
            plan.mounts.instances.map { if (it.scope == "/product") it.copy(nodes = "/a:b") else it },
            plan.mounts.instances.map { if (it.scope == "/system") it.copy(live = "/") else it })) {
            assertTrue(AssemblyPlanValidator.validateForMount(plan.copy(mounts = plan.mounts.copy(instances = bad))).isNotEmpty())
        }
    }

    @Test fun ptHidesEncodeValidateAndEmitMountOptions() {
        val standard = AssemblyPlanDefaults.createStandard()
        val binds = standard.mounts.liveBinds.filterNot {
            it.destination in setOf("/linkerconfig", "/data/fonts", "/apex", "/dev", "/proc/sys/kernel/random/boot_id")
        } + listOf(
            LiveBind("bind", "/linkerconfig", "/linkerconfig"),
            LiveBind("bind", "/data/fonts", "/data/fonts"),
            LiveBind("rbind", "/apex", "/apex"),
            LiveBind("rbind", "/dev", "/dev"),
            LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        )
        val baseMounts = standard.mounts.copy(
            liveBinds = binds,
            mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
            replaceApkBind = true, replaceSystemPassthrough = true,
            ptHides = listOf("/dev/socket/adbd", "/apex/com.android.adbd"),
        )
        val plan = standard.copy(mounts = baseMounts)
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        assertTrue(AssemblyPlanValidator.validateForMount(plan).isEmpty())
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertTrue("pt_hide=/dev/socket/adbd" in script)
        assertTrue("pt_hide=/apex/com.android.adbd" in script)

        for (bad in listOf(
            baseMounts.copy(replaceSystemPassthrough = false),
            baseMounts.copy(ptHides = (1..65).map { "/dev/socket/sock$it" }),
            baseMounts.copy(ptHides = listOf("/data/local/foo")),
            baseMounts.copy(ptHides = listOf("/dev")),
            baseMounts.copy(ptHides = listOf("/dev/socket/a,b")),
            baseMounts.copy(ptHides = listOf("/dev/socket/../adbd")),
        )) {
            assertTrue(AssemblyPlanValidator.validateForSave(plan.copy(mounts = bad)).isNotEmpty())
        }
    }

    @Test fun virtualBaseEmitsLoopMountAndRegionBaseOptions() {
        val standard = AssemblyPlanDefaults.createStandard()
        val plan = standard.copy(
            mounts = standard.mounts.copy(
                mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
                replaceApkBind = true, replaceSystemPassthrough = true,
                virtualBaseImage = "/data/local/tmp/static-16937301/virtual.erofs",
                virtualBaseMountPoint = "/mnt/vbase-16937301",
            ),
        )
        assertEquals(plan.normalized(), AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(plan)))
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertTrue("VBASE_IMG='/data/local/tmp/static-16937301/virtual.erofs'" in script)
        assertTrue("VBASE_MP='/mnt/vbase-16937301'" in script)
        assertTrue("vbase_loop bb_mount -o ro,loop" in script)
        assertTrue("region_base=/proc:/mnt/vbase-16937301" in script)
        assertTrue("region_base=/sys:/mnt/vbase-16937301" in script)
        assertFalse("region_base=/data:" in script)
    }

    @Test fun effectiveLiveBindsAllowsBootIdAndPtSubtreeOverrides() {
        val standard = AssemblyPlanDefaults.createStandard()
        val binds = standard.mounts.liveBinds.filterNot {
            it.destination in setOf("/linkerconfig", "/data/fonts", "/apex", "/proc/sys/kernel/random/boot_id")
        } + listOf(
            LiveBind("bind", "/linkerconfig", "/linkerconfig"),
            LiveBind("bind", "/data/fonts", "/data/fonts"),
            LiveBind("rbind", "/apex", "/apex"),
            LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        )
        val mounts = standard.mounts.copy(
            liveBinds = binds,
            mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
            replaceApkBind = true, replaceSystemPassthrough = true,
        )
        val effective = PlanScriptBuilder.effectiveLiveBinds(mounts)
        assertTrue(effective.none { it.destination == "/proc/sys/kernel/random/boot_id" })
        assertTrue(effective.none { it.destination == "/apex" })
        assertTrue(effective.none { it.destination == "/data/app" })
        NodeTables.checkProcDelegation(
            "/proc/sys/kernel/random/boot_id",
            effective,
            "L /proc/sys/kernel/random/boot_id\n",
        )
    }

    @Test fun staticAttributeTemplatesAndNetConsistency() {
        val uuidRegex = Regex("^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}\\n$")
        val first = StaticAttributeTemplates.generateBootId()
        val second = StaticAttributeTemplates.generateBootId()
        assertTrue("unexpected boot_id format: $first", uuidRegex.matches(first))
        assertTrue("unexpected boot_id format: $second", uuidRegex.matches(second))
        assertNotEquals(first, second)

        val expectedPaths = setOf(
            "/proc/version",
            "/proc/cmdline",
            "/proc/cpuinfo",
            "/sys/devices/system/cpu/possible",
            "/sys/devices/system/cpu/present",
            "/apex/apex-info-list.xml",
        )
        assertEquals(expectedPaths, StaticAttributeTemplates.templates.map { it.targetPath }.toSet())

        val sampleNetDev = """
            Inter-|   Receive                                                |  Transmit
             face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets
                lo: 100 1 0 0 0 0 0 0 100 1
             wlan0: 200 2 0 0 0 0 0 0 200 2
        """.trimIndent()
        val warns = StaticAttributeTemplates.netHideConsistencyWarnings(
            listOf("/sys/class/net/lo", "/sys/devices/virtual/net/tun0", "/sys/block/loop0"),
            sampleNetDev,
        )
        assertEquals(1, warns.size)
        assertTrue("lo" in warns.first())
        assertFalse("tun0" in warns.first())
        assertTrue(StaticAttributeTemplates.netHideConsistencyWarnings(listOf("/sys/class/net/tun0"), sampleNetDev).isEmpty())
    }

    @Test fun bootIdDynAndSpaceCodecValidationAndMountOptions() {
        val standard = AssemblyPlanDefaults.createStandard()
        val binds = standard.mounts.liveBinds.filterNot {
            it.destination in setOf("/linkerconfig", "/data/fonts", "/apex", "/dev", "/proc/sys/kernel/random/boot_id")
        } + listOf(
            LiveBind("bind", "/linkerconfig", "/linkerconfig"),
            LiveBind("bind", "/data/fonts", "/data/fonts"),
            LiveBind("rbind", "/apex", "/apex"),
            LiveBind("rbind", "/dev", "/dev"),
            LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        )
        val baseMounts = standard.mounts.copy(
            liveBinds = binds,
            mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
            replaceApkBind = true, replaceSystemPassthrough = true,
        )
        val basePlan = standard.copy(mounts = baseMounts)

        // Default disabled plan always emits boot_id/dyn/space keys, but no extra mount options
        val defaultJson = AssemblyPlanCodec.encode(basePlan)
        assertTrue("\"boot_id\"" in defaultJson)
        assertTrue("\"dyn\"" in defaultJson)
        assertTrue("\"space\"" in defaultJson)
        val defaultDecoded = AssemblyPlanCodec.decode(defaultJson)
        assertEquals("", defaultDecoded.mounts.bootId)
        assertFalse(defaultDecoded.mounts.dyn.enabled)
        assertFalse(defaultDecoded.mounts.space.enabled)
        val defaultScript = PlanScriptBuilder.buildMountScript(basePlan, named = true)
        assertFalse("boot_id=" in defaultScript)
        assertFalse("dyn=1" in defaultScript)
        assertFalse("space_mb=" in defaultScript)

        // Enabled plan round-trips cleanly and emits exact kernel mount options
        val uuid = "F1550000-8A42-4D3B-9C7E-123456789ABC"
        val enabledMounts = baseMounts.copy(
            bootId = uuid,
            dyn = PlanDynConfig(
                enabled = true,
                memTotalMb = 8192,
                uptimeOffSec = -3600,
                battCap = 78,
                tempOffMc = 3500,
                gpuBias = 25,
            ),
            space = PlanSpaceConfig(
                enabled = true,
                totalMb = 65536,
                baseMb = 4096,
                rsvMb = 256,
                enforce = true,
                clampPhys = true,
            ),
        )
        val enabledPlan = standard.copy(
            policy = standard.policy.copy(
                uts = PlanUts(
                    enabled = true,
                    release = "6.1.172-android14-11-isolview",
                    version = "#1 SMP PREEMPT Thu Jan 1 00:00:00 UTC 1970",
                ),
            ),
            mounts = enabledMounts,
        )
        val roundTripped = AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(enabledPlan))
        assertEquals(enabledPlan.normalized(), roundTripped)
        assertEquals(uuid.lowercase(), roundTripped.mounts.bootId)
        assertTrue(AssemblyPlanValidator.validateForMount(enabledPlan).isEmpty())

        val script = PlanScriptBuilder.buildMountScript(enabledPlan, named = true)
        for (opt in listOf(
            "uts_release=6.1.172-android14-11-isolview",
            "uts_version=#1 SMP PREEMPT Thu Jan 1 00:00:00 UTC 1970",
            "boot_id=${uuid.lowercase()}",
            "dyn=1", "dyn_mem_mb=8192", "dyn_uptime_off=-3600",
            "dyn_batt_cap=78", "dyn_temp_off=3500", "dyn_gpu_bias=25",
            "space_mb=65536", "space_base_mb=4096", "space_rsv_mb=256",
            "space_enforce=1", "space_clamp_phys=1",
        )) {
            assertTrue("missing option $opt", opt in script)
        }
        assertTrue(AssemblyPlanValidator.validateForSave(enabledPlan.copy(policy = enabledPlan.policy.copy(uts = PlanUts(true, "6.1.172,bad", "")))).isNotEmpty())
        assertTrue(AssemblyPlanValidator.validateForSave(enabledPlan.copy(policy = enabledPlan.policy.copy(uts = PlanUts(true, "6.1.172-ok", "v1,bad")))).isNotEmpty())

        // Negative validation cases
        val devRemovedBinds = binds.filterNot { it.destination == "/dev" }
        val invalidCases = listOf(
            enabledMounts.copy(bootId = "not-a-uuid"),
            enabledMounts.copy(replaceSystemPassthrough = false),
            enabledMounts.copy(liveBinds = devRemovedBinds),
            enabledMounts.copy(overrides = listOf(FileOverride("/proc/sys/kernel/random/boot_id", "/tmp/boot_id"))),
            enabledMounts.copy(mergeProcSys = false, mergeDataStorage = false, replaceApkBind = false, replaceSystemPassthrough = false, bootId = "", space = PlanSpaceConfig()),
            enabledMounts.copy(dyn = enabledMounts.dyn.copy(memTotalMb = 262145)),
            enabledMounts.copy(dyn = enabledMounts.dyn.copy(battCap = 101)),
            enabledMounts.copy(dyn = enabledMounts.dyn.copy(gpuBias = -1)),
            enabledMounts.copy(mergeDataStorage = false, replaceApkBind = false, replaceSystemPassthrough = false, bootId = ""),
            enabledMounts.copy(space = enabledMounts.space.copy(totalMb = 0)),
            enabledMounts.copy(space = enabledMounts.space.copy(baseMb = 70000)),
            enabledMounts.copy(space = enabledMounts.space.copy(rsvMb = 70000)),
        )
        for (bad in invalidCases) {
            assertTrue("expected validation failure for $bad", AssemblyPlanValidator.validateForSave(standard.copy(mounts = bad)).isNotEmpty())
        }

        // V3 drift detection for boot_id / dyn / space on root instance
        val rowsMatching = enabledMounts.instances.map {
            val isRoot = it.scope == "/"
            IsolationMountInstance(
                "0:0", it.scope, enabledPlan.base.mountPoint, enabledPlan.delta.directory,
                it.nodes, it.live, enabledMounts.servelist,
                bootId = if (isRoot) uuid.lowercase() else "",
                dynSpec = if (isRoot) enabledMounts.dyn.toStatusSpec() else "",
                spaceSpec = if (isRoot) enabledMounts.space.toStatusSpec() else "",
            )
        }
        fun evalRows(rows: List<IsolationMountInstance>) = PlanStateMachine.evaluate(
            enabledPlan,
            snapshot.copy(
                namedViews = mapOf(enabledPlan.id to definition.copy(base = enabledPlan.base.mountPoint, refs = 2)),
                status = DeviceRead.Available(
                    status.copy(
                        views = listOf(ns.copy(mountRefs = 1)),
                        instancesByView = mapOf(45L to rows),
                    ),
                ),
            ),
        )
        assertTrue(evalRows(rowsMatching) is PlanRuntimeEvaluation.MountedMatched)
        val badBoot = evalRows(rowsMatching.map { if (it.scope == "/") it.copy(bootId = "00000000-0000-4000-8000-000000000000") else it })
        assertTrue(badBoot is PlanRuntimeEvaluation.MountedDrift && badBoot.drifts.any { it.category == "单源 boot_id" })
        val badDyn = evalRows(rowsMatching.map { if (it.scope == "/") it.copy(dynSpec = "") else it })
        assertTrue(badDyn is PlanRuntimeEvaluation.MountedDrift && badDyn.drifts.any { it.category == "动态文件偏置 (dyn)" })
        val badSpace = evalRows(rowsMatching.map { if (it.scope == "/") it.copy(spaceSpec = "1,16384,0,128,0,0") else it })
        assertTrue(badSpace is PlanRuntimeEvaluation.MountedDrift && badSpace.drifts.any { it.category == "虚拟存储池 (space)" })
    }

    @Test fun checkViewLiveBindsMatchesEffectiveBindsAndSelectiveDevSubs() {
        val standard = AssemblyPlanDefaults.createStandard()
        val extraBinds = listOf(
            LiveBind("bind", "/linkerconfig", "/linkerconfig"),
            LiveBind("bind", "/data/fonts", "/data/fonts"),
            LiveBind("rbind", "/apex", "/apex"),
            LiveBind("rbind", "/dev", "/dev"),
            LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id"),
        )
        val binds = standard.mounts.liveBinds.filterNot {
            it.destination in setOf("/linkerconfig", "/data/fonts", "/apex", "/dev", "/proc/sys/kernel/random/boot_id")
        } + extraBinds
        val bootId = "f1550000-8a42-4d3b-9c7e-123456789abc"
        val plan = standard.copy(
            mounts = standard.mounts.copy(
                liveBinds = binds,
                mergeStatic = true, mergeProcSys = true, mergeDataStorage = true,
                replaceApkBind = true, replaceSystemPassthrough = true,
                bootId = bootId,
            ),
        )
        val rows = plan.mounts.instances.map {
            IsolationMountInstance(
                "0:0", it.scope, plan.base.mountPoint, plan.delta.directory,
                it.nodes, it.live, plan.mounts.servelist,
                bootId = if (it.scope == "/") bootId else "",
            )
        }
        val effectiveDsts = PlanScriptBuilder.effectiveLiveBinds(plan.mounts).map { it.destination }.toSet()
        val devSubs = setOf("/dev/pts", "/dev/blkio", "/dev/cpuctl", "/dev/cpuset", "/dev/binderfs")
        val storageDsts = plan.policy.targets.map { "/storage/emulated/0/Android/data/${it.packageName}" }.toSet()
        val directMounts = effectiveDsts + devSubs + storageDsts
        // Ensure none of the replaced binds are present in the simulated mount set
        for (replaced in listOf("/data/app", "/apex", "/dev", "/linkerconfig", "/data/fonts", "/proc/sys/kernel/random/boot_id", "/sys/class/net", "/sys/block")) {
            assertFalse("expected $replaced to be excluded", replaced in directMounts)
        }
        val facts = HostRuntimeFacts(
            viewMountPoints = mapOf(45L to (directMounts + "/")),
            directViewMounts = mapOf(45L to directMounts),
        )
        val result = PlanStateMachine.evaluate(
            plan,
            snapshot.copy(
                namedViews = mapOf(plan.id to definition.copy(base = plan.base.mountPoint, refs = 2)),
                status = DeviceRead.Available(
                    status.copy(
                        views = listOf(ns.copy(mountRefs = 1)),
                        instancesByView = mapOf(45L to rows),
                    ),
                ),
                hostFacts = facts,
            ),
        )
        assertTrue("Expected MountedMatched but got $result", result is PlanRuntimeEvaluation.MountedMatched)
    }

    @Test fun parsesViewTelemetryRow() {
        val snap = RootDeviceSource.parseCombinedSnapshot(
            "@@SEC:VIEWS@@\n@@END:VIEWS:0@@\n@@SEC:RUNTIME@@\n" +
                "VTELEM\t4026536951\t8388608\t5145365\t6459635\t1216528\t324000\t1328000\t2363000\t150000\t67108864\t59437684\t6.1.172-android14-11-isolview\n" +
                "@@END:RUNTIME:0@@\n",
        )
        val t = snap.hostFacts.viewTelemetry[4026536951L]
        assertNotNull(t)
        assertEquals(8388608L, t!!.memTotalKb)
        assertEquals(5145365L, t.memFreeKb)
        assertEquals(6459635L, t.memAvailKb)
        assertEquals(1216528L, t.anonKb)
        assertEquals(324000L, t.cpu0Khz)
        assertEquals(1328000L, t.cpu4Khz)
        assertEquals(2363000L, t.cpu8Khz)
        assertEquals(150000L, t.gpuKhz)
        assertEquals(67108864L, t.storageTotalKb)
        assertEquals(59437684L, t.storageAvailKb)
        assertEquals("6.1.172-android14-11-isolview", t.utsRelease)
    }
}
