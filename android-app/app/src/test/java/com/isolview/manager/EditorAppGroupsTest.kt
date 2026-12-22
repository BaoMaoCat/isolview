// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Test

class EditorAppGroupsTest {
    private val apps = EditorAppGroups(
        listOf(
            ManagedApp("one", "A", 10001),
            ManagedApp("two", "B", 10001, searchOnly = true),
            ManagedApp("other", "C", 10002, otherView = "view_b"),
            ManagedApp("missing", "D", -1),
            ManagedApp("uninstalled", "E", -1),
        )
    )

    @Test fun sharedUidIsOneSelectionIncludingSearchOnlyPackages() {
        assertEquals(setOf("one", "two"), apps.selected(listOf("two")))
        val added = apps.toggle(emptyList(), "two", true)
        assertEquals(listOf("one", "two"), added)
        assertEquals(added, apps.toggle(added, "one", true))
        assertEquals(emptyList<String>(), apps.toggle(added, "two", false))
    }

    @Test fun foreignUidCannotBeAddedButOldConflictCanBeRemoved() {
        assertEquals(emptyList<String>(), apps.toggle(emptyList(), "other", true))
        assertEquals("view_b", apps.conflicts(setOf("other")).single().otherView)
        assertEquals(listOf("one"), apps.toggle(listOf("other", "one"), "other", false))
    }

    @Test fun missingAppsAreNotGroupedByNegativeUid() {
        assertEquals(setOf("missing"), apps.selected(listOf("missing")))
        assertEquals(listOf("uninstalled"), apps.toggle(listOf("uninstalled", "missing"), "missing", false))
    }
}
