// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Test

class NodeOverrideTest {
    private val instance = AssemblyPlanDefaults.standardInstances().first()
    private val template = "E /etc/base.xml f 35236 1000 2000 2 40 55 8 99 1 2 3 4 5 6 7 8 4095 0 2048 0 u:object_r:system_file:s0"
    private fun create(hit: String = "", ref: String = template, parent: Int = 1) =
        NodeTables.fromScan(instance, "/etc/a b.xml", "", emptyList(), listOf("$parent 40 4096", hit, ref))

    @Test fun newFileUsesTemplateButNotItsIdentityOrSpecialBits() {
        val node = create().sized(4097)
        assertEquals("0644", node.permissions)
        assertEquals("/etc/a\\040b.xml", node.fields[1])
        assertEquals(listOf("1000", "2000", "1", "41", "4097", "16", "0"), node.fields.subList(4, 11))
        assertEquals("u:object_r:system_file:s0", node.fields[23])
        assertEquals("0", node.sized(0).fields[9])
        val next = NodeTables.fromScan(instance, "/etc/c", "", listOf(node), listOf("1 40 4096", "", ""))
        assertEquals("42", next.fields[7])
    }

    @Test fun manualEditPreservesExistingContentAndTimestamps() {
        val current = create(template.replace("base.xml", "a\\040b.xml"))
        val edited = current.edited("0600", mapOf(4 to "1234", 23 to ""))
        assertEquals("0600", edited.permissions)
        assertEquals("1234", edited.fields[4])
        assertEquals("99", edited.fields[10])
        assertEquals(current.fields.subList(6, 23), edited.fields.subList(6, 23))
    }

    @Test fun rejectMalformedOrSpecialNodes() {
        for (path in listOf("/proc/version", "/sys/x", "/dev/test", "/etc/../b", "/a\nb", "/data/user/0/app")) {
            assertThrows(IllegalArgumentException::class.java) { NodeTables.validatePath(path) }
        }
        assertThrows(IllegalArgumentException::class.java) { create(parent = 0) }
        assertThrows(IllegalArgumentException::class.java) { create(template.replace("35236", "16877")) }
        val node = create()
        for (pair in listOf(4 to "-1", 12 to "1000000000", 7 to "4294967296", 23 to "u:object_r:bad:s0\nE /x")) {
            assertThrows(IllegalArgumentException::class.java) { node.edited("644", mapOf(pair)) }
        }
        assertThrows(IllegalArgumentException::class.java) { node.edited("0999", emptyMap()) }
    }

    @Test fun targetLabelAndLocalPlanRoundTrip() {
        val label = "u:object_r:vendor_file:s0"
        val node = NodeTables.fromScan(instance, "/etc/x", "", emptyList(), listOf("1 40 4096", "", template, label))
        assertEquals(label, node.fields[23])
        val plan = AssemblyPlanDefaults.createMtDefault()
        val changed = instance.copy(nodeEdits = listOf("/etc/y"), addedNodes = listOf(node.path))
        val saved = plan.copy(mounts = plan.mounts.copy(instances = listOf(changed)))
        assertEquals(changed, AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(saved)).mounts.instances.single())
    }

    @Test fun replayOnlyChangedFieldsOnNewSnapshot() {
        val row = template.replace("base.xml", "a\\040b.xml")
        val first = create(row).edited("0600", mapOf(4 to "12"))
        val rule = NodeRule.capture(first, null, false)
        assertEquals(mapOf(3 to "0600", 4 to "12"), rule.values)
        val latest = create(row.replace("2000", "2222").replace(" 99 ", " 301 "))
        val result = rule.applyTo(latest)
        assertEquals("12", result.fields[4])
        assertEquals("2222", result.fields[5])
        assertEquals("301", result.fields[10])
        assertEquals("0600", result.permissions)
        val again = create(result.fields.joinToString(" ")).edited("0600", mapOf(5 to "42"))
        assertEquals("12", NodeRule.capture(again, rule, false).values[4])
    }

    @Test fun recipePersistsAndInvalidatesOnEachInput() {
        val created = create()
        val rule = NodeRule.capture(created, null, true)
        val inst = instance.copy(addedNodes = listOf(created.path))
        val files = listOf(FileOverride(created.path, "/data/profile/file"))
        val recipe = NodeRecipe(instance.nodes, "original", "copy", rules = listOf(rule))
        val digest = recipe.digest(inst, files)
        val cached = recipe.copy(rulesHash = digest)
        val plan = AssemblyPlanDefaults.createMtDefault()
        val saved = plan.copy(mounts = plan.mounts.copy(instances = listOf(inst.copy(nodeRecipe = cached))))
        val decoded = AssemblyPlanCodec.decode(AssemblyPlanCodec.encode(saved)).mounts.instances.single().nodeRecipe!!
        assertEquals(cached, decoded)
        assertEquals(true, decoded.matches("original", "copy", digest))
        assertEquals(false, decoded.matches("updated", "copy", digest))
        assertEquals(false, decoded.matches("original", null, digest))
        assertEquals(false, decoded.matches("original", "damaged", digest))
        val changed = cached.copy(rules = listOf(rule.copy(values = rule.values + (4 to "45"))))
        assertEquals(false, decoded.matches("original", "copy", changed.digest(inst, files)))
        assertEquals(false, decoded.matches("original", "copy", decoded.digest(inst,
            listOf(FileOverride(created.path, "/data/profile/other")))))
        assertEquals(created.fields, decoded.rules.single().applyTo(create(ref = "")).fields)
    }

    @Test fun importedRuleCannotReplaceContentIdOrInjectRows() {
        val node = create(template)
        for (values in listOf(mapOf(10 to "111"), mapOf(23 to "u:object_r:test:s0\nE /new"))) {
            assertThrows(IllegalArgumentException::class.java) { NodeRule(node.path, values).applyTo(node) }
        }
        assertThrows(IllegalArgumentException::class.java) { NodeRule(node.path, emptyMap()).applyTo(create()) }
    }

    @Test fun staticProcRequiresOwnScopeAndRejectsDynamicBranches() {
        for (path in listOf("/proc/version", "/proc/new", "/proc/sys/example", "/proc/123abc")) {
            NodeTables.validatePath(path, "/proc")
            assertThrows(IllegalArgumentException::class.java) { NodeTables.validatePath(path, "/") }
        }
        for (path in listOf("/proc", "/proc/12", "/proc/1/maps", "/proc/self/x",
            "/proc/thread-self/status", "/proc/net/test", "/sys/x", "/dev/x")) {
            assertThrows(IllegalArgumentException::class.java) { NodeTables.validatePath(path, "/proc") }
        }
    }

    @Test fun procDelegationDistinguishesFilesFromLiveParents() {
        val serve = "F /proc/version\nL /proc/sys/net\nL /proc/uptime\n"
        NodeTables.checkProcDelegation("/proc/sys/network", emptyList(), serve)
        NodeTables.checkProcDelegation("/proc/uptime", emptyList(), serve)
        assertThrows(IllegalArgumentException::class.java) {
            NodeTables.checkProcDelegation("/proc/sys/net/foo", emptyList(), serve)
        }
        val bind = LiveBind("bind", "/mnt/.rp/sys/kernel/random/boot_id", "/proc/sys/kernel/random/boot_id")
        assertThrows(IllegalArgumentException::class.java) {
            NodeTables.checkProcDelegation(bind.destination, listOf(bind), serve)
        }
    }

    @Test fun sysNodesRequireSeparateScopeAndRespectLiveSubtrees() {
        val sys = AssemblyPlanDefaults.standardInstances().single { it.scope == "/sys" }
        val path = "/sys/devices/system/cpu/example"
        NodeTables.validatePath(path, sys.scope)
        val binds = AssemblyPlanDefaults.standardLiveBinds()
        NodeTables.checkProcDelegation(path, binds, "")
        assertThrows(IllegalArgumentException::class.java) {
            NodeTables.checkProcDelegation("/sys/fs/cgroup/example", binds, "")
        }
        assertThrows(IllegalArgumentException::class.java) {
            NodeTables.checkProcDelegation(path, binds, "L /sys/devices/system")
        }
        val node = NodeTables.fromScan(sys, path, "", emptyList(), listOf("1 40 4096", "", "")).sized(7)
        assertEquals("0444", node.permissions)
        assertEquals("u:object_r:sysfs:s0", node.fields[23])
        assertEquals("0", node.fields[9])
    }

    @Test fun procContentKeepsStatSizeAndBlocksIndependent() {
        val proc = AssemblyPlanDefaults.standardInstances().single { it.scope == "/proc" }
        val version = template.replace("/etc/base.xml", "/proc/version")
        val added = NodeTables.fromScan(proc, "/proc/test", "", emptyList(), listOf("1 40 4096", "", version))
        assertEquals("/proc/version", added.reference)
        assertEquals(listOf("0", "0", "0"), added.sized(9000).fields.subList(8, 11))
        val rule = NodeRule.capture(added.edited("0440", mapOf(4 to "1234")), null, true)
        val fresh = NodeTables.fromScan(proc, "/proc/test", "", emptyList(), listOf("1 40 4096", "", ""))
        assertEquals("0444", fresh.permissions)
        assertEquals("0440", rule.applyTo(fresh).permissions)
        assertEquals("1234", rule.applyTo(fresh).fields[4])
        val existing = NodeTables.fromScan(proc, "/proc/version", "", emptyList(), listOf("1 40 4096", version, ""))
        assertEquals(listOf("55", "8", "99"), existing.sized(12).fields.subList(8, 11))
    }
}
