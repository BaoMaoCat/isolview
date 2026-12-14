// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.*
import org.junit.Test

class WorkspaceTest {
    @Test fun pendingConfigurationIsNotVerified() {
        val state = PreviewSource.snapshot(Scenario.Pending)
        val sample = state.targets.first()
        assertTrue(sample.isolationConfigured)
        assertTrue(sample.awaitingRestart)
        assertEquals(ProcessState.Unknown, sample.process)
        assertEquals(0, state.verifiedCount)
    }

    @Test fun unavailableIsDistinctFromNotReady() {
        val offline = PreviewSource.snapshot(Scenario.Offline)
        assertFalse(offline.backendAvailable)
        assertNull(offline.viewReady)
        assertTrue(offline.targets.all { it.process == ProcessState.Unknown })
        val preparing = PreviewSource.snapshot(Scenario.Preparing)
        assertTrue(preparing.backendAvailable)
        assertEquals(false, preparing.viewReady)
    }

    @Test fun verifiedScenarioOnlyCountsVerifiedProcess() {
        val state = PreviewSource.snapshot(Scenario.Verified)
        assertEquals(1, state.verifiedCount)
        assertEquals(3, state.targets.size)
    }

    @Test fun targetSearchSupportsNameAndCaseInsensitivePackage() {
        val targets = PreviewSource.snapshot(Scenario.Verified).targets
        assertEquals("笔记样例", targets.matching("笔记").single().name)
        assertEquals("文件操作样例", targets.matching(" FILES ").single().name)
        assertTrue(targets.matching("no match").isEmpty())
    }
}
