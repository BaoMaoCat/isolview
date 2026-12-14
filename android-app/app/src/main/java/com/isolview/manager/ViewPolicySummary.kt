// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

internal class ViewPolicySummary(status: IsolationStatus, config: IsolationConfig?) {
    private val explicitByView = config?.targets?.filter { it.namespaceInode != null }
        ?.groupBy({ it.namespaceInode }, { it.uid })?.mapValues { it.value.toSet() }
    private val boundByView = status.bindings.groupBy({ it.view.namespaceInode }, { it.uid })
        .mapValues { it.value.toSet() }
    private val known = status.views.map { it.namespaceInode }.toSet()

    val unassignedTargets = config?.targets?.filter { target ->
        target.namespaceInode?.let { it !in known } == true
    }?.distinct().orEmpty()

    fun forView(inode: Long): ViewPolicyDetails {
        val bound = boundByView[inode].orEmpty()
        return ViewPolicyDetails(explicitByView?.get(inode).orEmpty().takeIf { explicitByView != null },
            bound)
    }
}

internal data class ViewPolicyDetails(val explicit: Set<Long>?, val bound: Set<Long>) {
    val explicitUnbound get() = explicit?.minus(bound)
}
