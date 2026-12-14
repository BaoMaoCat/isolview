// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.SpringSpec
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.PathMeasure
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.scale
import androidx.compose.ui.graphics.drawscope.translate
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlin.math.sqrt

internal val IsolViewLogoColor = Color(0xFF0F172A)

// Remotion spring(damping, stiffness, mass) -> Compose spring(dampingRatio, stiffness / mass)
private fun remotionSpring(damping: Float, stiffness: Float, mass: Float): SpringSpec<Float> =
    spring(
        dampingRatio = damping / (2f * sqrt(stiffness * mass)),
        stiffness = stiffness / mass,
        visibilityThreshold = 0.001f,
    )

// 1. 外层断口视界：damping = 18, stiffness = 120, mass = 0.9
private val OuterBoundarySpring = remotionSpring(damping = 18f, stiffness = 120f, mass = 0.9f)

// 2. 内核方块：damping = 14, stiffness = 170, mass = 0.8（延迟 8 帧 @ 30fps ≈ 267ms）
private val InnerCoreSpring = remotionSpring(damping = 14f, stiffness = 170f, mass = 0.8f)
private const val INNER_CORE_DELAY_MS = 267L

@Composable
internal fun IsolViewLogo(
    outerProgress: Float,
    coreProgress: Float,
    modifier: Modifier = Modifier,
    size: Dp = 140.dp,
    color: Color = IsolViewLogoColor,
) {
    val topLeftPath = remember { Path() }
    val bottomRightPath = remember { Path() }
    val segmentPath = remember { Path() }
    val pathMeasure = remember { PathMeasure() }

    Canvas(
        modifier = modifier
            .size(size)
            .semantics { contentDescription = "IsolView" },
    ) {
        val u = this.size.minDimension / 128f
        val stroke = Stroke(
            width = 11f * u,
            cap = StrokeCap.Butt,
            join = StrokeJoin.Round,
        )

        val outerOpacity = (outerProgress / 0.25f).coerceIn(0f, 1f)
        val dashFraction = outerProgress.coerceIn(0f, 1f)
        val shift = 8f * (1f - outerProgress) * u

        if (outerOpacity > 0f && dashFraction > 0f) {
            // 左上断口：M18 89.7 V32 A14 14 0 0 1 32 18 H89.7
            topLeftPath.reset()
            topLeftPath.moveTo(18f * u, 89.7f * u)
            topLeftPath.lineTo(18f * u, 32f * u)
            topLeftPath.arcTo(
                rect = Rect(18f * u, 18f * u, 46f * u, 46f * u),
                startAngleDegrees = 180f,
                sweepAngleDegrees = 90f,
                forceMoveTo = false,
            )
            topLeftPath.lineTo(89.7f * u, 18f * u)

            pathMeasure.setPath(topLeftPath, forceClosed = false)
            segmentPath.reset()
            pathMeasure.getSegment(0f, pathMeasure.length * dashFraction, segmentPath, startWithMoveTo = true)
            translate(left = -shift, top = -shift) {
                drawPath(segmentPath, color = color, alpha = outerOpacity, style = stroke)
            }

            // 右下断口：M110 38.3 V96 A14 14 0 0 1 96 110 H38.3
            bottomRightPath.reset()
            bottomRightPath.moveTo(110f * u, 38.3f * u)
            bottomRightPath.lineTo(110f * u, 96f * u)
            bottomRightPath.arcTo(
                rect = Rect(82f * u, 82f * u, 110f * u, 110f * u),
                startAngleDegrees = 0f,
                sweepAngleDegrees = 90f,
                forceMoveTo = false,
            )
            bottomRightPath.lineTo(38.3f * u, 110f * u)

            pathMeasure.setPath(bottomRightPath, forceClosed = false)
            segmentPath.reset()
            pathMeasure.getSegment(0f, pathMeasure.length * dashFraction, segmentPath, startWithMoveTo = true)
            translate(left = shift, top = shift) {
                drawPath(segmentPath, color = color, alpha = outerOpacity, style = stroke)
            }
        }

        // 居中内核：以画布中心 (64, 64) 为原点弹簧缩放
        val coreOpacity = (coreProgress / 0.3f).coerceIn(0f, 1f)
        if (coreOpacity > 0f) {
            val coreScale = 0.45f + 0.55f * coreProgress
            scale(scale = coreScale, pivot = Offset(64f * u, 64f * u)) {
                drawRoundRect(
                    color = color,
                    topLeft = Offset(44.5f * u, 44.5f * u),
                    size = Size(39f * u, 39f * u),
                    cornerRadius = CornerRadius(7.7f * u, 7.7f * u),
                    alpha = coreOpacity,
                )
            }
        }
    }
}

@Composable
internal fun IsolViewSplashOverlay(
    backgroundColor: Color,
    onFinished: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val outerSpring = remember { Animatable(0f) }
    val coreSpring = remember { Animatable(0f) }
    val exitProgress = remember { Animatable(0f) }

    LaunchedEffect(Unit) {
        withFrameNanos { }
        coroutineScope {
            launch { outerSpring.animateTo(1f, animationSpec = OuterBoundarySpring) }
            launch {
                delay(INNER_CORE_DELAY_MS)
                coreSpring.animateTo(1f, animationSpec = InnerCoreSpring)
            }
        }
        delay(180L)
        exitProgress.animateTo(1f, animationSpec = tween(durationMillis = 260))
        onFinished()
    }

    val overlayAlpha = 1f - exitProgress.value
    val logoExitScale = 1f + 0.04f * exitProgress.value

    Box(
        modifier = modifier
            .fillMaxSize()
            .graphicsLayer { alpha = overlayAlpha }
            .background(backgroundColor)
            .pointerInput(Unit) {
                awaitPointerEventScope {
                    while (true) {
                        awaitPointerEvent(PointerEventPass.Initial).changes.forEach { it.consume() }
                    }
                }
            },
        contentAlignment = Alignment.Center,
    ) {
        IsolViewLogo(
            outerProgress = outerSpring.value,
            coreProgress = coreSpring.value,
            modifier = Modifier.graphicsLayer {
                scaleX = logoExitScale
                scaleY = logoExitScale
            },
            size = 140.dp,
            color = IsolViewLogoColor,
        )
    }
}
