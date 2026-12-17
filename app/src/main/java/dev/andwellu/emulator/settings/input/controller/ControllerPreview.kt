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
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.withTransform
import androidx.compose.ui.graphics.luminance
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
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.sin

internal const val PREVIEW_DESIGN_WIDTH = 600f
internal const val PREVIEW_DESIGN_HEIGHT = 340f

private const val CIRCLE_HIT_SLOP = 5.5f
private const val RECT_HIT_SLOP = 3.5f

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

private enum class ControlPresentation {
    /** 普通实体按键，空闲时也绘制完整按钮。 */
    Button,

    /** 肩键等贴近机身轮廓的半透明按键条，空闲时更低调，按下时完整高亮。 */
    Soft,
}

private enum class ControlIcon { None, Home, Tv, Mic }

private sealed interface PreviewShape {
    fun contains(point: Offset): Boolean
    fun center(): Offset
    fun halfHeight(): Float

    data class Circle(val cx: Float, val cy: Float, val r: Float) : PreviewShape {
        override fun contains(point: Offset): Boolean =
            hypot((point.x - cx).toDouble(), (point.y - cy).toDouble()) <= r + CIRCLE_HIT_SLOP

        override fun center(): Offset = Offset(cx, cy)
        override fun halfHeight(): Float = r
    }

    data class RoundRect(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
    ) : PreviewShape {
        override fun contains(point: Offset): Boolean =
            point.x in (x - RECT_HIT_SLOP)..(x + w + RECT_HIT_SLOP) &&
                point.y in (y - RECT_HIT_SLOP)..(y + h + RECT_HIT_SLOP)

        override fun center(): Offset = Offset(x + w / 2f, y + h / 2f)
        override fun halfHeight(): Float = h / 2f
    }
}

private data class PreviewControl(
    val id: Int,
    val label: String,
    val shape: PreviewShape,
    val textSize: Float = 10f,
    val presentation: ControlPresentation = ControlPresentation.Button,
    val icon: ControlIcon = ControlIcon.None,
    val iconSize: Float = 10f,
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
    val knobRatio: Float = 0.62f,
    val clickLabelOffset: Offset = Offset(0f, radius + 10f),
    /** 大于等于 3 时用正多边形摇杆槽（经典控制器为八边形凹槽）；0 表示圆形。 */
    val socketSides: Int = 0,
)

private data class ControllerSpec(
    val title: String,
    val controls: List<PreviewControl>,
    val sticks: List<StickSpec>,
    val body: DrawScope.(PreviewColors) -> Unit,
)

private data class PreviewColors(
    val bodyTop: Color,
    val bodyMid: Color,
    val bodyBottom: Color,
    val bodyOutline: Color,
    val bodyHighlight: Color,
    val recess: Color,
    val recessBorder: Color,
    val screenTop: Color,
    val screenMid: Color,
    val screenBottom: Color,
    val screenBorder: Color,
    val buttonTop: Color,
    val buttonBottom: Color,
    val buttonBorder: Color,
    val buttonText: Color,
    val highlight: Color,
    val shadow: Color,
    val stickWellTop: Color,
    val stickWellBottom: Color,
    val stickKnobTop: Color,
    val stickKnobBottom: Color,
    val stickKnobDish: Color,
    val stickBorder: Color,
    val active: Color,
    val activeText: Color,
    val pending: Color,
    val pendingBorder: Color,
    val pendingText: Color,
)

private fun circle(
    id: Int,
    label: String,
    cx: Float,
    cy: Float,
    r: Float,
    textSize: Float = 10f,
    presentation: ControlPresentation = ControlPresentation.Button,
    icon: ControlIcon = ControlIcon.None,
    iconSize: Float = 10f,
) = PreviewControl(
    id = id,
    label = label,
    shape = PreviewShape.Circle(cx, cy, r),
    textSize = textSize,
    presentation = presentation,
    icon = icon,
    iconSize = iconSize,
)

private fun pill(
    id: Int,
    label: String,
    x: Float,
    y: Float,
    w: Float,
    h: Float,
    radius: Float = h / 2f,
    textSize: Float = 9f,
    presentation: ControlPresentation = ControlPresentation.Button,
) = PreviewControl(
    id = id,
    label = label,
    shape = PreviewShape.RoundRect(x, y, w, h, radius),
    textSize = textSize,
    presentation = presentation,
)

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
    target += pill(upId, "", cx - half, cy - armLength, armThickness, armLength, 4.5f)
    target += pill(downId, "", cx - half, cy, armThickness, armLength, 4.5f)
    target += pill(leftId, "", cx - armLength, cy - half, armLength, armThickness, 4.5f)
    target += pill(rightId, "", cx, cy - half, armLength, armThickness, 4.5f)
}

private val BodyStroke = Stroke(2.2f, cap = StrokeCap.Round, join = StrokeJoin.Round)

private fun DrawScope.drawShell(
    path: Path,
    colors: PreviewColors,
    topY: Float,
    bottomY: Float,
) {
    withTransform({ translate(0f, 4.5f) }) {
        drawPath(path, colors.shadow.copy(alpha = 0.30f))
    }
    drawPath(
        path = path,
        brush = Brush.verticalGradient(
            colors = listOf(colors.bodyTop, colors.bodyMid, colors.bodyBottom),
            startY = topY,
            endY = bottomY,
        ),
    )
    drawPath(
        path = path,
        brush = Brush.verticalGradient(
            colors = listOf(
                colors.bodyHighlight,
                colors.bodyOutline,
                colors.bodyOutline.copy(alpha = 0.72f),
            ),
            startY = topY,
            endY = bottomY,
        ),
        style = BodyStroke,
    )
}

private fun buildVpadSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    // Shoulder zones at the upper corners
    controls += pill(
        VPADButton.ZL, "ZL", 49.9f, 28.3f, 74.3f, 18.4f, 9f, 8.4f,
        ControlPresentation.Soft,
    )
    controls += pill(
        VPADButton.L, "L", 49.9f, 46.7f, 74.3f, 18.3f, 9f, 8.6f,
        ControlPresentation.Soft,
    )
    controls += pill(
        VPADButton.ZR, "ZR", 475.8f, 28.3f, 74.3f, 18.4f, 9f, 8.4f,
        ControlPresentation.Soft,
    )
    controls += pill(
        VPADButton.R, "R", 475.8f, 46.7f, 74.3f, 18.3f, 9f, 8.6f,
        ControlPresentation.Soft,
    )
    // Face buttons
    controls += circle(VPADButton.X, "X", 499.6f, 138.8f, 11.2f, 10f)
    controls += circle(VPADButton.Y, "Y", 475.4f, 160.1f, 11f, 10f)
    controls += circle(VPADButton.A, "A", 521.4f, 160.1f, 11.2f, 10f)
    controls += circle(VPADButton.B, "B", 499.1f, 180.9f, 11.2f, 10f)
    // D-pad
    addDpad(
        controls, 103.3f, 163.1f, 24f, 14f,
        VPADButton.UP, VPADButton.DOWN, VPADButton.LEFT, VPADButton.RIGHT,
    )
    // Center buttons on the right side
    controls += circle(VPADButton.PLUS, "+", 474.9f, 214.1f, 8.8f, 10.5f)
    controls += circle(VPADButton.MINUS, "-", 474.9f, 242.3f, 8.8f, 10.5f)
    // Bottom row: home, mic and screen buttons use neutral icons instead of logos/silkscreen
    controls += circle(
        VPADButton.HOME, "HOME", 300f, 284.4f, 14.5f, 6.5f,
        icon = ControlIcon.Home, iconSize = 14f,
    )
    controls += circle(
        VPADButton.MIC, "MIC", 267.8f, 287.4f, 10f, 6f,
        icon = ControlIcon.Mic, iconSize = 10.5f,
    )
    controls += circle(
        VPADButton.SCREEN, "TV", 412.9f, 286f, 10.5f, 6.5f,
        icon = ControlIcon.Tv, iconSize = 11.5f,
    )

    val sticks = listOf(
        StickSpec(
            center = Offset(82f, 99.2f),
            radius = 29f,
            clickId = VPADButton.STICKL,
            clickLabel = "L3",
            upId = VPADButton.STICKL_UP,
            downId = VPADButton.STICKL_DOWN,
            leftId = VPADButton.STICKL_LEFT,
            rightId = VPADButton.STICKL_RIGHT,
            source = StickSource.Left,
            clickLabelOffset = Offset(0f, 39f),
        ),
        StickSpec(
            center = Offset(518.9f, 99.2f),
            radius = 29f,
            clickId = VPADButton.STICKR,
            clickLabel = "R3",
            upId = VPADButton.STICKR_UP,
            downId = VPADButton.STICKR_DOWN,
            leftId = VPADButton.STICKR_LEFT,
            rightId = VPADButton.STICKR_RIGHT,
            source = StickSource.Right,
            clickLabelOffset = Offset(0f, 39f),
        ),
    )

    val bodyPath = Path().apply {
        moveTo(104f, 30f)
        lineTo(496f, 30f)
        cubicTo(540f, 30f, 566f, 58f, 566f, 102f)
        lineTo(566f, 240f)
        cubicTo(566f, 286f, 528f, 312f, 472f, 312f)
        lineTo(128f, 312f)
        cubicTo(72f, 312f, 34f, 286f, 34f, 240f)
        lineTo(34f, 102f)
        cubicTo(34f, 58f, 60f, 30f, 104f, 30f)
        close()
    }

    return ControllerSpec(
        title = "Wii U GamePad",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            drawShell(bodyPath, colors, 30f, 312f)
            // Recessed display bezel
            drawRoundRect(
                color = colors.recess,
                topLeft = Offset(151f, 82f),
                size = Size(298f, 172f),
                cornerRadius = CornerRadius(12f),
            )
            drawRoundRect(
                color = colors.recessBorder.copy(alpha = 0.85f),
                topLeft = Offset(151f, 82f),
                size = Size(298f, 172f),
                cornerRadius = CornerRadius(12f),
                style = Stroke(1.6f),
            )
            // Glass
            drawRoundRect(
                brush = Brush.linearGradient(
                    colors = listOf(colors.screenTop, colors.screenMid, colors.screenBottom),
                    start = Offset(161f, 92f),
                    end = Offset(439f, 244f),
                ),
                topLeft = Offset(161f, 92f),
                size = Size(278f, 152f),
                cornerRadius = CornerRadius(6f),
            )
            // Soft diagonal reflections (kept inside the glass)
            val reflectionA = Path().apply {
                moveTo(176f, 96f)
                lineTo(238f, 96f)
                lineTo(194f, 240f)
                lineTo(168f, 240f)
                close()
            }
            drawPath(reflectionA, colors.highlight.copy(alpha = 0.045f))
            val reflectionB = Path().apply {
                moveTo(254f, 96f)
                lineTo(270f, 96f)
                lineTo(226f, 240f)
                lineTo(210f, 240f)
                close()
            }
            drawPath(reflectionB, colors.highlight.copy(alpha = 0.03f))
            drawRoundRect(
                color = colors.screenBorder,
                topLeft = Offset(161f, 92f),
                size = Size(278f, 152f),
                cornerRadius = CornerRadius(6f),
                style = Stroke(1.3f),
            )
            // Camera lens above the screen
            drawCircle(colors.recess, 6.5f, Offset(300f, 58f))
            drawCircle(colors.screenBorder, 5.7f, Offset(300f, 58f), style = Stroke(1.2f))
            drawCircle(colors.screenMid, 2.3f, Offset(300f, 58f))
            // Bottom speaker slots
            drawRoundRect(
                color = colors.recessBorder.copy(alpha = 0.55f),
                topLeft = Offset(118f, 286f),
                size = Size(18f, 4f),
                cornerRadius = CornerRadius(2f),
            )
            drawRoundRect(
                color = colors.recessBorder.copy(alpha = 0.55f),
                topLeft = Offset(464f, 286f),
                size = Size(18f, 4f),
                cornerRadius = CornerRadius(2f),
            )
        },
    )
}

private fun buildProSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    // Shoulder controls tucked along the upper shoulder slopes
    controls += pill(
        ProButton.ZL, "ZL", 173f, 26f, 28f, 17f, 8.5f, 7.6f,
        ControlPresentation.Soft,
    )
    controls += pill(
        ProButton.L, "L", 150f, 43f, 68f, 15.5f, 7.7f, 8f,
        ControlPresentation.Soft,
    )
    controls += pill(
        ProButton.ZR, "ZR", 399f, 26f, 28f, 17f, 8.5f, 7.6f,
        ControlPresentation.Soft,
    )
    controls += pill(
        ProButton.R, "R", 382f, 43f, 68f, 15.5f, 7.7f, 8f,
        ControlPresentation.Soft,
    )
    // Face buttons (diamond layout, lower right)
    controls += circle(ProButton.X, "X", 376f, 169f, 14.2f, 12f)
    controls += circle(ProButton.Y, "Y", 345f, 194f, 14.2f, 12f)
    controls += circle(ProButton.A, "A", 407f, 194f, 14.2f, 12f)
    controls += circle(ProButton.B, "B", 376f, 220f, 14.2f, 12f)
    addDpad(
        controls, 222f, 186f, 32f, 18.5f,
        ProButton.UP, ProButton.DOWN, ProButton.LEFT, ProButton.RIGHT,
    )
    controls += circle(ProButton.MINUS, "-", 265f, 147f, 10f, 11f)
    controls += circle(
        ProButton.HOME, "HOME", 300f, 147f, 11.5f, 6.2f,
        icon = ControlIcon.Home, iconSize = 10.5f,
    )
    controls += circle(ProButton.PLUS, "+", 335f, 147f, 10f, 11f)

    val sticks = listOf(
        StickSpec(
            center = Offset(182f, 127f),
            radius = 29.5f,
            clickId = ProButton.STICKL,
            clickLabel = "L3",
            upId = ProButton.STICKL_UP,
            downId = ProButton.STICKL_DOWN,
            leftId = ProButton.STICKL_LEFT,
            rightId = ProButton.STICKL_RIGHT,
            source = StickSource.Left,
            knobRatio = 0.64f,
            clickLabelOffset = Offset(0f, 40f),
        ),
        StickSpec(
            center = Offset(418f, 127f),
            radius = 29.5f,
            clickId = ProButton.STICKR,
            clickLabel = "R3",
            upId = ProButton.STICKR_UP,
            downId = ProButton.STICKR_DOWN,
            leftId = ProButton.STICKR_LEFT,
            rightId = ProButton.STICKR_RIGHT,
            source = StickSource.Right,
            knobRatio = 0.64f,
            clickLabelOffset = Offset(0f, 40f),
        ),
    )

    // Wide, chunky symmetrical shell with full rounded grips and a high central arch
    val bodyPath = Path().apply {
        moveTo(300f, 67f)
        cubicTo(265f, 67f, 245f, 54f, 224f, 44f)
        cubicTo(206f, 35f, 186f, 28f, 168f, 32f)
        cubicTo(148f, 38f, 137f, 62f, 126f, 88f)
        cubicTo(110f, 125f, 95f, 175f, 95f, 230f)
        cubicTo(95f, 268f, 99f, 300f, 112f, 318f)
        cubicTo(122f, 332f, 141f, 334f, 154f, 323f)
        cubicTo(168f, 311f, 176f, 288f, 190f, 273f)
        cubicTo(202f, 260f, 224f, 252f, 252f, 251f)
        lineTo(348f, 251f)
        cubicTo(376f, 252f, 398f, 260f, 410f, 273f)
        cubicTo(424f, 288f, 432f, 311f, 446f, 323f)
        cubicTo(459f, 334f, 478f, 332f, 488f, 318f)
        cubicTo(501f, 300f, 505f, 268f, 505f, 230f)
        cubicTo(505f, 175f, 490f, 125f, 474f, 88f)
        cubicTo(463f, 62f, 452f, 38f, 432f, 32f)
        cubicTo(414f, 28f, 394f, 35f, 376f, 44f)
        cubicTo(355f, 54f, 335f, 67f, 300f, 67f)
        close()
    }

    return ControllerSpec(
        title = "Wii U Pro Controller",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            drawShell(bodyPath, colors, 32f, 334f)
            // Soft highlights tracing the outer grip curves
            val leftGrip = Path().apply {
                moveTo(138f, 88f)
                cubicTo(116f, 120f, 106f, 165f, 112f, 205f)
            }
            drawPath(
                leftGrip,
                colors.highlight.copy(alpha = 0.11f),
                style = Stroke(4.5f, cap = StrokeCap.Round),
            )
            val rightGrip = Path().apply {
                moveTo(462f, 88f)
                cubicTo(484f, 120f, 494f, 165f, 488f, 205f)
            }
            drawPath(
                rightGrip,
                colors.highlight.copy(alpha = 0.11f),
                style = Stroke(4.5f, cap = StrokeCap.Round),
            )
        },
    )
}

private fun buildClassicSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    // Shoulder controls peek along the top edge of the flat body
    controls += pill(
        ClassicButton.ZL, "ZL", 146f, 31f, 64f, 15f, 7.5f, 7.8f,
        ControlPresentation.Soft,
    )
    controls += pill(
        ClassicButton.L, "L", 132f, 46f, 88f, 16f, 8f, 8.2f,
        ControlPresentation.Soft,
    )
    controls += pill(
        ClassicButton.ZR, "ZR", 390f, 31f, 64f, 15f, 7.5f, 7.8f,
        ControlPresentation.Soft,
    )
    controls += pill(
        ClassicButton.R, "R", 380f, 46f, 88f, 16f, 8f, 8.2f,
        ControlPresentation.Soft,
    )
    addDpad(
        controls, 155f, 138f, 39.5f, 23f,
        ClassicButton.UP, ClassicButton.DOWN, ClassicButton.LEFT, ClassicButton.RIGHT,
    )
    controls += circle(ClassicButton.X, "X", 438f, 104f, 17f, 12.5f)
    controls += circle(ClassicButton.Y, "Y", 394f, 137f, 17f, 12.5f)
    controls += circle(ClassicButton.A, "A", 482f, 137f, 17f, 12.5f)
    controls += circle(ClassicButton.B, "B", 438f, 171f, 17f, 12.5f)
    controls += circle(ClassicButton.MINUS, "-", 264f, 137f, 9.8f, 11f)
    controls += circle(
        ClassicButton.HOME, "HOME", 300f, 137f, 11f, 6f,
        icon = ControlIcon.Home, iconSize = 10f,
    )
    controls += circle(ClassicButton.PLUS, "+", 336f, 137f, 9.8f, 11f)

    val sticks = listOf(
        StickSpec(
            center = Offset(230f, 215f),
            radius = 39f,
            clickId = null,
            clickLabel = null,
            upId = ClassicButton.STICKL_UP,
            downId = ClassicButton.STICKL_DOWN,
            leftId = ClassicButton.STICKL_LEFT,
            rightId = ClassicButton.STICKL_RIGHT,
            source = StickSource.Left,
            knobRatio = 0.68f,
            socketSides = 8,
        ),
        StickSpec(
            center = Offset(370f, 215f),
            radius = 39f,
            clickId = null,
            clickLabel = null,
            upId = ClassicButton.STICKR_UP,
            downId = ClassicButton.STICKR_DOWN,
            leftId = ClassicButton.STICKR_LEFT,
            rightId = ClassicButton.STICKR_RIGHT,
            source = StickSource.Right,
            knobRatio = 0.68f,
            socketSides = 8,
        ),
    )

    // Original Wii Classic Controller: low, flat, soap-bar shell without grips
    val bodyPath = Path().apply {
        moveTo(300f, 40f)
        cubicTo(312f, 40f, 324f, 43f, 334f, 50f)
        cubicTo(360f, 52f, 392f, 52f, 420f, 56f)
        cubicTo(448f, 58f, 472f, 65f, 488f, 79f)
        cubicTo(512f, 94f, 526f, 120f, 528f, 150f)
        cubicTo(532f, 190f, 520f, 232f, 488f, 266f)
        cubicTo(454f, 295f, 382f, 300f, 300f, 300f)
        cubicTo(218f, 300f, 146f, 295f, 112f, 266f)
        cubicTo(80f, 232f, 68f, 190f, 72f, 150f)
        cubicTo(74f, 120f, 88f, 94f, 112f, 79f)
        cubicTo(128f, 65f, 152f, 58f, 180f, 56f)
        cubicTo(208f, 52f, 240f, 52f, 266f, 50f)
        cubicTo(276f, 43f, 288f, 40f, 300f, 40f)
        close()
    }

    return ControllerSpec(
        title = "Wii Classic Controller",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            drawShell(bodyPath, colors, 40f, 300f)
            // Soft glossy sweep across the upper face
            val gloss = Path().apply {
                moveTo(154f, 76f)
                cubicTo(210f, 66f, 390f, 66f, 446f, 76f)
            }
            drawPath(
                gloss,
                colors.highlight.copy(alpha = 0.24f),
                style = Stroke(2.6f, cap = StrokeCap.Round),
            )
            // Subtle molded parting line above the lower edge
            val seam = Path().apply {
                moveTo(88f, 238f)
                cubicTo(150f, 258f, 235f, 264f, 300f, 264f)
                cubicTo(365f, 264f, 450f, 258f, 512f, 238f)
            }
            drawPath(
                seam,
                colors.recessBorder.copy(alpha = 0.26f),
                style = Stroke(1.3f, cap = StrokeCap.Round),
            )
        },
    )
}

private fun buildWiimoteSpec(): ControllerSpec {
    val controls = mutableListOf<PreviewControl>()
    addDpad(
        controls, 195f, 61.8f, 19.8f, 10.5f,
        WiimoteButton.UP, WiimoteButton.DOWN, WiimoteButton.LEFT, WiimoteButton.RIGHT,
    )
    controls += circle(WiimoteButton.A, "A", 195f, 109.8f, 14f, 12f)
    controls += circle(WiimoteButton.MINUS, "-", 173.9f, 162.6f, 7.8f, 9.5f)
    controls += circle(
        WiimoteButton.HOME, "HOME", 195f, 162.6f, 8.6f, 5.2f,
        icon = ControlIcon.Home, iconSize = 8.2f,
    )
    controls += circle(WiimoteButton.PLUS, "+", 216.8f, 162.6f, 7.8f, 9.5f)
    controls += pill(WiimoteButton.ONE, "1", 180f, 235.2f, 30f, 22f, 11f, 10f)
    controls += pill(WiimoteButton.TWO, "2", 180f, 264.2f, 30f, 22f, 11f, 10f)
    // B trigger is on the back; draw it as a small side trigger tab
    controls += pill(WiimoteButton.B, "B", 226f, 103f, 25f, 31f, 11f, 11f)
    // C / Z sit on the partially hidden face of the Nunchuk in profile
    controls += circle(WiimoteButton.NUNCHUCK_C, "C", 429.7f, 59.6f, 11f, 10f)
    controls += circle(WiimoteButton.NUNCHUCK_Z, "Z", 411.8f, 80.7f, 11f, 10f)

    val sticks = listOf(
        StickSpec(
            center = Offset(482.6f, 75.4f),
            radius = 16f,
            clickId = null,
            clickLabel = null,
            upId = WiimoteButton.NUNCHUCK_UP,
            downId = WiimoteButton.NUNCHUCK_DOWN,
            leftId = WiimoteButton.NUNCHUCK_LEFT,
            rightId = WiimoteButton.NUNCHUCK_RIGHT,
            source = StickSource.Left,
            knobRatio = 0.62f,
        ),
    )

    val wiimotePath = Path().apply {
        moveTo(157f, 32f)
        cubicTo(157f, 17f, 173f, 10f, 195f, 10f)
        cubicTo(217f, 10f, 233f, 17f, 233f, 32f)
        cubicTo(234.3f, 110f, 234.8f, 200f, 232f, 296f)
        cubicTo(231f, 316f, 216f, 330f, 195f, 330f)
        cubicTo(174f, 330f, 159f, 316f, 158f, 296f)
        cubicTo(155.2f, 200f, 155.7f, 110f, 157f, 32f)
        close()
    }
    val nunchukPath = Path().apply {
        moveTo(445f, 44f)
        cubicTo(470f, 40f, 492f, 52f, 498f, 76f)
        cubicTo(503f, 96f, 496f, 122f, 490f, 150f)
        cubicTo(482f, 190f, 478f, 224f, 466f, 252f)
        cubicTo(462f, 262f, 458f, 268f, 452f, 270f)
        cubicTo(446f, 272f, 441f, 266f, 437f, 256f)
        cubicTo(424f, 226f, 419f, 190f, 424f, 148f)
        cubicTo(427f, 122f, 434f, 104f, 432f, 92f)
        cubicTo(420f, 92f, 405f, 86f, 402f, 76f)
        cubicTo(400f, 67f, 412f, 62f, 424f, 60f)
        cubicTo(431f, 52f, 436f, 46f, 445f, 44f)
        close()
    }

    return ControllerSpec(
        title = "Wiimote",
        controls = controls,
        sticks = sticks,
        body = { colors ->
            // Nunchuk cable looping from the Wiimote bottom to the Nunchuk connector
            val cable = Path().apply {
                moveTo(451.5f, 286f)
                cubicTo(451.5f, 326f, 350f, 338f, 195f, 327f)
            }
            drawPath(
                cable,
                colors.shadow.copy(alpha = 0.25f),
                style = Stroke(4.2f, cap = StrokeCap.Round, join = StrokeJoin.Round),
            )
            drawPath(
                cable,
                colors.bodyOutline.copy(alpha = 0.92f),
                style = Stroke(2.7f, cap = StrokeCap.Round, join = StrokeJoin.Round),
            )
            drawPath(
                cable,
                colors.bodyHighlight.copy(alpha = 0.22f),
                style = Stroke(0.9f, cap = StrokeCap.Round, join = StrokeJoin.Round),
            )
            // Nunchuk connector collar
            drawRoundRect(
                brush = Brush.verticalGradient(
                    colors = listOf(colors.buttonTop, colors.buttonBottom),
                    startY = 262f,
                    endY = 288f,
                ),
                topLeft = Offset(442.5f, 262f),
                size = Size(18f, 24f),
                cornerRadius = CornerRadius(5f),
            )
            drawRoundRect(
                color = colors.bodyOutline,
                topLeft = Offset(442.5f, 262f),
                size = Size(18f, 24f),
                cornerRadius = CornerRadius(5f),
                style = Stroke(1.6f),
            )
            // Wii Remote body
            drawShell(wiimotePath, colors, 10f, 332f)
            // Speaker holes
            for (row in 0..2) {
                for (col in 0..3) {
                    drawCircle(
                        colors.recessBorder.copy(alpha = 0.62f),
                        1.15f,
                        Offset(183.5f + col * 7.6f, 193f + row * 7.6f),
                    )
                }
            }
            // Wrist strap slot
            drawRoundRect(
                color = colors.recess,
                topLeft = Offset(184f, 312f),
                size = Size(22f, 5.5f),
                cornerRadius = CornerRadius(2.8f),
            )
            drawRoundRect(
                color = colors.recessBorder.copy(alpha = 0.7f),
                topLeft = Offset(184f, 312f),
                size = Size(22f, 5.5f),
                cornerRadius = CornerRadius(2.8f),
                style = Stroke(1f),
            )
            // Nunchuk shell
            drawShell(nunchukPath, colors, 40f, 282f)
            // Stick socket on the Nunchuk
            drawCircle(colors.recess, 19f, Offset(482.6f, 75.4f))
            drawCircle(
                colors.recessBorder.copy(alpha = 0.75f),
                19f,
                Offset(482.6f, 75.4f),
                style = Stroke(1.4f),
            )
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

private fun DrawScope.drawShapeFill(shape: PreviewShape, color: Color, offsetY: Float = 0f) {
    withTransform({ translate(0f, offsetY) }) {
        when (shape) {
            is PreviewShape.Circle -> drawCircle(color, shape.r, Offset(shape.cx, shape.cy))
            is PreviewShape.RoundRect -> drawRoundRect(
                color = color,
                topLeft = Offset(shape.x, shape.y),
                size = Size(shape.w, shape.h),
                cornerRadius = CornerRadius(shape.radius),
            )
        }
    }
}

private fun DrawScope.drawShapeBorder(shape: PreviewShape, color: Color, width: Float, offsetY: Float = 0f) {
    withTransform({ translate(0f, offsetY) }) {
        when (shape) {
            is PreviewShape.Circle -> drawCircle(
                color = color,
                radius = shape.r,
                center = Offset(shape.cx, shape.cy),
                style = Stroke(width),
            )
            is PreviewShape.RoundRect -> drawRoundRect(
                color = color,
                topLeft = Offset(shape.x, shape.y),
                size = Size(shape.w, shape.h),
                cornerRadius = CornerRadius(shape.radius),
                style = Stroke(width),
            )
        }
    }
}

private fun DrawScope.drawShapeGradient(
    shape: PreviewShape,
    colors: List<Color>,
) {
    val center = shape.center()
    val half = shape.halfHeight()
    val brush = Brush.verticalGradient(
        colors = colors,
        startY = center.y - half,
        endY = center.y + half,
    )
    when (shape) {
        is PreviewShape.Circle -> drawCircle(
            brush = brush,
            radius = shape.r,
            center = center,
        )
        is PreviewShape.RoundRect -> drawRoundRect(
            brush = brush,
            topLeft = Offset(shape.x, shape.y),
            size = Size(shape.w, shape.h),
            cornerRadius = CornerRadius(shape.radius),
        )
    }
}

private fun DrawScope.drawHomeIcon(center: Offset, size: Float, color: Color) {
    val s = size / 2f
    val path = Path().apply {
        moveTo(center.x, center.y - s)
        lineTo(center.x + s, center.y - s * 0.05f)
        lineTo(center.x + s * 0.78f, center.y - s * 0.05f)
        lineTo(center.x + s * 0.78f, center.y + s * 0.85f)
        lineTo(center.x + s * 0.22f, center.y + s * 0.85f)
        lineTo(center.x + s * 0.22f, center.y + s * 0.25f)
        lineTo(center.x - s * 0.22f, center.y + s * 0.25f)
        lineTo(center.x - s * 0.22f, center.y + s * 0.85f)
        lineTo(center.x - s * 0.78f, center.y + s * 0.85f)
        lineTo(center.x - s * 0.78f, center.y - s * 0.05f)
        lineTo(center.x - s, center.y - s * 0.05f)
        close()
    }
    drawPath(path, color)
}

private fun DrawScope.drawTvIcon(center: Offset, size: Float, color: Color) {
    val w = size * 1.06f
    val h = size * 0.78f
    val stroke = size * 0.16f
    drawRoundRect(
        color = color,
        topLeft = Offset(center.x - w / 2f, center.y - h / 2f - size * 0.05f),
        size = Size(w, h),
        cornerRadius = CornerRadius(size * 0.16f),
        style = Stroke(stroke),
    )
    drawLine(
        color = color,
        start = Offset(center.x - size * 0.24f, center.y + h / 2f + size * 0.18f),
        end = Offset(center.x + size * 0.24f, center.y + h / 2f + size * 0.18f),
        strokeWidth = stroke,
        cap = StrokeCap.Round,
    )
}

private fun DrawScope.drawMicIcon(center: Offset, size: Float, color: Color) {
    val capsuleWidth = size * 0.36f
    val capsuleHeight = size * 0.58f
    drawRoundRect(
        color = color,
        topLeft = Offset(center.x - capsuleWidth / 2f, center.y - size * 0.58f),
        size = Size(capsuleWidth, capsuleHeight),
        cornerRadius = CornerRadius(capsuleWidth / 2f),
    )
    val stroke = size * 0.14f
    drawArc(
        color = color,
        startAngle = 0f,
        sweepAngle = 180f,
        useCenter = false,
        topLeft = Offset(center.x - size * 0.38f, center.y - size * 0.18f),
        size = Size(size * 0.76f, size * 0.72f),
        style = Stroke(stroke, cap = StrokeCap.Round),
    )
    drawLine(
        color = color,
        start = Offset(center.x, center.y + size * 0.36f),
        end = Offset(center.x, center.y + size * 0.62f),
        strokeWidth = stroke,
        cap = StrokeCap.Round,
    )
}

private fun DrawScope.drawControl(
    control: PreviewControl,
    active: Boolean,
    pending: Boolean,
    colors: PreviewColors,
) {
    val softIdle = control.presentation == ControlPresentation.Soft && !active && !pending
    val shape = control.shape
    // Round buttons grow slightly when active so they feel pressed
    val drawnShape = if (active && shape is PreviewShape.Circle) {
        shape.copy(r = shape.r * 1.05f)
    } else {
        shape
    }
    val center = drawnShape.center()

    // Drop shadow
    drawShapeFill(
        drawnShape,
        colors.shadow.copy(alpha = if (softIdle) 0.14f else 0.30f),
        offsetY = if (softIdle) 1.2f else 2f,
    )

    // Body fill
    val fillColors = when {
        pending -> listOf(colors.pending, colors.pending.copy(alpha = 0.82f))
        active -> listOf(colors.active, colors.active.copy(alpha = 0.82f))
        softIdle -> listOf(
            colors.buttonTop.copy(alpha = 0.55f),
            colors.buttonBottom.copy(alpha = 0.50f),
        )
        else -> listOf(colors.buttonTop, colors.buttonBottom)
    }
    drawShapeGradient(drawnShape, fillColors)

    // Top gloss for round buttons
    if (!softIdle && drawnShape is PreviewShape.Circle) {
        val r = drawnShape.r
        drawArc(
            color = colors.highlight.copy(alpha = if (active || pending) 0.25f else 0.38f),
            startAngle = 205f,
            sweepAngle = 130f,
            useCenter = false,
            topLeft = Offset(center.x - r * 0.72f, center.y - r * 0.72f),
            size = Size(r * 1.44f, r * 1.44f),
            style = Stroke(1.0f, cap = StrokeCap.Round),
        )
    }

    // Border and glow
    val borderColor = when {
        pending -> colors.pendingBorder
        active -> colors.active
        softIdle -> colors.buttonBorder.copy(alpha = 0.58f)
        else -> colors.buttonBorder
    }
    val borderWidth = when {
        pending -> 2.8f
        active -> 2.2f
        softIdle -> 1.2f
        else -> 1.5f
    }
    if (pending || active) {
        drawShapeBorder(
            drawnShape,
            (if (pending) colors.pendingBorder else colors.active).copy(alpha = if (pending) 0.26f else 0.22f),
            width = if (drawnShape is PreviewShape.Circle) 5.5f else 4.5f,
        )
    }
    drawShapeBorder(drawnShape, borderColor, borderWidth)

    // Label / icon
    val textColor = when {
        pending -> colors.pendingText
        active -> colors.activeText
        softIdle -> colors.buttonText.copy(alpha = 0.86f)
        else -> colors.buttonText
    }
    when (control.icon) {
        ControlIcon.None -> if (control.label.isNotEmpty()) {
            drawLabel(control.label, center, control.textSize, textColor)
        }
        ControlIcon.Home -> drawHomeIcon(center, control.iconSize, textColor)
        ControlIcon.Tv -> drawTvIcon(center, control.iconSize, textColor)
        ControlIcon.Mic -> drawMicIcon(center, control.iconSize, textColor)
    }
}

private fun regularPolygonPath(center: Offset, radius: Float, sides: Int): Path {
    val phase = -Math.PI / 2.0 + Math.PI / sides
    return Path().apply {
        for (index in 0 until sides) {
            val angle = phase + index * 2.0 * Math.PI / sides
            val x = center.x + radius * cos(angle).toFloat()
            val y = center.y + radius * sin(angle).toFloat()
            if (index == 0) moveTo(x, y) else lineTo(x, y)
        }
        close()
    }
}

private fun DrawScope.drawStick(
    stick: StickSpec,
    vector: StickVector,
    activeDirIds: Set<Int>,
    clickActive: Boolean,
    clickPending: Boolean,
    colors: PreviewColors,
) {
    val r = stick.radius
    val moving = vector.magnitude > 0.08f || activeDirIds.isNotEmpty()

    // Synthesize a deflection from digital direction bindings when the stick itself isn't deflected
    var vx = vector.x
    var vy = vector.y
    if (hypot(vx.toDouble(), vy.toDouble()) < 0.08 && activeDirIds.isNotEmpty()) {
        var dx = 0f
        var dy = 0f
        if (stick.rightId in activeDirIds) dx += 1f
        if (stick.leftId in activeDirIds) dx -= 1f
        if (stick.downId in activeDirIds) dy += 1f
        if (stick.upId in activeDirIds) dy -= 1f
        vx = dx * 0.7f
        vy = dy * 0.7f
    }
    vx = vx.coerceIn(-1f, 1f)
    vy = vy.coerceIn(-1f, 1f)

    // Well (round on most pads, octagonal on the original Classic Controller)
    val socketPath = if (stick.socketSides >= 3) {
        regularPolygonPath(stick.center, r, stick.socketSides)
    } else {
        null
    }
    if (socketPath != null) {
        withTransform({ translate(0f, 2f) }) {
            drawPath(socketPath, colors.shadow.copy(alpha = 0.30f))
        }
        drawPath(
            path = socketPath,
            brush = Brush.verticalGradient(
                colors = listOf(colors.stickWellTop, colors.stickWellBottom),
                startY = stick.center.y - r,
                endY = stick.center.y + r,
            ),
        )
        drawPath(
            path = regularPolygonPath(stick.center, r * 0.84f, stick.socketSides),
            color = colors.stickBorder.copy(alpha = 0.30f),
            style = Stroke(1f, join = StrokeJoin.Round),
        )
    } else {
        drawCircle(colors.shadow.copy(alpha = 0.30f), r + 1.2f, stick.center + Offset(0f, 2f))
        drawCircle(
            brush = Brush.verticalGradient(
                colors = listOf(colors.stickWellTop, colors.stickWellBottom),
                startY = stick.center.y - r,
                endY = stick.center.y + r,
            ),
            radius = r,
            center = stick.center,
        )
        drawCircle(
            colors.stickBorder.copy(alpha = 0.30f),
            r * 0.84f,
            stick.center,
            style = Stroke(1f),
        )
    }
    val ringColor = when {
        clickPending -> colors.pendingBorder
        clickActive || moving -> colors.active
        else -> colors.stickBorder
    }
    if (clickPending || clickActive || moving) {
        if (socketPath != null) {
            drawPath(
                path = regularPolygonPath(stick.center, r + 2.6f, stick.socketSides),
                color = ringColor.copy(alpha = 0.22f),
                style = Stroke(3.6f, join = StrokeJoin.Round),
            )
        } else {
            drawCircle(
                ringColor.copy(alpha = 0.22f),
                r + 2.6f,
                stick.center,
                style = Stroke(3.6f),
            )
        }
    }
    val socketStroke = Stroke(
        width = when {
            clickPending -> 2.8f
            clickActive || moving -> 2.4f
            else -> 1.8f
        },
        join = StrokeJoin.Round,
    )
    if (socketPath != null) {
        drawPath(socketPath, ringColor, style = socketStroke)
    } else {
        drawCircle(ringColor, r, stick.center, style = socketStroke)
    }

    // Direction ticks when a stick direction binding is active
    if (activeDirIds.isNotEmpty()) {
        val tickRadius = r + 5.5f
        if (stick.upId in activeDirIds) drawCircle(colors.active, 3f, Offset(stick.center.x, stick.center.y - tickRadius))
        if (stick.downId in activeDirIds) drawCircle(colors.active, 3f, Offset(stick.center.x, stick.center.y + tickRadius))
        if (stick.leftId in activeDirIds) drawCircle(colors.active, 3f, Offset(stick.center.x - tickRadius, stick.center.y))
        if (stick.rightId in activeDirIds) drawCircle(colors.active, 3f, Offset(stick.center.x + tickRadius, stick.center.y))
    }

    // Moving knob
    val travel = r * 0.42f
    val knobCenter = Offset(
        stick.center.x + vx * travel,
        stick.center.y + vy * travel,
    )
    val knobR = r * stick.knobRatio
    if (moving) {
        drawLine(
            color = colors.active.copy(alpha = 0.65f),
            start = stick.center,
            end = knobCenter,
            strokeWidth = 1.8f,
            cap = StrokeCap.Round,
        )
    }
    drawCircle(colors.shadow.copy(alpha = 0.34f), knobR, knobCenter + Offset(0f, 2f))
    drawCircle(
        brush = Brush.verticalGradient(
            colors = listOf(colors.stickKnobTop, colors.stickKnobBottom),
            startY = knobCenter.y - knobR,
            endY = knobCenter.y + knobR,
        ),
        radius = knobR,
        center = knobCenter,
    )
    drawCircle(colors.stickKnobDish, knobR * 0.62f, knobCenter)
    drawCircle(
        colors.stickBorder.copy(alpha = 0.45f),
        knobR * 0.62f,
        knobCenter,
        style = Stroke(0.9f),
    )
    drawArc(
        color = colors.highlight.copy(alpha = 0.34f),
        startAngle = 205f,
        sweepAngle = 125f,
        useCenter = false,
        topLeft = Offset(knobCenter.x - knobR * 0.78f, knobCenter.y - knobR * 0.78f),
        size = Size(knobR * 1.56f, knobR * 1.56f),
        style = Stroke(knobR * 0.10f, cap = StrokeCap.Round),
    )
    val knobBorder = when {
        clickPending -> colors.pendingBorder
        moving || clickActive -> colors.active
        else -> colors.stickBorder
    }
    drawCircle(
        knobBorder,
        knobR,
        knobCenter,
        style = Stroke(if (moving || clickPending || clickActive) 2.2f else 1.5f),
    )
    if (stick.clickLabel != null) {
        drawLabel(
            text = stick.clickLabel,
            center = stick.center + stick.clickLabelOffset,
            textSize = 8f,
            color = if (clickActive || clickPending) {
                if (clickPending) colors.pendingBorder else colors.active
            } else {
                colors.buttonText.copy(alpha = 0.78f)
            },
        )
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
    val darkTheme = colorScheme.surface.luminance() < 0.5f
    val colors = if (darkTheme) {
        PreviewColors(
            bodyTop = Color(0xFF3B4F69),
            bodyMid = Color(0xFF27384E),
            bodyBottom = Color(0xFF182334),
            bodyOutline = Color(0xFF7A94B1),
            bodyHighlight = Color(0xFFC6DDF5),
            recess = Color(0xFF111B29),
            recessBorder = Color(0xFF4A637E),
            screenTop = Color(0xFF070C14),
            screenMid = Color(0xFF102036),
            screenBottom = Color(0xFF182E49),
            screenBorder = Color(0xFF6C89A8),
            buttonTop = Color(0xFF40556F),
            buttonBottom = Color(0xFF26364B),
            buttonBorder = Color(0xFF7D98B4),
            buttonText = Color(0xFFE8F1FA),
            highlight = Color(0xFFDCEBFA),
            shadow = Color(0xFF02060B),
            stickWellTop = Color(0xFF0A111B),
            stickWellBottom = Color(0xFF1E2D42),
            stickKnobTop = Color(0xFF425873),
            stickKnobBottom = Color(0xFF23334A),
            stickKnobDish = Color(0xFF2B3D55),
            stickBorder = Color(0xFF7C97B3),
            active = colorScheme.primary,
            activeText = colorScheme.onPrimary,
            pending = colorScheme.tertiaryContainer,
            pendingBorder = colorScheme.tertiary,
            pendingText = colorScheme.onTertiaryContainer,
        )
    } else {
        PreviewColors(
            bodyTop = Color(0xFFFFFFFF),
            bodyMid = Color(0xFFEEF3FA),
            bodyBottom = Color(0xFFCCD8E8),
            bodyOutline = Color(0xFF8CA3BD),
            bodyHighlight = Color(0xFFFFFFFF),
            recess = Color(0xFFC5D3E4),
            recessBorder = Color(0xFF8FA5BF),
            screenTop = Color(0xFF0B131E),
            screenMid = Color(0xFF14263B),
            screenBottom = Color(0xFF1B334D),
            screenBorder = Color(0xFF7891AD),
            buttonTop = Color(0xFFFFFFFF),
            buttonBottom = Color(0xFFD7E2F0),
            buttonBorder = Color(0xFF849CB8),
            buttonText = Color(0xFF21344B),
            highlight = Color(0xFFFFFFFF),
            shadow = Color(0xFF1A2B3E),
            stickWellTop = Color(0xFFB3C4D8),
            stickWellBottom = Color(0xFFDCE6F2),
            stickKnobTop = Color(0xFFFFFFFF),
            stickKnobBottom = Color(0xFFCDD9E8),
            stickKnobDish = Color(0xFFE4ECF6),
            stickBorder = Color(0xFF8198B3),
            active = colorScheme.primary,
            activeText = colorScheme.onPrimary,
            pending = colorScheme.tertiaryContainer,
            pendingBorder = colorScheme.tertiary,
            pendingText = colorScheme.onTertiaryContainer,
        )
    }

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
                ) <= stick.radius + 3f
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
                drawStick(
                    stick = stick,
                    vector = vector,
                    activeDirIds = activeDirIds,
                    clickActive = clickActive,
                    clickPending = clickPending,
                    colors = colors,
                )
            }

            // Buttons
            spec.controls.forEach { control ->
                drawControl(
                    control = control,
                    active = control.id in activeIds,
                    pending = control.id == pendingControlId,
                    colors = colors,
                )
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