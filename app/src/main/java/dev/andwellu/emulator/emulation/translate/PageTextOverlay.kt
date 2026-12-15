package dev.andwellu.emulator.emulation.translate

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.PorterDuff
import android.graphics.Typeface
import android.util.Log
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.viewinterop.AndroidView
import java.io.File
import java.util.concurrent.atomic.AtomicReference

/**
 * 文字外挂渲染层：在模拟器画面之上，用系统字体把译文画到原文所在的位置。
 *
 * 为什么必须用 SurfaceView 而不是普通 View：模拟器的画面是独立 Surface，而且层级高于
 * 窗口里的普通 View（电影直出层同样要 `setZOrderMediaOverlay(true)` 才看得见）。
 * 所以这一层也用 Surface + media overlay，才能稳定压在游戏画面之上。
 *
 * 为什么需要外挂渲染：游戏的字形烘焙在 BC2 图集里，图集没有的汉字画不出来。
 * 换成 overlay 后字符集不再受限，代价是位置、字号、颜色要自己对齐。
 *
 * 配合的原文处理：把 MEM2 里那条 UTF-8 原文改写成空格，让游戏自己把日文擦掉，
 * 背景框、逐字动画仍由游戏绘制，我们只补字。
 *
 * 坐标用 2340x1080 的画面像素书写，绘制时按 Surface 实际尺寸等比缩放。
 */
class PageTextOverlayView(context: Context) : SurfaceView(context), SurfaceHolder.Callback {

    /**
     * `x` 是左边界；`x2` 是原文的右边界，给了就按这段宽度居中画。
     *
     * 中文比日文短（「ゲームモードの選択」9 个字符 vs「选择游戏模式」6 字），
     * 左对齐会让整行视觉上往左偏，所以默认按原文 bbox 居中。
     */
    private data class Line(
        val x: Float,
        val x2: Float?,
        val baseline: Float,
        val size: Float,
        val color: Int,
        val bold: Boolean,
        val text: String,
    )

    private val lines = AtomicReference<List<Line>>(emptyList())

    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.LEFT
    }
    private val boldFace = Typeface.create("sans-serif-medium", Typeface.NORMAL)
    private val normFace = Typeface.create("sans-serif", Typeface.NORMAL)

    init {
        // 透明底 + 不参与触摸：下面还有模拟器画面和触摸 overlay。
        holder.setFormat(PixelFormat.TRANSLUCENT)
        setZOrderMediaOverlay(true)
        holder.addCallback(this)
        isClickable = false
        isFocusable = false
    }

    fun setLines(items: List<Array<Any>>) {
        lines.set(items.map {
            Line(
                x = (it[0] as Number).toFloat(),
                x2 = (it[1] as Number).toFloat().takeIf { v -> v > (it[0] as Number).toFloat() },
                baseline = (it[2] as Number).toFloat(),
                size = (it[3] as Number).toFloat(),
                color = it[4] as Int,
                bold = it[5] as Boolean,
                text = it[6] as String,
            )
        })
        render()
    }

    override fun surfaceCreated(h: SurfaceHolder) = render()

    override fun surfaceChanged(h: SurfaceHolder, format: Int, width: Int, height: Int) = render()

    override fun surfaceDestroyed(h: SurfaceHolder) {}

    /** 文本是静态的，画一次就够；模拟器刷新不会冲掉这一层自己的 Surface。 */
    private fun render() {
        val list = lines.get()
        val canvas: Canvas = try {
            holder.lockHardwareCanvas()
        } catch (e: Exception) {
            Log.w("PageTextOverlay", "lock canvas failed", e)
            return
        }
        try {
            // 先彻底清成透明，否则上一帧的字会留在这里变成重影。
            canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR)
            if (list.isEmpty()) return
            val w = canvas.width.toFloat()
            val hgt = canvas.height.toFloat()
            if (w <= 0f || hgt <= 0f) return
            val sx = w / BASE_W
            val sy = hgt / BASE_H
            for (l in list) {
                // Surface 通常比 2340 略窄（实测 2250），按实际宽度等比缩放即可；
                // 字号只跟宽度走，否则宽高两个缩放系数会互相打架。
                val tf = l.size * sx
                paint.textSize = tf
                paint.typeface = if (l.bold) boldFace else normFace
                val right = l.x2
                val tx = if (right != null && right > l.x) {
                    val boxW = (right - l.x) * sx
                    val textW = paint.measureText(l.text)
                    l.x * sx + (boxW - textW) / 2f
                } else {
                    l.x * sx
                }
                val ty = l.baseline * sy

                // 游戏里的字带深色描边，自己画的字不加描边会显得又细又小，
                // 所以先画一遍描边再填色，视觉重量才对得上。
                paint.style = Paint.Style.STROKE
                paint.strokeWidth = tf * 0.09f
                paint.color = STROKE_COLOR
                canvas.drawText(l.text, tx, ty, paint)
                paint.style = Paint.Style.FILL
                paint.color = l.color
                canvas.drawText(l.text, tx, ty, paint)

                if (VERBOSE) {
                    val fm = paint.fontMetrics
                    Log.i(
                        "PageTextOverlay",
                        "line size=${tf} w=${paint.measureText(l.text)} tx=${tx} ty=${ty} " +
                            "asc=${fm.ascent} desc=${fm.descent} ${l.text.take(6)}",
                    )
                }
            }
            Log.i("PageTextOverlay", "rendered ${list.size} line(s) on ${canvas.width}x${canvas.height}")
        } finally {
            holder.unlockCanvasAndPost(canvas)
        }
    }

    companion object {
        const val BASE_W = 2340f
        const val BASE_H = 1080f

        /** 描边色：游戏本体的字是深棕近黑描边，跟着走才不会像"贴上去的"。 */
        private const val STROKE_COLOR = 0xD9100C08.toInt()
        private const val VERBOSE = true

        /**
         * `x, x2, baseline, size, #aarrggbb|#rrggbb, bold(0/1), 文本`
         *
         * `x2` 是原文的右边界，用来把中文居中到原位置上；写 0 则退回左对齐。
         * 默认值是 NEW GAME（模式选择）这一页，bbox 与 baseline 均由截图实测。若 files
         * 目录下存在 `overlay_page.txt` 则整页替换，方便不重新编译就调位置或换页面。
         */
        private val DEFAULT_PAGE = """
            372,795,143,60,#3A2A18,1,选择游戏模式
            721,1027,904,35,#E8E0C8,0,选择游戏数据，
            720,1132,941,35,#E8E0C8,0,从存档继续游戏。
            1522,1845,645,32,#34281E,0,看主屏幕那边呀～！
        """.trimIndent()

        fun loadPage(context: Context): List<Array<Any>> {
            val dir = context.getExternalFilesDir(null)
            // 放一个 `overlay_off` 文件就能整页关掉，方便对比"原生渲染"和"外挂渲染"两种效果。
            if (dir != null && File(dir, "overlay_off").exists()) {
                Log.i("PageTextOverlay", "disabled by overlay_off")
                return emptyList()
            }
            val external = runCatching {
                File(dir, "overlay_page.txt").takeIf { it.exists() }?.readText()
            }.getOrNull()
            val source = external?.takeIf { it.isNotBlank() } ?: DEFAULT_PAGE
            val out = ArrayList<Array<Any>>()
            for (raw in source.lines()) {
                val line = raw.trim()
                if (line.isEmpty() || line.startsWith("#")) continue
                val parts = line.split(',', limit = 7)
                if (parts.size < 7) continue
                val x = parts[0].trim().toFloatOrNull() ?: continue
                val x2 = parts[1].trim().toFloatOrNull() ?: 0f
                val baseline = parts[2].trim().toFloatOrNull() ?: continue
                val size = parts[3].trim().toFloatOrNull() ?: continue
                val color = runCatching { Color.parseColor(parts[4].trim()) }.getOrDefault(Color.WHITE)
                val bold = parts[5].trim() == "1"
                val text = parts[6].trim()
                if (text.isEmpty()) continue
                out.add(arrayOf<Any>(x, if (x2 > x) x2 else 0f, baseline, size, color, bold, text))
            }
            Log.i("PageTextOverlay", "loaded ${out.size} line(s) from ${if (external != null) "files" else "default"}")
            return out
        }
    }
}

@Composable
fun PageTextOverlay() {
    AndroidView(
        modifier = Modifier.fillMaxSize(),
        factory = { context ->
            PageTextOverlayView(context).apply {
                setLines(PageTextOverlayView.loadPage(context))
            }
        },
    )
}