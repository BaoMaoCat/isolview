// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class IsolationProtocolTest {
    @Test fun parsesEmptyStatus() {
        val status = IsolationProtocol.parseStatus("""
            #ISOL_STATUS v3
            cfg_bytes 8081
            cfg_targets 1
            cfg_baseline 158
            uts_have 0
            uts_release
            uts_version
            views 0
            bind 0
            proj 0
        """.trimIndent())

        assertFalse(status.utsAvailable)
        assertEquals("", status.utsVersion)
        assertTrue(status.views.isEmpty())
        assertTrue(status.bindings.isEmpty())
        assertEquals(1, status.unboundTargetCount)
    }

    @Test fun parsesPopulatedStatusAndPreservesUtsVersion() {
        val status = IsolationProtocol.parseStatus("""
            #ISOL_STATUS v3
            cfg_bytes 94
            cfg_targets 3
            cfg_baseline 2
            uts_have 1
            uts_release 6.1.162-g5e141ee5ad91-dirty
            uts_version Linux version 6.1.162 (builder@host) #185 SMP
            views 1
            V 4026536894 1 0
            bind 2
            C 10025 4026536894 1 0
            C 10346 4026536894 1 0
            proj 3
            P 42
            P 77
            P 1001
        """.trimIndent())

        val view = IsolationView(4026536894L, true, 0L)
        assertEquals("Linux version 6.1.162 (builder@host) #185 SMP", status.utsVersion)
        assertEquals(view, status.views.single())
        assertEquals(listOf(IsolationBinding(10025, view), IsolationBinding(10346, view)), status.bindings)
        assertEquals(listOf(42L, 77L, 1001L), status.projectIds)
        assertEquals(1, status.unboundTargetCount)
    }

    private val v3Status = """
        #ISOL_STATUS v3
        cfg_bytes 94
        cfg_targets 0
        cfg_baseline 2
        uts_have 0
        uts_release
        uts_version
        views 2
        V 4026536864 1 4
        I 0:715 /\t/mnt/base image\t/data/write layer\t/nodes/root\t/mnt/.live\t/sl\tf1550000-8a42-4d3b-9c7e-123456789abc\t1,8192,3600,80,2000,15\t1,32768,2048,128,1,1
        I 0:716 /system\t/mnt/base\t\t/nodes/sys\t/system\t\t\t\t
        V 4026536865 0 1
        I 0:717 /vendor\t\t/data/vendor\t\t\t\t\t\t
        bind 1
        C 10025 4026536864 1 0
        proj 0
    """.trimIndent().replace("\\t", "\t")

    @Test fun parsesV3InstancesByViewWithoutEquatingRefsToRows() {
        val status = IsolationProtocol.parseStatus(v3Status)
        assertEquals(4L, status.views.first().mountRefs)
        assertEquals(listOf(
            IsolationMountInstance(
                "0:715", "/", "/mnt/base image", "/data/write layer",
                "/nodes/root", "/mnt/.live", "/sl",
                "f1550000-8a42-4d3b-9c7e-123456789abc",
                "1,8192,3600,80,2000,15",
                "1,32768,2048,128,1,1",
            ),
            IsolationMountInstance("0:716", "/system", "/mnt/base", "", "/nodes/sys", "/system", "", "", "", ""),
        ), status.instancesByView[4026536864L])
        assertEquals(listOf(IsolationMountInstance("0:717", "/vendor", "", "/data/vendor", "", "", "", "", "", "")),
            status.instancesByView[4026536865L])
        assertEquals(1, status.bindings.size) // Config and binding sections are sampled separately.
    }

    @Test fun rejectsOrphanInstancesLegacyColumnsAndBadDelimiters() {
        val sixCol = v3Status.replace(
            "I 0:717 /vendor\t\t/data/vendor\t\t\t\t\t\t",
            "I 0:717 /vendor\t\t/data/vendor\t\t\t",
        )
        val threeCol = v3Status.replace(
            "I 0:717 /vendor\t\t/data/vendor\t\t\t\t\t\t",
            "I 0:717 /vendor\t\t/data/vendor",
        )
        for (text in listOf(
            v3Status.replace("V 4026536864 1 4\n", ""),
            v3Status.replace("/\t/mnt/base image", "/ /mnt/base image"),
            sixCol,
            threeCol,
        )) {
            assertThrows(IllegalArgumentException::class.java) { IsolationProtocol.parseStatus(text) }
        }
    }

    @Test fun rejectsOldAndUnknownStatusHeadersEvenWithoutInstanceRows() {
        val statusWithoutInstances = v3Status.lineSequence().filterNot { it.startsWith("I ") }.joinToString("\n")
        for (header in listOf("#ISOL_STATUS v1", "#ISOL_STATUS v2", "#ISOL_STATUS v4", "")) {
            assertThrows(IllegalArgumentException::class.java) {
                IsolationProtocol.parseStatus(statusWithoutInstances.replace("#ISOL_STATUS v3", header))
            }
        }
    }

    @Test fun refusesToRewriteWhenFirstBaselineMarkerIsInAComment() {
        val original = "# mentions #BASELINE\n10025 42\n#BASELINE\ntmpfs\ttmpfs\t/\t/dev"
        assertThrows(IllegalStateException::class.java) {
            IsolationProtocol.setViewTarget(original, 10025, 42, false)
        }
        assertThrows(IllegalStateException::class.java) {
            IsolationProtocol.setViewTarget(original, 10026, 42, true)
        }
    }

    @Test fun acceptsEmptyConfigButRefusesToEditWithoutBaseline() {
        val config = IsolationProtocol.parseConfig("")
        assertEquals(emptyList<IsolationTarget>(), config.targets)
        assertEquals(emptyList<BaselineMount>(), config.baseline)
        assertThrows(IllegalStateException::class.java) {
            IsolationProtocol.setViewTarget("", 10025, 42, true)
        }
    }

    @Test fun parsesConfigWithoutLosingRawTextOrTabDelimitedValues() {
        val text = "# comment\n10025\n10346 4026536894\n99999 123456789\n\n#BASELINE\n" +
            "ext4\t/dev/block/dm-10\t/\t/\ntmpfs\ttmpfs\t/\t/dev\n"
        val config = IsolationProtocol.parseConfig(text)

        assertEquals(text, config.rawText)
        assertNull(config.targets.first().namespaceInode)
        assertEquals(IsolationTarget(10346, 4026536894L), config.targets[1])
        assertEquals(IsolationTarget(99999, 123456789L), config.targets[2])
        assertEquals(BaselineMount("tmpfs", "tmpfs", "/", "/dev"), config.baseline[1])
    }

    @Test fun addsAndRemovesExactViewTargetWithoutChangingOtherText() {
        val original = "# comments\r\n10025 43\r\n0\r\n\r\n#BASELINE\r\ntmpfs\ttmpfs\t/\t/dev"
        val added = IsolationProtocol.setViewTarget(original, 10026, 42, true)
        assertEquals(original.replace("#BASELINE", "10026 42\r\n#BASELINE"), added)
        assertEquals(added, IsolationProtocol.setViewTarget(added, 10026, 42, true))
        val duplicates = added.replace("#BASELINE", "  10026\t42\r\n10026 43\r\n#BASELINE")
        assertEquals(original.replace("#BASELINE", "10026 43\r\n#BASELINE"),
            IsolationProtocol.setViewTarget(duplicates, 10026, 42, false))
        assertEquals(original, IsolationProtocol.setViewTarget(added, 10026, 42, false))
    }

    @Test fun refusesToAddOverExistingPolicyOrExceedConfigLimit() {
        for (row in listOf("10025", "10025 43")) {
            assertThrows(IllegalStateException::class.java) {
                IsolationProtocol.setViewTarget("$row\n#BASELINE\n", 10025, 42, true)
            }
        }
        val original = "#" + "x".repeat(16 * 1024 - "#\n10025 42\n#BASELINE\n".length) + "\n#BASELINE\n"
        assertThrows(IllegalStateException::class.java) {
            IsolationProtocol.setViewTarget(original, 10025, 42, true)
        }
    }
}
