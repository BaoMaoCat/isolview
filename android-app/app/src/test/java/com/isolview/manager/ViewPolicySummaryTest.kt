// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ViewPolicySummaryTest {
    private val first = IsolationView(4026536894L, true, 0)
    private val second = IsolationView(4026537000L, true, 1)
    private val status = IsolationStatus(0, 5, 0, false, "", "", listOf(first, second), listOf(
        IsolationBinding(10025, first), IsolationBinding(10346, second), IsolationBinding(10346, second),
    ), emptyList())

    @Test fun comparesExactViewAndUidPairs() {
        val missing = IsolationTarget(99999, 123456789)
        val legacyWithoutBinding = IsolationTarget(10026, null)
        val config = IsolationConfig("", listOf(IsolationTarget(10025, null), legacyWithoutBinding,
            IsolationTarget(10346, first.namespaceInode), IsolationTarget(10346, first.namespaceInode), missing), emptyList())
        val summary = ViewPolicySummary(status, config)
        val details = summary.forView(first.namespaceInode)
        assertEquals(setOf(10346L), details.explicit)
        assertEquals(setOf(10025L), details.bound)
        assertEquals(setOf(10346L), details.explicitUnbound)
        assertEquals(setOf(10346L), summary.forView(second.namespaceInode).bound)
        assertEquals(listOf(missing), summary.unassignedTargets)
    }

    @Test fun keepsReportedUidZeroWithoutAttributingItToAnExplicitRule() {
        val config = IsolationProtocol.parseConfig("0\n#BASELINE\next4\t/dev/block/dm-10\t/\t/\n")
        val status = IsolationProtocol.parseStatus("""
            #ISOL_STATUS v3
            cfg_bytes 8081
            cfg_targets 1
            cfg_baseline 158
            uts_have 1
            uts_release 6.1.172-g492b7ab4e839-dirty
            uts_version Linux version test
            views 1
            V 4026536075 1 3
            I 0:719 /proc\t/mnt/base\t/data/local/tmp/d_probe\t\t\t\t\t\t
            I 0:718 /data\t/mnt/base\t/data/local/tmp/d_probe\t\t\t\t\t\t
            I 0:717 /\t/mnt/base\t/data/local/tmp/d_probe\t\t\t\t\t\t
            bind 1
            C 0 4026536075 1 3
            proj 0
        """.trimIndent().replace("\\t", "\t"))

        val details = ViewPolicySummary(status, config).forView(4026536075L)
        assertEquals(emptySet<Long>(), details.explicit)
        assertEquals(setOf(0L), details.bound)
        assertEquals(emptySet<Long>(), details.explicitUnbound)
    }

    @Test fun unavailableConfigDoesNotBecomeZero() {
        val details = ViewPolicySummary(status, null).forView(first.namespaceInode)
        assertNull(details.explicit)
        assertNull(details.explicitUnbound)
        assertEquals(setOf(10025L), details.bound)
    }
}
