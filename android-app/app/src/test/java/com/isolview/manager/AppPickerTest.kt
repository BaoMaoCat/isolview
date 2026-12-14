// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Test

class AppPickerTest {
    private val alpha = ManagedApp("com.example.alpha", "Alpha", 10025)
    private val beta = ManagedApp("com.example.beta", "Beta", 10026)
    private val zeta = ManagedApp("com.example.zeta", "Zeta", 10026)
    private val apps = listOf(zeta, alpha, beta)

    @Test fun configuredAppsComeFirstAndSharedUidAppsStayTogetherInTheConfiguredGroup() {
        assertEquals(listOf(beta, zeta, alpha), filterManagedApps(apps, setOf(10026L), ""))
    }

    @Test fun nameAndPackageSearchUseCaseInsensitiveMatchingAndKeepConfiguredAppsFirst() {
        assertEquals(listOf(beta, zeta, alpha), filterManagedApps(apps, setOf(10026L), " A "))
        assertEquals(listOf(zeta), filterManagedApps(apps, setOf(10026L), "COM.EXAMPLE.Z"))
        assertEquals(listOf(alpha), filterManagedApps(apps, setOf(10026L), "ALPHA"))
    }

    @Test fun pendingLabelIsReplacedByReadbackFailure() {
        val add = AppSwitchFeedback("first", alpha.packageName, requested = true)
        assertEquals(true, add.pending)
        assertEquals("正在添加…", add.label)
        assertEquals("正在移除…", add.copy(requested = false).label)
        val failure = add.copy(error = "回读失败")
        assertEquals(false, failure.pending)
        assertEquals("回读失败", failure.label)
    }

    @Test fun switchCanReflectNewMembershipBeforeReorderingSharedUidRows() {
        val before = setOf(alpha.uid)
        val after = setOf(beta.uid)
        val oldOrder = filterManagedApps(apps, before, "")
        assertEquals(listOf(alpha, beta, zeta), oldOrder)
        assertEquals(listOf(false, true, true), oldOrder.map { it.uid in after })
        assertEquals(listOf(beta, zeta, alpha), filterManagedApps(apps, after, ""))
    }

    @Test fun unavailableConfigKeepsAlphabeticalOrder() {
        assertEquals(listOf(alpha, beta, zeta), filterManagedApps(apps, null, ""))
    }
}
