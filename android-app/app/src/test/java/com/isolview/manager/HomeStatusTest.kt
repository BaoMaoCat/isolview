// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Test

class HomeStatusTest {
    private val active = IsolationView(10L, registered = true, mountRefs = 4)
    private val inactive = IsolationView(11L, registered = false, mountRefs = 1)
    private val status = IsolationStatus(
        configBytes = 20, configTargets = 1, configBaseline = 0,
        utsAvailable = false, utsRelease = "", utsVersion = "",
        views = listOf(active, inactive), bindings = listOf(IsolationBinding(10001, active)),
        projectIds = emptyList(),
    )

    @Test fun loadingAndReadFailureAreDistinctFromIdle() {
        assertEquals(HomeState.Checking, homeStatus(null).state)
        assertEquals(HomeState.Unavailable, homeStatus(DeviceRead.Unavailable("offline")).state)
        val empty = status.copy(views = emptyList(), bindings = emptyList(), configTargets = 0)
        assertEquals(HomeState.Idle, homeStatus(DeviceRead.Available(empty)).state)
    }

    @Test fun countsOnlyRegisteredViewsWithMounts() {
        val summary = homeStatus(DeviceRead.Available(status))
        assertEquals(HomeStatus(HomeState.Running, "1 个视图  ·  已绑定 1 个 UID"), summary)
        val unmounting = status.copy(views = listOf(inactive, active.copy(mountRefs = 0)))
        assertEquals(HomeState.Idle, homeStatus(DeviceRead.Available(unmounting)).state)
    }

    @Test fun bindingToAnInactiveViewDoesNotCountAsWorking() {
        val partial = status.copy(bindings = listOf(IsolationBinding(10001, inactive)))
        assertEquals(HomeState.Partial, homeStatus(DeviceRead.Available(partial)).state)
    }
}
