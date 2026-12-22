// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class NamedAssemblyTest {
    private val plan = AssemblyPlanDefaults.createMtDefault()

    @Test fun mountUsesViewNameAndDefersBindingUntilVerified() {
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        assertTrue(NamedAssembly.validate(plan).isEmpty())
        assertTrue(script.contains("define name=mt_default baseline=/mnt/base mntmap=/data/local/tmp/cap/root.mnt.fixed"))
        assertTrue(script.contains("mntinfo=/data/isolation/profiles/mt_default/mountinfo.runtime servelist=/data/local/tmp/cap/serve_list.txt"))
        assertTrue(script.contains("awk '\$5 ~ /^\\/apex\\//' /proc/1/mountinfo"))
        for (instance in plan.mounts.instances) {
            assertTrue(script.contains("view=mt_default,nodes=${instance.nodes},scope=${instance.scope}"))
        }
        assertTrue(script.contains("bind name=%s uid=%s"))
        assertTrue(script.indexOf("host verified") < script.indexOf("'bind name=%s"))
        assertTrue(script.contains("for uid in \$BOUND"))
        assertTrue(script.contains("trap 'rollback_on_exit' EXIT"))
        assertTrue(script.contains("delta_free || step_abort"))
        assertTrue(script.contains("holder_matches"))
        assertIndependent(script)
    }

    @Test fun independentStoragePrecedesMoveAndUidBinding() {
        val script = PlanScriptBuilder.buildMountScript(plan, named = true)
        val preflight = PlanScriptBuilder.buildMountScript(plan, named = true, preflightOnly = true)
        assertTrue("[ -x /data/adb/isolview/isolview-storage ]" in preflight)
        assertFalse("ck storage " in preflight)
        assertFalse("/data/media/0/Android/" in script)
        assertFalse("chmod 2775" in script)
        val mount = script.indexOf("ck storage /data/adb/isolview/isolview-storage mount ")
        val move = script.indexOf("ck move bb_mount")
        val check = script.indexOf("mounted[\$2]++")
        val bind = script.indexOf("'bind name=%s")
        assertTrue(mount >= 0 && mount < move && move < check && check < bind)
    }

    @Test fun selectiveReleaseRequiresTrustedHolderAndNoReferences() {
        val script = PlanScriptBuilder.buildUmountScript(plan, clearDelta = true, named = true)
        assertTrue(script.contains("/data/isolation/holders/\$NAME.pid"))
        assertTrue(script.contains("holder_matches || step_abort"))
        assertTrue(script.contains("unbind name=%s uid=%s"))
        assertTrue(script.contains("apps=0"))
        assertTrue(script.contains("drop_when_free || step_abort"))
        assertTrue(script.indexOf("drop_when_free || step_abort") < script.indexOf("rm -rf"))
        assertFalse(PlanScriptBuilder.buildUmountScript(plan, false, true).contains("rm -rf"))
        assertIndependent(script)
    }

    @Test fun invalidInputsAndOptionalList() {
        val noList = plan.copy(mounts = plan.mounts.copy(instances = plan.mounts.instances.map { it.copy(useServelist = false) }))
        assertFalse(NamedAssembly.definition(noList).contains("servelist="))
        assertFalse(NamedAssembly.validate(plan.copy(mounts = plan.mounts.copy(mntinfo = "/a b"))).isEmpty())
        assertFalse(NamedAssembly.validDelta("/data/isolation/delta/../delta"))
        assertFalse(NamedAssembly.validDelta("/data/isolation/delta"))
    }

    private fun assertIndependent(script: String) {
        // The shell glob [!0-9] validates numbers. Inspect every namespace write
        // separately, including global commands that don't use a literal "!0".
        val writes = script.lineSequence().filter { "> /proc/isolation/ns" in it }.toList()
        assertTrue(writes.isNotEmpty())
        for (line in writes) {
            assertTrue(line, "printf '!%s\\n' \"\$INUM\"" in line || "printf \"self\\n\"" in line)
        }
        assertFalse(script.replace("[!0-9]", "").contains("!0"))
        for (forbidden in listOf( "cleanup_holders", "/proc/isolation/config", "/proc/isolation/uts",
            "/proc/isolation/proj", "/data/isolation/targets", ".isolview_holder.pid")) {
            assertFalse(forbidden, script.contains(forbidden))
        }
    }
}
