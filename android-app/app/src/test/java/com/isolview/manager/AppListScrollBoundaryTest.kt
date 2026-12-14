// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.unit.Velocity
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Test

class AppListScrollBoundaryTest {
    private val pageDeltas = mutableListOf<Float>()
    private val pageFlings = mutableListOf<Velocity>()
    private var pageAtLimit = false
    private val boundary = AppListScrollBoundary(
        scrollPage = { delta, _ ->
            pageDeltas.add(delta.y)
            if (pageAtLimit) Offset.Zero else delta
        },
        flingPage = { pageFlings.add(it) },
    )

    private fun drag(y: Float) = boundary.onPreScroll(Offset(6f, y), NestedScrollSource.UserInput)

    @Test
    fun reachingAnEdgeKeepsDragAndFlingInsideUntilNextSwipe() = runBlocking {
        for (y in listOf(-30f, 30f)) {
            boundary.beginGesture(atTop = false, atBottom = false)
            assertEquals(Offset.Zero, drag(y))
            assertEquals(Offset(0f, y), boundary.onPostScroll(
                Offset(0f, y / 2), Offset(6f, y), NestedScrollSource.UserInput,
            ))
            assertEquals(Offset.Zero, drag(y))
            assertEquals(Offset(0f, y), boundary.onPostScroll(
                Offset.Zero, Offset(6f, y), NestedScrollSource.SideEffect,
            ))
            val velocity = Velocity(50f, y * 30)
            assertEquals(Velocity.Zero, boundary.onPreFling(velocity))
            assertEquals(Velocity(0f, velocity.y), boundary.onPostFling(Velocity.Zero, velocity))
        }
        assertEquals(0, pageDeltas.size)
        assertEquals(0, pageFlings.size)
    }

    @Test
    fun pageKeepsRepeatedReversalsAndReleaseUntilNextTouch() = runBlocking {
        for (outward in listOf(-30f, 30f)) {
            pageDeltas.clear()
            boundary.beginGesture(atTop = outward > 0, atBottom = outward < 0)
            val moves = listOf(outward, -outward, outward, -outward)
            for (dy in moves) assertEquals(Offset(0f, dy), drag(dy))
            assertEquals(moves, pageDeltas)
            val release = Velocity(0f, -outward * 30)
            assertEquals(release, boundary.onPreFling(Velocity(50f, release.y)))
            assertEquals(release, pageFlings.last())

            boundary.beginGesture(atTop = outward > 0, atBottom = outward < 0)
            assertEquals(Offset.Zero, drag(-outward))
            assertEquals(Offset.Zero, drag(outward))
            assertEquals(moves, pageDeltas)
        }
    }

    @Test
    fun pageAtLimitKeepsOwnershipOnlyIfItAlreadyMoved() {
        boundary.beginGesture(atTop = true, atBottom = false)
        pageAtLimit = true
        assertEquals(Offset(0f, 15f), drag(15f))
        assertEquals(Offset.Zero, drag(-15f))

        boundary.beginGesture(atTop = true, atBottom = false)
        pageAtLimit = false
        assertEquals(Offset(0f, 15f), drag(15f))
        pageAtLimit = true
        assertEquals(Offset(0f, -15f), drag(-15f))
        pageAtLimit = false
        assertEquals(Offset(0f, 15f), drag(15f))
    }

    @Test
    fun shortListLetsPageScrollInEitherDirection() {
        boundary.beginGesture(atTop = true, atBottom = true)
        assertEquals(Offset(0f, 20f), drag(20f))
        assertEquals(Offset(0f, -20f), drag(-20f))
        assertEquals(listOf(20f, -20f), pageDeltas)
    }
}
