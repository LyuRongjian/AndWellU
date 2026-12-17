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
import androidx.compose.ui.graphics.StrokeJoin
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

private val BodyStroke = Stroke(2.2f, cap = StrokeCap.Round, join = StrokeJoin.Round)
private val DetailStroke = Stroke(1.2f, cap = StrokeCap.Round, join = StrokeJoin.Round)

private fun DrawScope.drawControllerBody(path: Path, colors: PreviewColors) {
    withTransform({ translate(0f, 3f) }) {
        drawPath(path, colors.bodyShade)
    }
    drawPath(path, colors.body)
    drawPath(path, colors.outline, style = BodyStroke)
}

private fun buildVpadSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    // Shoulder buttons
    controls += pill(VPADButton.ZL, "ZL", 64f, 14f, 96f, 20f, 13f, 10f)
    controls += pill(VPADButton.ZR, "ZR", 440f, 14f, 96f, 20f, 13f, 10f)
    controls += pill(VPADButton.L, "L", 82f, 38f, 84f, 22f, 11f, 10f)
    controls += pill(VPADButton.R, "R", 434f, 38f, 84f, 22f, 11f, 10f)
    // Face buttons (Nintendo diamond)
    controls += circle(VPADButton.X, "X", 466f, 100f, 16f, 15f)
    controls += circle(VPADButton.Y, "Y", 436f, 130f, 16f, 15f)
    controls += circle(VPADButton.A, "A", 496f, 130f, 16f, 15f)
    controls += circle(VPADButton.B, "B", 466f, 160f, 16f, 15f)
    // D-pad
    addDpad(
        controls, 122f, 220f, 30f, 20f,
        VPADButton.UP, VPADButton.DOWN, VPADButton.LEFT, VPADButton.RIGHT,
    )
    // Center extra buttons
    controls += circle(VPADButton.MINUS, "-", 250f, 208f, 11f, 14f)
    controls += circle(VPADButton.HOME, "HOME", 300f, 208f, 13f, 7f)
    controls += circle(VPADButton.PLUS, "+", 350f, 208f, 11f, 14f)
    controls += circle(VPADButton.MIC, "MIC", 270f, 240f, 11f, 7f)
    controls += circle(VPADButton.SCREEN, "TV", 330f, 240f, 11f, 7f)

    val sticks = listOf(
        StickSpec(
            center = Offset(122f, 130f),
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
            center = Offset(472f, 220f),
            radius = 28f,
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
                moveTo(106f, 44f)
                lineTo(494f, 44f)
                cubicTo(540f, 44f, 558f, 64f, 558f, 108f)
                lineTo(557f, 242f)
                cubicTo(557f, 276f, 526f, 304f, 480f, 304f)
                lineTo(120f, 304f)
                cubicTo(74f, 304f, 43f, 276f, 43f, 242f)
                lineTo(42f, 108f)
                cubicTo(42f, 64f, 60f, 44f, 106f, 44f)
                close()
            }
            drawControllerBody(path, colors)
            // Recessed screen bezel and display (16:9 glass)
            drawRoundRect(
                color = colors.bodyShade,
                topLeft = Offset(182f, 60f),
                size = Size(232f, 130f),
                cornerRadius = CornerRadius(18f),
            )
            drawRoundRect(
                color = colors.outline.copy(alpha = 0.55f),
                topLeft = Offset(182f, 60f),
                size = Size(232f, 130f),
                cornerRadius = CornerRadius(18f),
                style = DetailStroke,
            )
            drawRoundRect(
                color = colors.screen,
                topLeft = Offset(195f, 67f),
                size = Size(206f, 116f),
                cornerRadius = CornerRadius(8f),
            )
            drawRoundRect(
                color = colors.outline.copy(alpha = 0.65f),
                topLeft = Offset(195f, 67f),
                size = Size(206f, 116f),
                cornerRadius = CornerRadius(8f),
                style = DetailStroke,
            )
            // Soft glare on the glass
            drawLine(
                color = colors.outline.copy(alpha = 0.22f),
                start = Offset(208f, 75f),
                end = Offset(250f, 75f),
                strokeWidth = 2f,
                cap = StrokeCap.Round,
            )
            // Camera lens above the display
            drawCircle(colors.bodyShade, 4.2f, Offset(300f, 51f))
            drawCircle(colors.outline.copy(alpha = 0.8f), 2.2f, Offset(300f, 51f))
        },
    )
}

private fun buildProSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    controls += pill(ProButton.ZL, "ZL", 76f, 16f, 128f, 20f, 13f, 10f)
    controls += pill(ProButton.ZR, "ZR", 396f, 16f, 128f, 20f, 13f, 10f)
    controls += pill(ProButton.L, "L", 96f, 40f, 108f, 22f, 11f, 10f)
    controls += pill(ProButton.R, "R", 396f, 40f, 108f, 22f, 11f, 10f)
    controls += circle(ProButton.MINUS, "-", 264f, 84f, 11f, 14f)
    controls += circle(ProButton.HOME, "HOME", 300f, 80f, 14f, 7f)
    controls += circle(ProButton.PLUS, "+", 336f, 84f, 11f, 14f)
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
            center = Offset(155f, 136f),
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
                moveTo(140f, 46f)
                lineTo(460f, 46f)
                cubicTo(524f, 46f, 562f, 78f, 562f, 138f)
                cubicTo(562f, 196f, 548f, 254f, 514f, 302f)
                cubicTo(490f, 334f, 446f, 334f, 418f, 294f)
                cubicTo(404f, 274f, 388f, 268f, 362f, 268f)
                lineTo(238f, 268f)
                cubicTo(212f, 268f, 196f, 274f, 182f, 294f)
                cubicTo(154f, 334f, 110f, 334f, 86f, 302f)
                cubicTo(52f, 254f, 38f, 196f, 38f, 138f)
                cubicTo(38f, 78f, 76f, 46f, 140f, 46f)
                close()
            }
            drawControllerBody(path, colors)
            // Center glossy strip
            drawRoundRect(
                color = colors.bodyShade,
                topLeft = Offset(268f, 178f),
                size = Size(64f, 14f),
                cornerRadius = CornerRadius(7f),
            )
            drawRoundRect(
                color = colors.outline.copy(alpha = 0.45f),
                topLeft = Offset(268f, 178f),
                size = Size(64f, 14f),
                cornerRadius = CornerRadius(7f),
                style = DetailStroke,
            )
        },
    )
}

private fun buildClassicSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    controls += pill(ClassicButton.ZL, "ZL", 92f, 22f, 132f, 20f, 13f, 10f)
    controls += pill(ClassicButton.ZR, "ZR", 376f, 22f, 132f, 20f, 13f, 10f)
    controls += pill(ClassicButton.L, "L", 112f, 46f, 112f, 22f, 11f, 10f)
    controls += pill(ClassicButton.R, "R", 376f, 46f, 112f, 22f, 11f, 10f)
    controls += circle(ClassicButton.MINUS, "-", 264f, 86f, 11f, 14f)
    controls += circle(ClassicButton.HOME, "HOME", 300f, 82f, 14f, 7f)
    controls += circle(ClassicButton.PLUS, "+", 336f, 86f, 11f, 14f)
    controls += circle(ClassicButton.X, "X", 440f, 130f, 16f, 15f)
    controls += circle(ClassicButton.Y, "Y", 410f, 160f, 16f, 15f)
    controls += circle(ClassicButton.A, "A", 470f, 160f, 16f, 15f)
    controls += circle(ClassicButton.B, "B", 440f, 190f, 16f, 15f)
    addDpad(
        controls, 155f, 234f, 29f, 20f,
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
                moveTo(142f, 54f)
                lineTo(458f, 54f)
                cubicTo(520f, 54f, 554f, 84f, 554f, 142f)
                cubicTo(554f, 196f, 542f, 250f, 512f, 288f)
                cubicTo(490f, 316f, 456f, 320f, 428f, 298f)
                cubicTo(414f, 288f, 402f, 280f, 382f, 276f)
                lineTo(218f, 276f)
                cubicTo(198f, 280f, 186f, 288f, 172f, 298f)
                cubicTo(144f, 320f, 110f, 316f, 88f, 288f)
                cubicTo(58f, 250f, 46f, 196f, 46f, 142f)
                cubicTo(46f, 84f, 80f, 54f, 142f, 54f)
                close()
            }
            drawControllerBody(path, colors)
            // Subtle center detail
            drawRoundRect(
                color = colors.bodyShade,
                topLeft = Offset(268f, 204f),
                size = Size(64f, 12f),
                cornerRadius = CornerRadius(6f),
            )
            drawRoundRect(
                color = colors.outline.copy(alpha = 0.4f),
                topLeft = Offset(268f, 204f),
                size = Size(64f, 12f),
                cornerRadius = CornerRadius(6f),
                style = DetailStroke,
            )
        },
    )
}

private fun buildWiimoteSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    controls += circle(WiimoteButton.MINUS, "-", 236f, 42f, 11f, 14f)
    controls += circle(WiimoteButton.PLUS, "+", 294f, 42f, 11f, 14f)
    addDpad(
        controls, 265f, 96f, 30f, 20f,
        WiimoteButton.UP, WiimoteButton.DOWN, WiimoteButton.LEFT, WiimoteButton.RIGHT,
    )
    controls += circle(WiimoteButton.A, "A", 265f, 164f, 22f, 17f)
    controls += circle(WiimoteButton.B, "B", 265f, 206f, 12f, 12f)
    controls += pill(WiimoteButton.ONE, "1", 221f, 229f, 38f, 22f, 10f, 11f)
    controls += pill(WiimoteButton.TWO, "2", 271f, 229f, 38f, 22f, 10f, 11f)
    controls += circle(WiimoteButton.HOME, "HOME", 265f, 281f, 13f, 7f)
    // Nunchuk buttons
    controls += circle(WiimoteButton.NUNCHUCK_C, "C", 482f, 176f, 12f, 12f)
    controls += circle(WiimoteButton.NUNCHUCK_Z, "Z", 482f, 304f, 13f, 12f)

    val sticks = listOf(
        StickSpec(
            center = Offset(482f, 238f),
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
            // Nunchuk cable, tucked behind both shells
            val cord = Path().apply {
                moveTo(306f, 324f)
                cubicTo(352f, 336f, 390f, 318f, 406f, 282f)
                cubicTo(420f, 252f, 424f, 200f, 446f, 152f)
            }
            drawPath(
                cord,
                colors.outline.copy(alpha = 0.85f),
                style = Stroke(2.6f, cap = StrokeCap.Round, join = StrokeJoin.Round),
            )
            // Wii Remote body
            val wiimote = Path().apply {
                moveTo(232f, 6f)
                lineTo(298f, 6f)
                cubicTo(320f, 6f, 333f, 20f, 333f, 44f)
                cubicTo(333f, 112f, 335f, 190f, 333f, 286f)
                cubicTo(332f, 314f, 314f, 334f, 286f, 334f)
                lineTo(244f, 334f)
                cubicTo(216f, 334f, 198f, 314f, 197f, 286f)
                cubicTo(195f, 190f, 197f, 112f, 197f, 44f)
                cubicTo(197f, 20f, 210f, 6f, 232f, 6f)
                close()
            }
            drawControllerBody(wiimote, colors)
            // Speaker holes
            for (i in 0..2) {
                drawCircle(
                    colors.outline.copy(alpha = 0.6f),
                    1.8f,
                    Offset(247f + i * 18f, 260f),
                )
            }
            // Wrist strap slot
            drawRoundRect(
                color = colors.screen,
                topLeft = Offset(252f, 314f),
                size = Size(26f, 7f),
                cornerRadius = CornerRadius(3.5f),
            )
            drawRoundRect(
                color = colors.outline.copy(alpha = 0.5f),
                topLeft = Offset(252f, 314f),
                size = Size(26f, 7f),
                cornerRadius = CornerRadius(3.5f),
                style = DetailStroke,
            )
            // Nunchuk body
            val nunchuk = Path().apply {
                moveTo(472f, 144f)
                cubicTo(510f, 138f, 542f, 160f, 546f, 194f)
                cubicTo(550f, 226f, 536f, 256f, 520f, 282f)
                cubicTo(508f, 302f, 502f, 324f, 476f, 326f)
                cubicTo(448f, 328f, 426f, 312f, 424f, 286f)
                cubicTo(422f, 262f, 438f, 242f, 442f, 218f)
                cubicTo(446f, 192f, 440f, 162f, 472f, 144f)
                close()
            }
            drawControllerBody(nunchuk, colors)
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
        outline = colorScheme.onSurfaceVariant.copy(alpha = 0.68f),
        screen = colorScheme.surfaceContainerLowest,
        button = colorScheme.surfaceContainerHighest,
        buttonBorder = colorScheme.outline.copy(alpha = 0.65f),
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
                drawCircle(
                    colors.outline.copy(alpha = 0.28f),
                    stick.radius * 0.78f,
                    stick.center,
                    style = Stroke(1f),
                )
                drawCircle(
                    ringColor,
                    stick.radius,
                    stick.center,
                    style = Stroke(2.2f),
                )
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
                if (!clickActive && !clickPending && !moving) {
                    drawCircle(
                        colors.outline.copy(alpha = 0.45f),
                        stick.radius * 0.42f,
                        knobCenter,
                        style = Stroke(1f),
                    )
                }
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