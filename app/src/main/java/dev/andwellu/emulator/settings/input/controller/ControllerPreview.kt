package dev.andwellu.emulator.settings.input.controller

import android.graphics.Paint
import android.graphics.Typeface
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.withTransform
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.changedToUp
import androidx.compose.ui.input.pointer.pointerInput
import dev.andwellu.emulator.nativeinterface.NativeInput.ClassicButton
import dev.andwellu.emulator.nativeinterface.NativeInput.EmulatedControllerType
import dev.andwellu.emulator.nativeinterface.NativeInput.ProButton
import dev.andwellu.emulator.nativeinterface.NativeInput.VPADButton
import dev.andwellu.emulator.nativeinterface.NativeInput.WiimoteButton
import kotlinx.coroutines.withTimeoutOrNull
import kotlin.math.hypot
import kotlin.math.min

internal const val PREVIEW_DESIGN_WIDTH = 600f
internal const val PREVIEW_DESIGN_HEIGHT = 340f

internal data class StickVector(
    val x: Float = 0f,
    val y: Float = 0f,
) {
    val magnitude: Float get() = hypot(x.toDouble(), y.toDouble()).toFloat().coerceAtMost(1f)
    val angleDegrees: Float
        get() {
            if (magnitude < 0.05f) return 0f
            val degrees = Math.toDegrees(kotlin.math.atan2((-y).toDouble(), x.toDouble())).toFloat()
            return (degrees + 360f) % 360f
        }
}

internal enum class StickSource { Left, Right }

private sealed interface PreviewShape {
    fun contains(point: Offset): Boolean

    data class Circle(val cx: Float, val cy: Float, val r: Float) : PreviewShape {
        override fun contains(point: Offset): Boolean =
            hypot((point.x - cx).toDouble(), (point.y - cy).toDouble()) <= r + 4f
    }

    data class RoundRect(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
    ) : PreviewShape {
        override fun contains(point: Offset): Boolean =
            point.x in (x - 3f)..(x + w + 3f) && point.y in (y - 3f)..(y + h + 3f)
    }
}

private data class PreviewControl(
    val id: Int,
    val label: String,
    val shape: PreviewShape,
    val textSize: Float = 13f,
)

private data class StickSpec(
    val center: Offset,
    val radius: Float,
    val clickId: Int?,
    val clickLabel: String?,
    val upId: Int,
    val downId: Int,
    val leftId: Int,
    val rightId: Int,
    val source: StickSource,
)

private data class ControllerSpec(
    val title: String,
    val controls: List<PreviewControl>,
    val sticks: List<StickSpec>,
    val body: DrawScope.(PreviewColors) -> Unit,
    val extra: DrawScope.(PreviewColors) -> Unit = {},
)

private data class PreviewColors(
    val body: Color,
    val bodyShade: Color,
    val outline: Color,
    val screen: Color,
    val button: Color,
    val buttonBorder: Color,
    val text: Color,
    val active: Color,
    val activeText: Color,
    val pending: Color,
    val pendingBorder: Color,
    val pendingText: Color,
    val stickWell: Color,
    val stickKnob: Color,
    val stickLine: Color,
)

private fun circle(
    id: Int,
    label: String,
    cx: Float,
    cy: Float,
    r: Float,
    textSize: Float = 13f,
) = PreviewControl(id, label, PreviewShape.Circle(cx, cy, r), textSize)

private fun pill(
    id: Int,
    label: String,
    x: Float,
    y: Float,
    w: Float,
    h: Float,
    radius: Float = h / 2f,
    textSize: Float = 10f,
) = PreviewControl(id, label, PreviewShape.RoundRect(x, y, w, h, radius), textSize)

private fun addDpad(
    target: MutableList<PreviewControl>,
    cx: Float,
    cy: Float,
    armLength: Float,
    armThickness: Float,
    upId: Int,
    downId: Int,
    leftId: Int,
    rightId: Int,
) {
    val half = armThickness / 2f
    target += pill(upId, "", cx - half, cy - armLength, armThickness, armLength, 5f)
    target += pill(downId, "", cx - half, cy, armThickness, armLength, 5f)
    target += pill(leftId, "", cx - armLength, cy - half, armLength, armThickness, 5f)
    target += pill(rightId, "", cx, cy - half, armLength, armThickness, 5f)
}

private fun buildVpadSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    // Shoulder buttons
    controls += pill(VPADButton.ZL, "ZL", 68f, 26f, 82f, 22f, 8f, 10f)
    controls += pill(VPADButton.ZR, "ZR", 450f, 26f, 82f, 22f, 8f, 10f)
    controls += pill(VPADButton.L, "L", 84f, 51f, 76f, 22f, 8f, 10f)
    controls += pill(VPADButton.R, "R", 440f, 51f, 76f, 22f, 8f, 10f)
    // Face buttons (Nintendo diamond)
    controls += circle(VPADButton.X, "X", 460f, 104f, 16f, 15f)
    controls += circle(VPADButton.Y, "Y", 430f, 134f, 16f, 15f)
    controls += circle(VPADButton.A, "A", 490f, 134f, 16f, 15f)
    controls += circle(VPADButton.B, "B", 460f, 164f, 16f, 15f)
    // D-pad
    addDpad(
        controls, 126f, 224f, 30f, 20f,
        VPADButton.UP, VPADButton.DOWN, VPADButton.LEFT, VPADButton.RIGHT,
    )
    // Center extra buttons
    controls += circle(VPADButton.MINUS, "-", 252f, 224f, 11f, 14f)
    controls += circle(VPADButton.HOME, "HOME", 300f, 222f, 13f, 7f)
    controls += circle(VPADButton.PLUS, "+", 348f, 224f, 11f, 14f)
    controls += circle(VPADButton.MIC, "MIC", 272f, 254f, 11f, 7f)
    controls += circle(VPADButton.SCREEN, "TV", 328f, 254f, 11f, 7f)

    val sticks = listOf(
        StickSpec(
            center = Offset(126f, 132f),
            radius = 31f,
            clickId = VPADButton.STICKL,
            clickLabel = "L3",
            upId = VPADButton.STICKL_UP,
            downId = VPADButton.STICKL_DOWN,
            leftId = VPADButton.STICKL_LEFT,
            rightId = VPADButton.STICKL_RIGHT,
            source = StickSource.Left,
        ),
        StickSpec(
            center = Offset(474f, 222f),
            radius = 29f,
            clickId = VPADButton.STICKR,
            clickLabel = "R3",
            upId = VPADButton.STICKR_UP,
            downId = VPADButton.STICKR_DOWN,
            leftId = VPADButton.STICKR_LEFT,
            rightId = VPADButton.STICKR_RIGHT,
            source = StickSource.Right,
        ),
    )

    return ControllerSpec(
        title = "Wii U GamePad",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            val path = Path().apply {
                moveTo(112f, 50f)
                quadraticTo(162f, 44f, 300f, 44f)
                quadraticTo(438f, 44f, 488f, 50f)
                quadraticTo(548f, 56f, 552f, 118f)
                lineTo(558f, 244f)
                quadraticTo(560f, 314f, 512f, 316f)
                quadraticTo(470f, 316f, 454f, 268f)
                lineTo(146f, 268f)
                quadraticTo(130f, 316f, 88f, 316f)
                quadraticTo(40f, 314f, 42f, 244f)
                lineTo(48f, 118f)
                quadraticTo(52f, 56f, 112f, 50f)
                close()
            }
            drawPath(path, colors.bodyShade)
            drawPath(path, colors.body)
            drawPath(path, colors.outline, style = Stroke(2f))
            // Screen
            drawRoundRect(
                color = colors.screen,
                topLeft = Offset(214f, 78f),
                size = Size(172f, 116f),
                cornerRadius = CornerRadius(10f),
            )
            drawRoundRect(
                color = colors.outline,
                topLeft = Offset(214f, 78f),
                size = Size(172f, 116f),
                cornerRadius = CornerRadius(10f),
                style = Stroke(1.5f),
            )
            // Camera dot on screen bezel
            drawCircle(colors.outline, 2.5f, Offset(300f, 69f))
        },
    )
}

private fun buildProSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    controls += pill(ProButton.ZL, "ZL", 78f, 18f, 126f, 22f, 8f, 10f)
    controls += pill(ProButton.ZR, "ZR", 396f, 18f, 126f, 22f, 8f, 10f)
    controls += pill(ProButton.L, "L", 96f, 44f, 108f, 22f, 8f, 10f)
    controls += pill(ProButton.R, "R", 396f, 44f, 108f, 22f, 8f, 10f)
    controls += circle(ProButton.MINUS, "-", 266f, 84f, 11f, 14f)
    controls += circle(ProButton.HOME, "HOME", 300f, 80f, 14f, 7f)
    controls += circle(ProButton.PLUS, "+", 334f, 84f, 11f, 14f)
    controls += circle(ProButton.X, "X", 445f, 104f, 16f, 15f)
    controls += circle(ProButton.Y, "Y", 415f, 134f, 16f, 15f)
    controls += circle(ProButton.A, "A", 475f, 134f, 16f, 15f)
    controls += circle(ProButton.B, "B", 445f, 164f, 16f, 15f)
    addDpad(
        controls, 155f, 236f, 30f, 20f,
        ProButton.UP, ProButton.DOWN, ProButton.LEFT, ProButton.RIGHT,
    )

    val sticks = listOf(
        StickSpec(
            center = Offset(155f, 134f),
            radius = 31f,
            clickId = ProButton.STICKL,
            clickLabel = "L3",
            upId = ProButton.STICKL_UP,
            downId = ProButton.STICKL_DOWN,
            leftId = ProButton.STICKL_LEFT,
            rightId = ProButton.STICKL_RIGHT,
            source = StickSource.Left,
        ),
        StickSpec(
            center = Offset(445f, 236f),
            radius = 30f,
            clickId = ProButton.STICKR,
            clickLabel = "R3",
            upId = ProButton.STICKR_UP,
            downId = ProButton.STICKR_DOWN,
            leftId = ProButton.STICKR_LEFT,
            rightId = ProButton.STICKR_RIGHT,
            source = StickSource.Right,
        ),
    )

    return ControllerSpec(
        title = "Wii U Pro Controller",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            val path = Path().apply {
                moveTo(130f, 58f)
                lineTo(470f, 58f)
                quadraticTo(560f, 58f, 554f, 152f)
                quadraticTo(544f, 246f, 510f, 302f)
                quadraticTo(472f, 336f, 448f, 272f)
                lineTo(414f, 228f)
                lineTo(186f, 228f)
                lineTo(152f, 272f)
                quadraticTo(128f, 336f, 90f, 302f)
                quadraticTo(56f, 246f, 46f, 152f)
                quadraticTo(40f, 58f, 130f, 58f)
                close()
            }
            drawPath(path, colors.bodyShade)
            drawPath(path, colors.body)
            drawPath(path, colors.outline, style = Stroke(2f))
            // Glossy center stripe
            drawRoundRect(
                color = colors.bodyShade,
                topLeft = Offset(258f, 174f),
                size = Size(84f, 16f),
                cornerRadius = CornerRadius(8f),
            )
        },
    )
}

private fun buildClassicSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    controls += pill(ClassicButton.ZL, "ZL", 96f, 24f, 128f, 22f, 8f, 10f)
    controls += pill(ClassicButton.ZR, "ZR", 376f, 24f, 128f, 22f, 8f, 10f)
    controls += pill(ClassicButton.L, "L", 116f, 50f, 112f, 22f, 8f, 10f)
    controls += pill(ClassicButton.R, "R", 372f, 50f, 112f, 22f, 8f, 10f)
    controls += circle(ClassicButton.MINUS, "-", 266f, 86f, 11f, 14f)
    controls += circle(ClassicButton.HOME, "HOME", 300f, 82f, 14f, 7f)
    controls += circle(ClassicButton.PLUS, "+", 334f, 86f, 11f, 14f)
    controls += circle(ClassicButton.X, "X", 440f, 130f, 16f, 15f)
    controls += circle(ClassicButton.Y, "Y", 410f, 160f, 16f, 15f)
    controls += circle(ClassicButton.A, "A", 470f, 160f, 16f, 15f)
    controls += circle(ClassicButton.B, "B", 440f, 190f, 16f, 15f)
    addDpad(
        controls, 155f, 232f, 29f, 20f,
        ClassicButton.UP, ClassicButton.DOWN, ClassicButton.LEFT, ClassicButton.RIGHT,
    )

    val sticks = listOf(
        StickSpec(
            center = Offset(155f, 136f),
            radius = 31f,
            clickId = null,
            clickLabel = null,
            upId = ClassicButton.STICKL_UP,
            downId = ClassicButton.STICKL_DOWN,
            leftId = ClassicButton.STICKL_LEFT,
            rightId = ClassicButton.STICKL_RIGHT,
            source = StickSource.Left,
        ),
        StickSpec(
            center = Offset(445f, 252f),
            radius = 27f,
            clickId = null,
            clickLabel = null,
            upId = ClassicButton.STICKR_UP,
            downId = ClassicButton.STICKR_DOWN,
            leftId = ClassicButton.STICKR_LEFT,
            rightId = ClassicButton.STICKR_RIGHT,
            source = StickSource.Right,
        ),
    )

    return ControllerSpec(
        title = "Wii U Classic Controller",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            val path = Path().apply {
                moveTo(136f, 62f)
                lineTo(464f, 62f)
                quadraticTo(540f, 62f, 548f, 132f)
                quadraticTo(548f, 224f, 508f, 286f)
                quadraticTo(478f, 326f, 440f, 290f)
                lineTo(180f, 290f)
                quadraticTo(122f, 326f, 92f, 286f)
                quadraticTo(52f, 224f, 52f, 132f)
                quadraticTo(60f, 62f, 136f, 62f)
                close()
            }
            drawPath(path, colors.bodyShade)
            drawPath(path, colors.body)
            drawPath(path, colors.outline, style = Stroke(2f))
        },
    )
}

private fun buildWiimoteSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    controls += circle(WiimoteButton.PLUS, "+", 222f, 44f, 11f, 14f)
    controls += circle(WiimoteButton.MINUS, "-", 308f, 44f, 11f, 14f)
    addDpad(
        controls, 265f, 94f, 30f, 20f,
        WiimoteButton.UP, WiimoteButton.DOWN, WiimoteButton.LEFT, WiimoteButton.RIGHT,
    )
    controls += circle(WiimoteButton.A, "A", 265f, 162f, 22f, 17f)
    controls += circle(WiimoteButton.B, "B", 265f, 205f, 14f, 13f)
    controls += pill(WiimoteButton.ONE, "1", 225f, 226f, 32f, 22f, 9f, 11f)
    controls += pill(WiimoteButton.TWO, "2", 273f, 226f, 32f, 22f, 9f, 11f)
    controls += circle(WiimoteButton.HOME, "HOME", 265f, 278f, 14f, 7f)
    // Nunchuk buttons
    controls += circle(WiimoteButton.NUNCHUCK_C, "C", 464f, 194f, 13f, 12f)
    controls += circle(WiimoteButton.NUNCHUCK_Z, "Z", 512f, 276f, 14f, 12f)

    val sticks = listOf(
        StickSpec(
            center = Offset(478f, 240f),
            radius = 31f,
            clickId = null,
            clickLabel = null,
            upId = WiimoteButton.NUNCHUCK_UP,
            downId = WiimoteButton.NUNCHUCK_DOWN,
            leftId = WiimoteButton.NUNCHUCK_LEFT,
            rightId = WiimoteButton.NUNCHUCK_RIGHT,
            source = StickSource.Left,
        ),
    )

    return ControllerSpec(
        title = "Wiimote",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            // Nunchuk cable
            val cord = Path().apply {
                moveTo(334f, 236f)
                cubicTo(372f, 236f, 380f, 292f, 416f, 284f)
            }
            drawPath(cord, colors.outline, style = Stroke(3f, cap = StrokeCap.Round))
            // Wiimote body
            drawRoundRect(
                color = colors.bodyShade,
                topLeft = Offset(191f, 18f),
                size = Size(148f, 282f),
                cornerRadius = CornerRadius(28f),
            )
            drawRoundRect(
                color = colors.body,
                topLeft = Offset(188f, 15f),
                size = Size(148f, 282f),
                cornerRadius = CornerRadius(28f),
            )
            drawRoundRect(
                color = colors.outline,
                topLeft = Offset(188f, 15f),
                size = Size(148f, 282f),
                cornerRadius = CornerRadius(28f),
                style = Stroke(2f),
            )
            // Speaker holes
            for (i in 0..3) {
                drawCircle(colors.outline, 2f, Offset(238f + i * 18f, 192f))
            }
            // Nunchuk body
            val nunchuk = Path().apply {
                moveTo(430f, 172f)
                quadraticTo(470f, 150f, 520f, 172f)
                quadraticTo(552f, 212f, 532f, 268f)
                quadraticTo(510f, 318f, 468f, 314f)
                quadraticTo(418f, 312f, 408f, 252f)
                quadraticTo(402f, 198f, 430f, 172f)
                close()
            }
            drawPath(nunchuk, colors.bodyShade)
            drawPath(nunchuk, colors.body)
            drawPath(nunchuk, colors.outline, style = Stroke(2f))
        },
    )
}

private fun buildDisabledSpec(): ControllerSpec = ControllerSpec(
    title = "",
    controls = emptyList(),
    sticks = emptyList(),
    body = {},
)

private fun controllerSpec(type: Int): ControllerSpec = when (type) {
    EmulatedControllerType.VPAD -> buildVpadSpec()
    EmulatedControllerType.PRO -> buildProSpec()
    EmulatedControllerType.CLASSIC -> buildClassicSpec()
    EmulatedControllerType.WIIMOTE -> buildWiimoteSpec()
    else -> buildDisabledSpec()
}

private fun PreviewShape.center(): Offset = when (this) {
    is PreviewShape.Circle -> Offset(cx, cy)
    is PreviewShape.RoundRect -> Offset(x + w / 2f, y + h / 2f)
}

private fun PreviewShape.draw(
    drawScope: DrawScope,
    fill: Color,
    border: Color,
    strokeWidth: Float,
) {
    with(drawScope) {
        when (this@draw) {
            is PreviewShape.Circle -> {
                drawCircle(fill, r, Offset(cx, cy))
                drawCircle(border, r, Offset(cx, cy), style = Stroke(strokeWidth))
            }

            is PreviewShape.RoundRect -> {
                drawRoundRect(
                    color = fill,
                    topLeft = Offset(x, y),
                    size = Size(w, h),
                    cornerRadius = CornerRadius(radius),
                )
                drawRoundRect(
                    color = border,
                    topLeft = Offset(x, y),
                    size = Size(w, h),
                    cornerRadius = CornerRadius(radius),
                    style = Stroke(strokeWidth),
                )
            }
        }
    }
}

@Composable
internal fun ControllerPreview(
    controllerType: Int,
    controlsMapping: Map<Int, String>,
    activeInputNames: Set<String>,
    leftStick: StickVector,
    rightStick: StickVector,
    pendingControlId: Int?,
    onLongPressControl: (id: Int, label: String) -> Unit,
    modifier: Modifier = Modifier,
) {
    val spec = remember(controllerType) { controllerSpec(controllerType) }
    val colorScheme = MaterialTheme.colorScheme
    val colors = PreviewColors(
        body = colorScheme.surfaceContainerHigh,
        bodyShade = colorScheme.surfaceContainer,
        outline = colorScheme.outline,
        screen = colorScheme.surfaceContainerLowest,
        button = colorScheme.surfaceContainerHighest,
        buttonBorder = colorScheme.outlineVariant,
        text = colorScheme.onSurface,
        active = colorScheme.primary,
        activeText = colorScheme.onPrimary,
        pending = colorScheme.tertiaryContainer,
        pendingBorder = colorScheme.tertiary,
        pendingText = colorScheme.onTertiaryContainer,
        stickWell = colorScheme.surfaceContainerLowest,
        stickKnob = colorScheme.onSurfaceVariant,
        stickLine = colorScheme.tertiary,
    )

    val activeIds = remember(controlsMapping, activeInputNames) {
        controlsMapping.filterValues { mappingName ->
            mappingName.substringAfterLast(": ", mappingName) in activeInputNames
        }.keys.toSet()
    }
    val currentOnLongPress by rememberUpdatedState(onLongPressControl)

    fun findHit(designPoint: Offset): Pair<Int, String>? {
        spec.controls.firstOrNull { it.shape.contains(designPoint) }?.let {
            return it.id to it.label
        }
        spec.sticks.firstOrNull { stick ->
            stick.clickId != null &&
                hypot(
                    (designPoint.x - stick.center.x).toDouble(),
                    (designPoint.y - stick.center.y).toDouble(),
                ) <= stick.radius
        }?.let {
            return it.clickId!! to (it.clickLabel ?: "")
        }
        return null
    }

    Canvas(
        modifier = modifier.pointerInput(controllerType) {
            awaitEachGesture {
                val down = awaitFirstDown(
                    requireUnconsumed = false,
                    pass = PointerEventPass.Main,
                )
                val scale = min(
                    size.width / PREVIEW_DESIGN_WIDTH,
                    size.height / PREVIEW_DESIGN_HEIGHT,
                )
                val ox = (size.width - PREVIEW_DESIGN_WIDTH * scale) / 2f
                val oy = (size.height - PREVIEW_DESIGN_HEIGHT * scale) / 2f
                val designPoint = Offset(
                    (down.position.x - ox) / scale,
                    (down.position.y - oy) / scale,
                )
                val hit = findHit(designPoint) ?: return@awaitEachGesture
                var pointerUpOrMoved = false
                val result = withTimeoutOrNull(viewConfiguration.longPressTimeoutMillis) {
                    while (true) {
                        val event = awaitPointerEvent(PointerEventPass.Main)
                        val change = event.changes.firstOrNull { it.id == down.id }
                        if (change == null || change.changedToUp()) {
                            pointerUpOrMoved = true
                            return@withTimeoutOrNull Unit
                        }
                        val distance = hypot(
                            (change.position.x - down.position.x).toDouble(),
                            (change.position.y - down.position.y).toDouble(),
                        ).toFloat()
                        if (distance > viewConfiguration.touchSlop || change.isConsumed) {
                            pointerUpOrMoved = true
                            return@withTimeoutOrNull Unit
                        }
                    }
                    @Suppress("UNREACHABLE_CODE")
                    Unit
                }
                if (result == null && !pointerUpOrMoved) {
                    currentOnLongPress(hit.first, hit.second)
                }
            }
        },
    ) {
        val scale = min(
            size.width / PREVIEW_DESIGN_WIDTH,
            size.height / PREVIEW_DESIGN_HEIGHT,
        )
        val ox = (size.width - PREVIEW_DESIGN_WIDTH * scale) / 2f
        val oy = (size.height - PREVIEW_DESIGN_HEIGHT * scale) / 2f

        withTransform({
            translate(ox, oy)
            scale(scale, scale, pivot = Offset.Zero)
        }) {
            spec.body.invoke(this, colors)
            spec.extra.invoke(this, colors)

            // Sticks
            spec.sticks.forEach { stick ->
                val vector = when (stick.source) {
                    StickSource.Left -> leftStick
                    StickSource.Right -> rightStick
                }
                val activeDirIds = setOf(stick.upId, stick.downId, stick.leftId, stick.rightId)
                    .filter { it in activeIds }.toSet()
                val clickActive = stick.clickId != null && stick.clickId in activeIds
                val clickPending = stick.clickId != null && stick.clickId == pendingControlId
                val moving = vector.magnitude > 0.08f || activeDirIds.isNotEmpty()
                val ringColor = when {
                    clickPending -> colors.pendingBorder
                    clickActive || moving -> colors.active
                    else -> colors.buttonBorder
                }
                val wellColor = when {
                    clickPending -> colors.pending
                    else -> colors.stickWell
                }
                drawCircle(wellColor, stick.radius, stick.center)
                drawCircle(ringColor, stick.radius, stick.center, style = Stroke(2f))
                // Direction ticks around the rim
                val tickRadius = stick.radius + 5f
                val ticks = listOf(
                    Offset(stick.center.x, stick.center.y - tickRadius) to stick.upId,
                    Offset(stick.center.x, stick.center.y + tickRadius) to stick.downId,
                    Offset(stick.center.x - tickRadius, stick.center.y) to stick.leftId,
                    Offset(stick.center.x + tickRadius, stick.center.y) to stick.rightId,
                )
                ticks.forEach { (pos, id) ->
                    if (id in activeIds) {
                        drawCircle(colors.active, 3.5f, pos)
                    }
                }
                val travel = stick.radius * 0.42f
                val knobCenter = Offset(
                    stick.center.x + vector.x.coerceIn(-1f, 1f) * travel,
                    stick.center.y + vector.y.coerceIn(-1f, 1f) * travel,
                )
                drawLine(
                    color = if (moving) colors.active else colors.stickLine,
                    start = stick.center,
                    end = knobCenter,
                    strokeWidth = 3f,
                    cap = StrokeCap.Round,
                )
                val knobColor = when {
                    clickPending -> colors.pendingBorder
                    clickActive || moving -> colors.active
                    else -> colors.stickKnob
                }
                drawCircle(knobColor, stick.radius * 0.42f, knobCenter)
                drawCircle(colors.button, stick.radius * 0.22f, knobCenter)
                if (stick.clickLabel != null) {
                    drawLabel(
                        text = stick.clickLabel,
                        center = Offset(stick.center.x, stick.center.y + stick.radius + 13f),
                        textSize = 8f,
                        color = if (clickActive) colors.active else colors.text.copy(alpha = 0.75f),
                    )
                }
            }

            // Buttons
            spec.controls.forEach { control ->
                val active = control.id in activeIds
                val pending = control.id == pendingControlId
                val fill = when {
                    pending -> colors.pending
                    active -> colors.active
                    else -> colors.button
                }
                val border = when {
                    pending -> colors.pendingBorder
                    active -> colors.active
                    else -> colors.buttonBorder
                }
                val textColor = when {
                    pending -> colors.pendingText
                    active -> colors.activeText
                    else -> colors.text
                }
                val shape = if (active && control.shape is PreviewShape.Circle) {
                    val c = control.shape
                    PreviewShape.Circle(c.cx, c.cy, c.r * 1.08f)
                } else {
                    control.shape
                }
                shape.draw(this, fill, border, if (pending) 3f else 1.5f)
                if (control.label.isNotEmpty()) {
                    drawLabel(
                        text = control.label,
                        center = shape.center(),
                        textSize = control.textSize,
                        color = textColor,
                    )
                }
            }
        }
    }
}

private fun DrawScope.drawLabel(
    text: String,
    center: Offset,
    textSize: Float,
    color: Color,
) {
    val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        this.color = color.toArgb()
        this.textSize = textSize
        this.textAlign = Paint.Align.CENTER
        typeface = Typeface.DEFAULT_BOLD
    }
    val baseline = center.y - (paint.ascent() + paint.descent()) / 2f
    drawContext.canvas.nativeCanvas.drawText(text, center.x, baseline, paint)
}