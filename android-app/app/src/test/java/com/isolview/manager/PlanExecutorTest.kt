// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.*
import org.junit.Test

class PlanExecutorTest {
    private val plan = AssemblyPlanDefaults.createMtDefault("2026-12-12T10:30:00+08:00")

    @Test
    fun mountScriptFollowsStrictEightStepOrderWithoutTmpfsDeltaHideAndVerifiesHostMountinfo() {
        val script = PlanScriptBuilder.buildMountScript(plan)

        val stepPositions = listOf(
            "step_run 0",
            "step_run 1",
            "step_run 2",
            "step_run 3",
            "step_run 4",
            "step_run 5",
            "step_run 7",
        ).map { marker ->
            val idx = script.indexOf(marker)
            assertTrue("Missing $marker in generated mount script", idx >= 0)
            idx
        }
        assertEquals("Steps 0..7 must appear in strictly increasing order", stepPositions.sorted(), stepPositions)

        // Rollback trap guarantees
        assertTrue(script.contains("trap 'rollback_on_exit' EXIT"))
        assertTrue(script.contains("ROLLBACK_ARMED=1"))
        assertTrue(script.contains("printf '!%s\\n' \"\$INUM\" > /proc/isolation/ns"))
        assertTrue(script.contains("kill -9 \"\$BG\""))

        // Step 2 delta permissions, SELinux label & §7.2 stale artifact hygiene
        assertTrue(script.contains("chmod 0777"))
        assertTrue(script.contains("chmod 2771"))
        assertTrue(script.contains("u:object_r:mt_delta_file:s0"))
        assertTrue(script.contains("rm -rf \"\$DELTA/data/adb\" \"\$DELTA/data/local/tmp\""))

        // §7.1: Must NOT mount /data/local/tmp or tmpfs delta_hide inside the view
        assertFalse(script.contains("delta_hide"))
        assertFalse(script.contains("-t tmpfs"))
        assertFalse(script.contains("/mnt/.new/data/local/tmp"))

        // Step 5 single-block nsenter assembly + move + HOST /proc/$BG/mountinfo verification
        assertTrue(script.contains("nsenter -t \"\$BG\" -m -- sh -c"))
        assertTrue(script.contains("scope=/,base=/mnt/base,delta=/data/isolation/delta/mt_default,live=/mnt/.live,servelist=/data/local/tmp/cap/serve_list.txt,mntinfo=/data/local/tmp/cap/mountinfo"))
        assertTrue(script.contains("bb_mount --move /mnt/.new /"))
        assertTrue(script.contains("\"/proc/\$BG/mountinfo\""))
    }

    @Test
    fun privateDataUsesOnlyTargetBindsAndChecksIdentityBeforeMove() {
        val script = PlanScriptBuilder.buildMountScript(plan.copy(
            policy = plan.policy.copy(targets = listOf(PlanTarget("com.termux"), PlanTarget("com.example.other")))
        ))
        val teardown = script.indexOf("step_run 1")
        val move = script.indexOf("ck move bb_mount")
        assertTrue(script.contains("isolview \"\$PKG_UID_PAIRS\""))
        assertTrue(script.contains("pairs=\$1"))
        assertEquals(3, script.lines().count { "bb_mount --bind \"\$stage\"" in it })
        for ((dst, kind) in listOf("/data/data" to "ce", "/data/user/0" to "ce", "/data/user_de/0" to "de")) {
            val mirror = "/data_mirror/data_$kind/null/0"
            assertTrue(script.indexOf("src=$mirror/") in 0 until teardown)
            val mount = script.indexOf("bb_mount --bind \"$mirror/\$pkg\" \"/mnt/.new$dst/\$pkg\"")
            val check = script.indexOf("dst=/mnt/.new$dst/", mount)
            assertTrue(mount > teardown && check > mount && check < move)
            assertTrue(script.substring(check, move).contains("bb_stat -c %u:%d:%i \"\$dst\""))
        }
        assertFalse(script.lines().any { "bb_mount --rbind" in it && "/data/user" in it })
        assertTrue(move < script.lastIndexOf("ROLLBACK_ARMED=0"))
    }

    @Test
    fun absentPrivateBindsDoNotIntroduceDataMounts() {
        val appBind = LiveBind("rbind", "/data/app", "/data/app")
        val script = PlanScriptBuilder.buildMountScript(plan.copy(
            mounts = plan.mounts.copy(liveBinds = listOf(appBind))
        ))
        assertFalse(script.contains("/data_mirror/"))
        assertFalse(script.contains(".isolview-apps"))
        assertTrue(script.contains("ck apk_root bb_mount --bind"))
        assertFalse(script.lines().any { "bb_mount --rbind" in it && "/mnt/.new/data/app" in it })
    }

    @Test
    fun apkRuleResolvesTargetsBeforeTeardownAndBindsSplitDirectory() {
        val script = PlanScriptBuilder.buildMountScript(plan)
        assertTrue(script.indexOf("cmd package path --user 0") in 0 until script.indexOf("step_run 1"))
        assertTrue(script.contains("for dir in \$2; do"))
        assertTrue(script.contains("dst=/mnt/.new\$dir"))
        assertTrue(script.contains("ck apk_bind bb_mount --bind \"\$dir\" \"\$dst\""))
        assertTrue(script.contains("bb_stat -c %d:%i \"\$dst/base.apk\""))
        assertFalse(script.lines().any { "bb_mount --rbind" in it && "/data/app" in it })
        assertTrue(script.lines().any { "bb_mount --rbind" in it && "/mnt/.new/vendor" in it })
        for (target in plan.policy.targets) {
            assertTrue(script.contains("/mnt/.new/storage/emulated/0/Android/data/${target.packageName}"))
        }
    }

    @Test
    fun checksBindSourcesBeforeTeardownWithoutCreatingThem() {
        val src = "/storage/emulated/0/测试 A's"
        val dst = "/storage/emulated/0/测试"
        val custom = LiveBind("bind", src, dst)
        val script = PlanScriptBuilder.buildMountScript(plan.copy(
            mounts = plan.mounts.copy(liveBinds = plan.mounts.liveBinds + custom)
        ))
        val preflight = script.substringAfter("step_run 0").substringBefore("step_run 1")
        assertTrue(preflight.contains("stat -L -c %i ${RootDeviceSource.shellLiteral(src)}"))
        assertTrue(preflight.contains("step_abort 0 ${RootDeviceSource.shellLiteral("挂载源检查失败：$src → $dst")}"))
        assertTrue(preflight.contains("stat -L -c %i '/proc/sys/kernel/random/boot_id'"))
        assertFalse(preflight.contains("stat -L -c %i '/mnt/.rp/"))
        assertFalse(preflight.contains("mkdir -p"))
        assertTrue(script.indexOf("挂载源检查失败") < script.indexOf("printf '!0", script.indexOf("step_run 1")))
    }

    @Test
    fun preflightDoesNotWriteIsolationControlsOrRemoveFiles() {
        val script = PlanScriptBuilder.buildMountScript(plan)
        val preflight = script.substringAfter("step_run 0\n").substringBefore("step_run 1\n")
        val teardown = script.substringAfter("step_run 1\n").substringBefore("step_run 2\n")
        // The UID pattern [!0-9] contains !0 but does not write to the namespace control.
        val controlWrite = Regex(""">+\s*["']?/proc/isolation/""")
        val remove = Regex("""(?:^|[\s;&|])rm\s""")
        assertTrue(script.contains("step_run 0\n"))
        assertTrue(preflight.contains("step_ok 0"))
        assertFalse(controlWrite.containsMatchIn(preflight))
        assertFalse(remove.containsMatchIn(preflight))
        assertTrue(controlWrite.containsMatchIn(teardown))
        assertTrue(remove.containsMatchIn(script.substringAfter("step_run 2\n")))
    }

    @Test
    fun onlyConfirmedSourceCreationIncludesMkdir() {
        val src = "/storage/emulated/0/测试"
        val probe = PlanScriptBuilder.bindSourceScript(src, false)
        assertTrue(probe.contains("exit 44"))
        assertFalse(probe.contains("mkdir"))
        val create = PlanScriptBuilder.bindSourceScript(src, true)
        assertTrue(create.contains("mkdir -p \"\$src\""))
        assertTrue(create.contains("[ ! -L \"\$p\" ]"))
        assertFalse(PlanScriptBuilder.bindSourceScript("/mnt/.rp/sys/kernel/random/boot_id", true).contains("mkdir"))
        for (path in listOf("/data/adb/x", "/data/../data/adb/x", "/data//adb/x", plan.delta.directory)) {
            assertTrue(AssemblyPlanValidator.validateBind(LiveBind("bind", path, src), plan.delta.directory).isNotEmpty())
        }
    }

    @Test
    fun innerMountFailureKeepsPathAndReasonAcrossNsenterFailure() {
        val logs = mutableListOf<String>()
        val detail = "bb_mount --bind /storage/emulated/0/测试 /mnt/.new/测试：No such file or directory"
        val inner = PlanExecutor.applyOutputLine(PlanScriptBuilder.initialMountSteps(), logs, "@@STEP:5:FAIL:$detail@@")
        val outer = PlanExecutor.applyOutputLine(inner, logs, "@@STEP:5:FAIL:单块 nsenter 视图装配或 move 执行失败@@")
        assertEquals(detail, outer.single { it.id == "5" }.summary)
    }

    @Test
    fun clearRequiresConfirmedReleaseAndPropagatesFailure() {
        val wipe = PlanScriptBuilder.buildUmountScript(plan, clearDelta = true)
        val cleanup = wipe.indexOf("cleanup_holders \"\$ACTIVE_INUMS\"")
        val wait = wipe.indexOf("wait_for_release 3")
        val remove = wipe.indexOf("rm -rf")
        assertTrue(cleanup >= 0 && cleanup < wait && wait < remove)
        assertTrue(wipe.contains("CLEAR_REQUESTED=1"))
        assertTrue(wipe.contains("isolview_active"))
        assertTrue(wipe.contains("'0 0') return 0"))
        assertTrue(wipe.contains("等待内核释放超时"))
        assertTrue(wipe.lines().single { it.contains("rm -rf") }.contains("|| step_abort 3"))
        val keep = PlanScriptBuilder.buildUmountScript(plan, clearDelta = false)
        assertTrue(keep.contains("CLEAR_REQUESTED=0"))
        assertTrue(keep.contains("wait_for_release 1"))
    }

    @Test
    fun umountScriptPreservesDeltaByDefaultAndGuardsUnsafePaths() {
        val keepDeltaScript = PlanScriptBuilder.buildUmountScript(plan, clearDelta = false)
        assertFalse(keepDeltaScript.contains("rm -rf"))
        assertTrue(keepDeltaScript.contains("printf '!0\\n' > /proc/isolation/ns"))
        assertTrue(keepDeltaScript.contains("printf '#BASELINE\\n' > /proc/isolation/config"))

        val wipeDeltaScript = PlanScriptBuilder.buildUmountScript(plan, clearDelta = true)
        assertTrue(wipeDeltaScript.contains("rm -rf \"\$DELTA\"/*"))

        assertFalse(PlanScriptBuilder.isSafeDeltaPathToClear("/"))
        assertFalse(PlanScriptBuilder.isSafeDeltaPathToClear("/data"))
        assertFalse(PlanScriptBuilder.isSafeDeltaPathToClear("/data/local/tmp"))
        assertFalse(PlanScriptBuilder.isSafeDeltaPathToClear("/data/isolation/delta"))
        assertTrue(PlanScriptBuilder.isSafeDeltaPathToClear("/data/isolation/delta/mt_default"))
    }

    @Test
    fun stepMarkerParserUpdatesLiveStepStateAndCollectsLogs() {
        var steps = PlanScriptBuilder.initialMountSteps()
        val logs = mutableListOf<String>()

        steps = PlanExecutor.applyOutputLine(steps, logs, "@@STEP:0:RUN@@")
        assertEquals(ExecutionStepStatus.Running, steps.first { it.id == "0" }.status)

        steps = PlanExecutor.applyOutputLine(steps, logs, "resolved pkg:uid = com.termux:10347")
        steps = PlanExecutor.applyOutputLine(steps, logs, "@@STEP:0:OK:通过校验@@")
        assertEquals(ExecutionStepStatus.Succeeded, steps.first { it.id == "0" }.status)
        assertEquals("通过校验", steps.first { it.id == "0" }.summary)
        assertEquals(listOf("resolved pkg:uid = com.termux:10347"), logs)
    }

    @Test fun standardPartitionsMountWithoutShadowingHostBinds() {
        val standard = AssemblyPlanDefaults.createStandard()
        assertEquals(standard.mounts, AssemblyPlanDefaults.createBlank().mounts)
        assertTrue(AssemblyPlanValidator.validateForMount(standard).isEmpty())
        val scopes = standard.mounts.instances.map { it.scope }
        assertEquals(listOf("/", "/data", "/proc", "/storage", "/system", "/vendor", "/product", "/system_ext", "/vendor_dlkm", "/system_dlkm", "/sys"), scopes)
        for (named in listOf(true, false)) {
            val script = PlanScriptBuilder.buildMountScript(standard, named)
            for (path in scopes.drop(4).dropLast(1)) {
                assertTrue(script.lines().any { "mount -t isolview" in it &&
                    "nodes=/data/local/tmp/static-16937301/cap$path.mnt.fixed" in it && "scope=$path" in it &&
                    "live=$path" in it && "/mnt/.new$path" in it })
                assertFalse(script.lines().any { "bb_mount --" in it && "/mnt/.new$path" in it })
            }
        }
        val conflict = standard.copy(mounts = standard.mounts.copy(liveBinds = plan.mounts.liveBinds))
        assertTrue(AssemblyPlanValidator.validateForSave(conflict).any { "活体绑定冲突" in it })
    }

    @Test fun partitionSwitchPreservesSavedNodesAndOtherBinds() {
        val existing = plan.mounts.instances.map { it.copy(nodes = it.nodes + ".custom") }
        val custom = LiveBind("bind", "/etc/hosts", "/system/etc/hosts")
        val result = AssemblyPlanDefaults.withPartitionSnapshots(existing, plan.mounts.liveBinds + custom)
        assertEquals(existing, result.first.take(existing.size))
        assertEquals(11, result.first.size)
        assertEquals(AssemblyPlanDefaults.standardLiveBinds() + custom, result.second)
        assertEquals(result, AssemblyPlanDefaults.withPartitionSnapshots(result.first, result.second))
        assertEquals(plan.mounts.liveBinds, AssemblyPlanDefaults.standardLiveBinds(existing))
    }

    @Test fun tenInstanceUpgradeKeepsNativeSysSubmountsWithoutWholeTreeBind() {
        val standard = AssemblyPlanDefaults.createStandard()
        val ten = standard.mounts.instances.filterNot { it.scope == "/sys" }
        val legacy = AssemblyPlanDefaults.standardLiveBinds(ten)
        assertTrue(LiveBind("rbind", "/sys", "/sys") in legacy)
        val upgraded = AssemblyPlanDefaults.withPartitionSnapshots(ten, legacy)
        assertEquals(standard.mounts.instances, upgraded.first)
        assertEquals(standard.mounts.liveBinds, upgraded.second)
        assertFalse(upgraded.second.any { it.destination == "/sys" })
        val script = PlanScriptBuilder.buildMountScript(standard, true)
        assertTrue(script.contains("dynamic/sys.mnt.fixed,scope=/sys,live=/sys"))
        for (dir in listOf("fs/cgroup", "fs/selinux", "kernel/tracing")) {
            assertTrue(LiveBind("bind", "/sys/$dir", "/sys/$dir") in upgraded.second)
        }
        for (dir in listOf("devices/virtual/block", "class/block", "block", "dev/block",
            "class/net", "devices/virtual/net", "bus/usb/devices")) {
            assertFalse(upgraded.second.any { it.destination == "/sys/$dir" })
        }
    }

    @Test fun sixInstanceUpgradePairsAllTablesWithNewImage() {
        val old = plan.mounts.instances + listOf("/system", "/vendor").map {
            PlanInstance(it, it, "/data/local/tmp/cap$it.mnt.fixed", it, false)
        }
        val upgraded = AssemblyPlanDefaults.withPartitionSnapshots(old, plan.mounts.liveBinds)
        val standard = AssemblyPlanDefaults.createStandard()
        assertEquals(standard.mounts.instances, upgraded.first)
        assertEquals("/mnt/base-16937301", standard.base.mountPoint)
        assertEquals("/data/local/tmp/static-16937301/base.erofs", standard.base.imagePath)
        assertTrue(upgraded.first.take(4).drop(1).all { "/dynamic/" in it.nodes })
        assertTrue(upgraded.first.first().nodes.endsWith("/cap/root.mnt.fixed"))
    }
}
