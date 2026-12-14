/*
 * Copyright 2025 Kyant
 * Licensed under the Apache License, Version 2.0.
 * Modified for IsolView integration.
 */
package com.kyant.backdrop.catalog.utils

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.spring
import androidx.compose.foundation.MutatorMutex
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.util.VelocityTracker
import androidx.compose.ui.unit.IntSize
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlin.math.abs
import android.os.SystemClock
import android.util.Log

class DampedDragAnimation(
    private val animationScope: CoroutineScope,
    val initialValue: Float,
    val valueRange: ClosedRange<Float>,
    val visibilityThreshold: Float,
    val initialScale: Float,
    val pressedScale: Float,
    val onDragStarted: DampedDragAnimation.(position: Offset) -> Unit,
    val onDragStopped: DampedDragAnimation.() -> Unit,
    val onDrag: DampedDragAnimation.(size: IntSize, dragAmount: Offset) -> Unit,
) {
    private val valueAnimationSpec = spring(1f, 1000f, visibilityThreshold)
    private val velocityAnimationSpec = spring(0.5f, 300f, visibilityThreshold * 10f)
    private val pressProgressAnimationSpec = spring(1f, 1000f, 0.001f)
    private val scaleXAnimationSpec = spring(0.6f, 250f, 0.001f)
    private val scaleYAnimationSpec = spring(0.7f, 250f, 0.001f)
    private val valueAnimation = Animatable(initialValue, visibilityThreshold)
    private val velocityAnimation = Animatable(0f, 5f)
    private val pressProgressAnimation = Animatable(0f, 0.001f)
    private val scaleXAnimation = Animatable(initialScale, 0.001f)
    private val scaleYAnimation = Animatable(initialScale, 0.001f)
    private val mutatorMutex = MutatorMutex()
    private val velocityTracker = VelocityTracker()
    private var lastDragLogAt = 0L
    private var lastAnimationLogAt = 0L
    private var tabWidthPx = 0f
    private var panelOffsetPx = 0f

    fun updateLogGeometry(tabWidthPx: Float, panelOffsetPx: Float) {
        this.tabWidthPx = tabWidthPx
        this.panelOffsetPx = panelOffsetPx
    }

    private fun logState(event: String, detail: String = "") {
        val lensOffsetPx = value * tabWidthPx + panelOffsetPx
        val targetOffsetPx = targetValue * tabWidthPx + panelOffsetPx
        Log.d(TAG, "$event value=$value target=$targetValue lensOffsetPx=$lensOffsetPx targetOffsetPx=$targetOffsetPx tabWidthPx=$tabWidthPx panelOffsetPx=$panelOffsetPx velocity=$velocity press=$pressProgress scale=($scaleX,$scaleY) $detail")
    }

    companion object {
        private const val TAG = "IsolViewNav"
        private const val LOG_INTERVAL_MS = 16L
    }

    val value: Float get() = valueAnimation.value
    val progress: Float get() = (value - valueRange.start) / (valueRange.endInclusive - valueRange.start)
    val targetValue: Float get() = valueAnimation.targetValue
    val pressProgress: Float get() = pressProgressAnimation.value
    val scaleX: Float get() = scaleXAnimation.value
    val scaleY: Float get() = scaleYAnimation.value
    val velocity: Float get() = velocityAnimation.value

    val modifier: Modifier = Modifier.pointerInput(Unit) {
        inspectDragGestures(
            onDragStart = { down ->
                Log.d(TAG, "gesture start position=${down.position} size=$size")
                onDragStarted(down.position)
                press()
            },
            onDragEnd = {
                logState("gesture end", "position=${it.position}")
                onDragStopped()
                release()
            },
            onDragCancel = {
                logState("gesture cancel")
                onDragStopped()
                release()
            }
        ) { change, dragAmount ->
            val now = SystemClock.uptimeMillis()
            if (now - lastDragLogAt >= LOG_INTERVAL_MS) {
                lastDragLogAt = now
                logState("drag", "delta=$dragAmount position=${change.position}")
            }
            onDrag(size, dragAmount)
        }
    }

    fun press() {
        logState("press start")
        velocityTracker.resetTracking()
        animationScope.launch {
            launch { pressProgressAnimation.animateTo(1f, pressProgressAnimationSpec) }
            launch { scaleXAnimation.animateTo(pressedScale, scaleXAnimationSpec) }
            launch { scaleYAnimation.animateTo(pressedScale, scaleYAnimationSpec) }
        }
    }

    fun release() {
        logState("release requested")
        animationScope.launch {
            androidx.compose.runtime.withFrameNanos { }
            if (value != targetValue) {
                val threshold = (valueRange.endInclusive - valueRange.start) * 0.025f
                snapshotFlow { valueAnimation.value }.filter { abs(it - valueAnimation.targetValue) < threshold }.first()
            }
            logState("release animation start")
            val pressJob = launch {
                pressProgressAnimation.animateTo(0f, pressProgressAnimationSpec)
                logState("release press animation end")
            }
            val scaleXJob = launch {
                scaleXAnimation.animateTo(initialScale, scaleXAnimationSpec)
                logState("release scaleX animation end")
            }
            val scaleYJob = launch {
                scaleYAnimation.animateTo(initialScale, scaleYAnimationSpec)
                logState("release scaleY animation end")
            }
            pressJob.join()
            scaleXJob.join()
            scaleYJob.join()
            logState("release animation complete")
        }
    }

    fun updateValue(value: Float) {
        val targetValue = value.coerceIn(valueRange)
        animationScope.launch {
            launch { valueAnimation.animateTo(targetValue, valueAnimationSpec) { updateVelocity() } }
        }
    }

    fun animateToValue(value: Float) {
        val requestedTarget = value.coerceIn(valueRange)
        logState("animate requested", "requested=$value clamped=$requestedTarget")
        animationScope.launch {
            mutatorMutex.mutate {
                logState("animate start", "target=$requestedTarget")
                press()
                val valueJob = launch {
                    valueAnimation.animateTo(requestedTarget, valueAnimationSpec) {
                        val now = SystemClock.uptimeMillis()
                        if (now - lastAnimationLogAt >= LOG_INTERVAL_MS) {
                            lastAnimationLogAt = now
                            logState("animate progress")
                        }
                    }
                    logState("animate value end", "target=$requestedTarget")
                }
                if (velocity != 0f) launch { velocityAnimation.animateTo(0f, velocityAnimationSpec) }
                valueJob.join()
                release()
                logState("animate sequence end", "target=$requestedTarget")
            }
        }
    }

    private fun updateVelocity() {
        velocityTracker.addPosition(SystemClock.uptimeMillis(), Offset(value, 0f))
        val targetVelocity = velocityTracker.calculateVelocity().x / (valueRange.endInclusive - valueRange.start)
        animationScope.launch { velocityAnimation.animateTo(targetVelocity, velocityAnimationSpec) }
        val now = SystemClock.uptimeMillis()
        if (now - lastAnimationLogAt >= LOG_INTERVAL_MS) {
            lastAnimationLogAt = now
            logState("drag velocity", "measured=$targetVelocity")
        }
    }
}
