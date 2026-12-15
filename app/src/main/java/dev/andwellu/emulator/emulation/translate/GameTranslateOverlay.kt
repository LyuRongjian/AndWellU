package dev.andwellu.emulator.emulation.translate

import android.graphics.Bitmap
import android.os.Handler
import android.os.Looper
import android.view.SurfaceView
import android.view.TextureView
import android.view.View
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInWindow
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.google.android.gms.tasks.Task
import com.google.mlkit.nl.translate.TranslateLanguage
import com.google.mlkit.nl.translate.Translation
import com.google.mlkit.nl.translate.TranslatorOptions
import com.google.mlkit.vision.common.InputImage
import com.google.mlkit.vision.text.TextRecognition
import com.google.mlkit.vision.text.japanese.JapaneseTextRecognizerOptions
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.nativeinterface.NativeTextProbe
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import java.io.File
import kotlin.math.roundToInt
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

/**
 * Holds the view the emulator renders the TV picture into, so the translation overlay can grab
 * a frame on demand. Readback only happens when the user asks for it.
 */
object EmulationFrameSource {
    private var tvView: java.lang.ref.WeakReference<View>? = null

    fun attach(view: View) {
        tvView = java.lang.ref.WeakReference(view)
    }

    /**
     * The emulator view's rectangle in window coordinates. The picture usually sits between
     * black bars, so overlay text can only be placed correctly when we know where it starts.
     */
    fun viewRectInWindow(): android.graphics.Rect? {
        val view = tvView?.get() ?: return null
        if (view.width <= 0 || view.height <= 0) return null

        val location = IntArray(2)
        view.getLocationInWindow(location)
        return android.graphics.Rect(location[0], location[1], location[0] + view.width, location[1] + view.height)
    }

    suspend fun capture(maxWidth: Int = 1280): Bitmap? {
        val view = tvView?.get() ?: return null

        return when (view) {
            is SurfaceView -> captureSurfaceView(view, maxWidth)
            is TextureView -> captureTextureView(view, maxWidth)
            else -> null
        }
    }

    private suspend fun captureSurfaceView(view: SurfaceView, maxWidth: Int): Bitmap? =
        suspendCancellableCoroutine { continuation ->
            val width = view.width
            val height = view.height

            if (width <= 0 || height <= 0) {
                continuation.resume(null)
                return@suspendCancellableCoroutine
            }

            val bitmap = Bitmap.createBitmap(
                scaledWidth(width, maxWidth), scaledHeight(width, height, maxWidth),
                Bitmap.Config.ARGB_8888,
            )

            PixelCopyCompat.request(
                view, bitmap,
                onResult = { success -> continuation.resume(if (success) bitmap else null) },
            )
        }

    private fun captureTextureView(view: TextureView, maxWidth: Int): Bitmap? {
        val width = view.width
        val height = view.height

        if (width <= 0 || height <= 0) {
            return null
        }

        val full = view.bitmap ?: return null
        val scaled = Bitmap.createScaledBitmap(
            full, scaledWidth(width, maxWidth), scaledHeight(width, height, maxWidth), true,
        )

        if (scaled != full) {
            full.recycle()
        }

        return scaled
    }

    private fun scaledWidth(width: Int, maxWidth: Int) =
        if (width > maxWidth) maxWidth else width

    private fun scaledHeight(width: Int, height: Int, maxWidth: Int) =
        if (width > maxWidth) (height.toLong() * maxWidth / width).toInt().coerceAtLeast(1) else height
}

private object PixelCopyCompat {
    fun request(view: SurfaceView, bitmap: Bitmap, onResult: (Boolean) -> Unit) {
        android.view.PixelCopy.request(
            view, bitmap,
            { result -> onResult(result == android.view.PixelCopy.SUCCESS) },
            Handler(Looper.getMainLooper()),
        )
    }
}

/** One recognised line of on-screen text, in bitmap pixel coordinates. */
private data class OcrLine(
    val text: String,
    val left: Float,
    val top: Float,
    val right: Float,
    val bottom: Float,
) {
    val hasJapanese: Boolean
        get() = text.any { it in '\u3040'..'\u30FF' || it in '\u4E00'..'\u9FFF' }
}

/** OCR (Japanese) followed by an offline Japanese to Chinese translation. */
private object GameTextTranslator {
    private val recognizer by lazy {
        TextRecognition.getClient(JapaneseTextRecognizerOptions.Builder().build())
    }

    private val translator by lazy {
        Translation.getClient(
            TranslatorOptions.Builder()
                .setSourceLanguage(TranslateLanguage.JAPANESE)
                .setTargetLanguage(TranslateLanguage.CHINESE)
                .build()
        )
    }

    suspend fun recognize(bitmap: Bitmap): String {
        val image = InputImage.fromBitmap(bitmap, 0)
        return recognizer.process(image).await().text
    }

    /** Same recognition, but keeps the bounding box of every line so text can be replaced in place. */
    suspend fun recognizeLines(bitmap: Bitmap): List<OcrLine> {
        val image = InputImage.fromBitmap(bitmap, 0)
        val result = recognizer.process(image).await()

        val lines = ArrayList<OcrLine>()
        for (block in result.textBlocks) {
            for (line in block.lines) {
                val box = line.boundingBox ?: continue
                val text = line.text.trim()
                if (text.isEmpty() || box.width() <= 0 || box.height() <= 0) continue
                lines.add(
                    OcrLine(
                        text = text,
                        left = box.left.toFloat(),
                        top = box.top.toFloat(),
                        right = box.right.toFloat(),
                        bottom = box.bottom.toFloat(),
                    ),
                )
            }
        }

        return lines
    }

    suspend fun translate(text: String): String {
        translator.downloadModelIfNeeded().await()
        return translator.translate(text).await()
    }

    private suspend fun <T> Task<T>.await(): T = suspendCancellableCoroutine { continuation ->
        addOnSuccessListener { result -> continuation.resume(result) }
        addOnFailureListener { error -> continuation.resumeWithException(error) }
    }
}

/** Lets the side menu drive the overlay, which owns the capture and translation pipeline. */
object GameTranslateController {
    var requestTranslate: (() -> Unit)? = null
    var requestScan: (() -> Unit)? = null
}

/** Strips printf placeholders and control bytes from a string read out of guest memory. */
private fun cleanGuestLine(raw: String): String {
    if (raw.isEmpty()) return ""

    val builder = StringBuilder(raw.length)
    var index = 0
    while (index < raw.length) {
        val ch = raw[index]
        if (ch == '%' && index + 1 < raw.length) {
            val spec = raw[index + 1]
            if (spec in "sdicufxXYZ%") {
                index += 2
                continue
            }
        }
        builder.append(if (ch < ' ' && ch != ' ') ' ' else ch)
        index++
    }

    val text = builder.toString().replace(Regex("\\s+"), " ").trim()
    // Anything without Japanese characters is not a line of dialogue.
    return if (text.any { it in '\u3040'..'\u30FF' || it in '\u4E00'..'\u9FFF' }) text else ""
}

/**
 * One translated line painted over the original text. Coordinates are normalised to the
 * captured picture, so the overlay can place them whatever size the view happens to be.
 */
private data class InPlaceBlock(
    val left: Float,
    val top: Float,
    val right: Float,
    val bottom: Float,
    val text: String,
)

private fun sharedCharacterCount(a: String, b: String): Int {
    val remaining = b.toMutableList()
    var shared = 0
    for (ch in a) {
        if (ch.isWhitespace()) continue
        val index = remaining.indexOf(ch)
        if (index >= 0) {
            remaining.removeAt(index)
            shared++
        }
    }
    return shared
}

private val brandLineRegex = Regex(
    "MONSTER\\s*HUNTER|CAPCOM|NINTENDO|Wii\\s*U|tri-?\\s*G|HD\\s*Ver|©|All rights reserved",
    RegexOption.IGNORE_CASE,
)

/**
 * Works out where the translated text belongs: the recognised lines that match the line the
 * game just read out of memory are blanked together and get one block of Chinese on top.
 */
/**
 * A Japanese atlas carries the JIS kanji set, so a Chinese translation that uses a simplified
 *-only form renders as the atlas's missing-glyph marker. Folding those onto the shared or
 * Japanese shinjitai form keeps the wording readable and the glyph present, which is the same
 * trick fan patches apply by hand. It is a character table, not a game table.
 */
private val simplifiedToSharedGlyph: Map<Char, Char> = mapOf(
    '检' to '検', '查' to '査', '术' to '術', '来' to '來', '泪' to '涙', '变' to '變',
    '让' to '讓', '过' to '過', '还' to '還', '进' to '進', '运' to '運', '远' to '遠',
    '边' to '邊', '临' to '臨', '举' to '舉', '义' to '義', '习' to '習', '对' to '對',
    '观' to '觀', '规' to '規', '视' to '視', '览' to '覽', '读' to '讀', '写' to '寫',
    '传' to '傳', '体' to '體', '余' to '餘', '亿' to '億', '价' to '價', '众' to '眾',
    '会' to '會', '伞' to '傘', '伟' to '偉', '伪' to '偽', '伤' to '傷', '优' to '優',
    '个' to '個', '们' to '們', '么' to '麼', '为' to '為', '产' to '產', '从' to '從',
    '亲' to '親', '员' to '員', '后' to '後', '吗' to '嗎', '启' to '啟', '图' to '圖',
    '处' to '處', '击' to '擊', '别' to '別', '剧' to '劇', '办' to '辦', '动' to '動',
    '务' to '務', '勋' to '勳', '单' to '單', '占' to '佔', '历' to '歷', '双' to '雙',
    '发' to '發', '号' to '號', '问' to '問', '闻' to '聞', '阵' to '陣', '险' to '険',
    '隐' to '隱', '难' to '難', '静' to '靜', '页' to '頁', '顶' to '頂', '顺' to '順',
    '须' to '須', '预' to '預', '频' to '頻', '题' to '題', '颜' to '顏', '风' to '風',
    '飞' to '飛', '饭' to '飯', '馆' to '館', '马' to '馬', '驶' to '駛', '验' to '驗',
    '鲜' to '鮮', '黄' to '黃', '齐' to '齊', '齿' to '齒', '声' to '聲', '壳' to '殼',
    '复' to '復', '梦' to '夢', '夺' to '奪', '奖' to '獎', '实' to '實', '审' to '審',
    '导' to '導', '尽' to '盡', '监' to '監', '盘' to '盤', '确' to '確',
    '祸' to '禍', '离' to '離', '种' to '種', '积' to '積',
    '称' to '稱', '窗' to '窓', '竖' to '豎',
    '类' to '類', '纪' to '紀', '纯' to '純', '纳' to '納',
    '纸' to '紙', '级' to '級', '纷' to '紛', '线' to '線',
    '觉' to '覺', '誉' to '譽', '评' to '評', '识' to '識', '论' to '論', '证' to '證',
    '试' to '試', '话' to '話', '询' to '詢', '该' to '該', '详' to '詳', '语' to '語',
    '误' to '誤', '课' to '課', '调' to '調', '谈' to '談', '请' to '請', '谢' to '謝',
    '诸' to '諸', '诺' to '諾', '谋' to '謀', '谓' to '謂', '谕' to '諭', '谚' to '諺',
    '谎' to '謊', '谜' to '謎', '赚' to '賺', '赞' to '贊', '炼' to '錬',
    '轻' to '軽', '载' to '載', '较' to '較', '辄' to '輒', '辉' to '輝',
    '辑' to '輯', '输' to '輸', '辐' to '輻', '转' to '轉', '轮' to '輪', '软' to '軟',
    '制' to '製', '“' to '「', '”' to '」', '‘' to '『', '’' to '』',
)

/**
 * The atlas gate. A Japanese game font ships the JIS X 0208 repertoire, and Shift_JIS is its
 * code page, so "encodable in Shift_JIS" is the practical test for "this glyph can exist in the
 * atlas". Measured against a dump of resident message tables, every character the Japanese
 * original uses passes that test, so it is a safe yardstick without probing the atlas itself.
 */
private val atlasCharsetEncoder: java.nio.charset.CharsetEncoder? by lazy {
    runCatching { java.nio.charset.Charset.forName("SHIFT_JIS").newEncoder() }.getOrNull()
}

private fun atlasEncodable(text: String): Boolean {
    val encoder = atlasCharsetEncoder ?: return true
    for (ch in text) {
        if (ch.isWhitespace()) continue
        if (!encoder.canEncode(ch)) return false
    }
    return true
}

/** The characters in this line the atlas cannot draw, for the review list. */
private fun missingGlyphs(text: String): String {
    val encoder = atlasCharsetEncoder ?: return ""
    return text.toSet().filter { !it.isWhitespace() && !encoder.canEncode(it) }.joinToString("")
}

/**
 * Translation policy, read from three files in the game data directory so wording can be corrected
 * on the phone without a rebuild. All three win over the machine translator, in this order:
 *
 *  manual.txt    whole line  -> final wording            (verbatim, used for the lines that need
 *                                                          judgement: names, wordplay, speech tics)
 *  glossary.txt  Japanese term -> fixed Chinese term     (injected around the translator so a
 *                                                          monster is never romanised again)
 *  rewrite.txt   Chinese -> Chinese                     (last resort glyph rescue for words whose
 *                                                          characters the atlas cannot hold)
 *
 * Each line is  source<TAB>target . A '#' line is a comment.
 */
private class TranslationPolicy {
    var manual: Map<String, String> = emptyMap()
        private set
    var glossary: List<Pair<String, String>> = emptyList()
        private set
    var rewrite: List<Pair<String, String>> = emptyList()
        private set
    var loadedFrom = ""

    private fun read(dir: File, name: String): List<Pair<String, String>> = runCatching {
        val file = File(dir, name)
        if (!file.exists()) return emptyList()
        file.readLines().mapNotNull { line ->
            if (line.startsWith("#")) return@mapNotNull null
            val bar = line.indexOf('\t')
            if (bar <= 0) return@mapNotNull null
            line.substring(0, bar).trim() to line.substring(bar + 1).trim()
        }
    }.getOrDefault(emptyList())

    fun refresh(dir: File) {
        manual = read(dir, "manual.txt").toMap()
        glossary = read(dir, "glossary.txt").sortedByDescending { it.first.length }
        rewrite = read(dir, "rewrite.txt").sortedByDescending { it.first.length }
        loadedFrom = "manual=${manual.size} glossary=${glossary.size} rewrite=${rewrite.size}"
    }

    /**
     * 这个游戏字图集"确定画得出来"的字符证据，上报给 EzLang 当闸门。
     *
     * 判据是实证而不是字典：表里的原文都在屏幕上显示过，必然有字模。真机踩过代理判据的坑——
     * 全角破折号有 JIS 码位、编码得过，图集里却没有字模，端上一律判不成；反过来 Shift_JIS
     * 编不出的字也未必画不出。所以只认游戏自己证明过的东西。
     *
     * 这是下界：中文译文不在证据里，服务应当把缺证据的字标成待复核，而不是直接判不可注入。
     */
    fun glyphEvidence(): String {
        val now = System.currentTimeMillis()
        if (evidenceCache.isNotEmpty() && now - evidenceStamp < EVIDENCE_TTL_MS) return evidenceCache
        val seen = LinkedHashSet<Char>()
        for (key in manual.keys) for (c in key) seen.add(c)
        for ((key, _) in glossary) for (c in key) seen.add(c)
        if (seen.isEmpty()) return evidenceCache
        evidenceCache = seen.filterNot { it.isWhitespace() }.joinToString("")
        evidenceStamp = now
        return evidenceCache
    }

    private companion object {
        /** 表可能随时被热更（外部文件），缓存一分钟，避免每帧重算上万字符。 */
        const val EVIDENCE_TTL_MS = 60_000L
    }

    @Volatile private var evidenceCache = ""
    @Volatile private var evidenceStamp = 0L

    /**
     * ML Kit cannot be prompted, so a fixed term is worked around rather than instructed: the line
     * is cut at every glossary hit, only the pieces between hits go through the translator, and the
     * approved Chinese term is pasted back in. Splitting loses a little context, which is the price
     * of never seeing "rioleus" on screen again.
     */
    suspend fun translate(source: String): String? {
        val key = source.trim()
        manual[key]?.let { return it }
        // 本地整句定稿仍然最优先（它是人工判过的），其次问服务：那边有 PC 翻好的成品和校对结果，
        // 比现场 ML Kit 可信。服务没装/没连上/没这条，lookup 返回 null，一路退回原有行为。
        EzLangBridge.lookup(key)?.let { return it }
        if (key.isNotEmpty()) EzLangBridge.miss(key)
        return translateLocal(source)
    }

    /** In-app path: glossary-cut + ML Kit, unchanged from before EzLang existed. */
    private suspend fun translateLocal(source: String): String? {
        if (glossary.isEmpty()) return translateCached(source)

        val pieces = ArrayList<Pair<String, Boolean>>()
        var rest = source
        var guard = 0
        while (guard++ < 24) {
            var at = -1
            var hit: Pair<String, String>? = null
            for (entry in glossary) {
                val found = rest.indexOf(entry.first)
                if (found >= 0 && (at < 0 || found < at)) {
                    at = found
                    hit = entry
                }
            }
            val matched = hit ?: break
            if (at > 0) pieces += rest.substring(0, at) to false
            pieces += matched.second to true
            rest = rest.substring(at + matched.first.length)
        }
        if (pieces.isEmpty()) return translateCached(source)
        if (rest.isNotEmpty()) pieces += rest to false

        val sb = StringBuilder()
        for ((piece, fixed) in pieces) {
            if (fixed) {
                sb.append(piece)
                continue
            }
            val trimmed = piece.trim()
            val needsTranslation = trimmed.any {
                it in '\u3040'..'\u30FF' || it.code in 0x4E00..0x9FFF
            }
            if (!needsTranslation) {
                sb.append(piece)
                continue
            }
            sb.append(translateCached(trimmed) ?: piece)
        }
        return sb.toString()
    }

    /** Fold, then apply the rescue rewrites, so a line has every chance of being drawable. */
    fun finalise(text: String): String {
        var out = foldToAtlas(text)
        for ((from, to) in rewrite) {
            if (out.contains(from)) out = out.replace(from, to)
        }
        return foldToAtlas(out)
    }
}

private val policy = TranslationPolicy()

/**
 * 跨文件取字形证据：policy 是本文件私有的，桥只能走这个口子。
 *
 * 这里必须**自己按需读表**：`policy.refresh()` 原先只在调试探针那条路径上调用，正常启动一次都不读，
 * 于是桥拿到的证据恒为空串——真机第一轮"字形集从未上报"就是断在这。
 */
internal fun atlasGlyphEvidence(dir: java.io.File?): String {
    if (dir == null) return ""
    if (policy.manual.isEmpty()) policy.refresh(dir)
    return policy.glyphEvidence()
}

/**
 * Fold table, loaded from assets so it can grow without a rebuild of the source. Every entry in
 * the shipped file has already been checked against Shift_JIS; the inline table above is only the
 * fallback for the case where the asset cannot be read.
 */
private object AtlasFold {
    @Volatile
    private var map: Map<Char, Char> = emptyMap()

    @Volatile
    private var loaded = false

    fun load(assets: android.content.res.AssetManager) {
        if (loaded) return
        loaded = true
        runCatching {
            val parsed = HashMap<Char, Char>()
            assets.open("translate/fold_jp.txt").bufferedReader().use { reader ->
                reader.forEachLine { line ->
                    val parts = line.split('\t')
                    if (parts.size == 2 && parts[0].length == 1 && parts[1].length == 1) {
                        parsed[parts[0][0]] = parts[1][0]
                    }
                }
            }
            if (parsed.isNotEmpty()) map = parsed
        }
    }

    fun apply(text: String): String {
        val table = map.ifEmpty { simplifiedToSharedGlyph }
        val sb = StringBuilder(text.length)
        for (ch in text) sb.append(table[ch] ?: ch)
        return sb.toString()
    }
}

private fun foldToAtlas(text: String): String = AtlasFold.apply(text)

private val translationCache = HashMap<String, String>()
private suspend fun translateCached(text: String): String? {
    val key = text.trim()
    if (key.isEmpty()) return null
    translationCache[key]?.let { return it }
    val result = runCatching { GameTextTranslator.translate(key) }.getOrNull()
    if (!result.isNullOrBlank()) translationCache[key] = result
    return result
}

/**
 * Cheap perceptual signature of a captured frame, used to tell whether the picture changed
 * enough to be worth another recognition pass.
 */
private fun frameSignature(bitmap: Bitmap): Int {
    val width = bitmap.width
    val height = bitmap.height
    if (width <= 0 || height <= 0) return 0
    val stepX = (width / 32).coerceAtLeast(1)
    val stepY = (height / 18).coerceAtLeast(1)
    val row = IntArray(width)
    var hash = 17
    var y = 0
    while (y < height) {
        bitmap.getPixels(row, 0, width, 0, y, width, 1)
        var x = 0
        while (x < width) {
            hash = hash * 31 + (row[x] and 0x00F0F0F0)
            x += stepX
        }
        y += stepY
    }
    return hash
}

/**
 * One block per recognised line: the OCR pass supplies the box, the wording comes from the
 * translator. Japanese and Latin lines are both covered, so the screen reads as Chinese.
 */
private suspend fun buildOverlayBlocks(
    bitmap: Bitmap,
    sourceLine: String,
    knownTranslation: String?,
): List<InPlaceBlock> {
    val lines = GameTextTranslator.recognizeLines(bitmap)
    if (lines.isEmpty()) return emptyList()

    val width = bitmap.width.toFloat()
    val height = bitmap.height.toFloat()
    val blocks = ArrayList<InPlaceBlock>()

    for (line in lines) {
        val raw = line.text.trim()
        if (raw.length < 2) continue
        if (!line.hasJapanese) {
            if (raw.count { it.isLetter() } < 3) continue
            if (brandLineRegex.containsMatchIn(raw)) continue
        }

        val translation = translateCached(raw) ?: continue
        if (translation.equals(raw, ignoreCase = true)) continue
        if (!line.hasJapanese && translation.none { it in '\u4E00'..'\u9FFF' }) continue

        blocks.add(
            InPlaceBlock(
                left = line.left / width,
                top = line.top / height,
                right = line.right / width,
                bottom = line.bottom / height,
                text = translation,
            ),
        )
    }

    return blocks
}

private sealed interface TranslateUiState {
    data object Idle : TranslateUiState
    data class Busy(val message: String) : TranslateUiState
    data class Result(val source: String, val translation: String) : TranslateUiState
    data class Failure(val message: String) : TranslateUiState
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
fun GameTranslateOverlay(modifier: Modifier = Modifier) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    var state by remember { mutableStateOf<TranslateUiState>(TranslateUiState.Idle) }
    var requestId by remember { mutableStateOf(0) }
    var blocks by remember { mutableStateOf<List<InPlaceBlock>>(emptyList()) }
    var pictureRect by remember { mutableStateOf<android.graphics.Rect?>(null) }
    var overlayOrigin by remember { mutableStateOf(androidx.compose.ui.unit.IntOffset.Zero) }
    var blocksJob by remember { mutableStateOf<Job?>(null) }

    /**
     * Paints the translation on top of the original text instead of a separate subtitle bar:
     * the OCR pass only supplies positions, the wording still comes from guest memory.
     */
    fun showInPlace(sourceLine: String, translation: String?, keep: Boolean = false) {
        blocksJob?.cancel()
        blocksJob = scope.launch {
            val bitmap = withContext(Dispatchers.IO) { EmulationFrameSource.capture() } ?: return@launch
            val rect = EmulationFrameSource.viewRectInWindow()

            val built = try {
                withContext(Dispatchers.Default) { buildOverlayBlocks(bitmap, sourceLine, translation) }
            } catch (e: Exception) {
                emptyList()
            } finally {
                bitmap.recycle()
            }

            if (built.isEmpty()) return@launch

            pictureRect = rect
            blocks = built

            if (!keep) {
                delay(6000)
                blocks = emptyList()
            }
        }
    }

    var liveJob by remember { mutableStateOf<Job?>(null) }

    /**
     * Live in place mode: re-recognises the screen whenever the picture actually changes and
     * leaves the last result on screen while the scene is static.
     */
    fun startLiveInPlace() {
        liveJob?.cancel()
        liveJob = scope.launch {
            var lastSignature = 0
            while (true) {
                val bitmap = withContext(Dispatchers.IO) {
                    runCatching { EmulationFrameSource.capture() }.getOrNull()
                }
                if (bitmap == null) {
                    delay(800)
                    continue
                }

                val signature = runCatching { frameSignature(bitmap) }.getOrDefault(0)
                if (signature == lastSignature) {
                    bitmap.recycle()
                    delay(600)
                    continue
                }
                lastSignature = signature

                val rect = EmulationFrameSource.viewRectInWindow()
                val built = try {
                    withContext(Dispatchers.Default) { buildOverlayBlocks(bitmap, "", null) }
                } catch (e: Exception) {
                    emptyList()
                } finally {
                    bitmap.recycle()
                }

                if (built.isNotEmpty()) {
                    pictureRect = rect
                    blocks = built
                }
                delay(700)
            }
        }
    }

    fun translateCurrentScreen() {
        android.util.Log.d("AndWellUTr", "tap translate")
        val id = requestId + 1
        requestId = id

        scope.launch {
            state = TranslateUiState.Busy(tr("Capturing…"))

            val bitmap = withContext(Dispatchers.IO) { EmulationFrameSource.capture() }
            if (bitmap == null) {
                state = TranslateUiState.Failure(tr("Could not capture the screen"))
                return@launch
            }

            val sourceText = try {
                state = TranslateUiState.Busy(tr("Recognizing text…"))
                GameTextTranslator.recognize(bitmap).trim()
            } catch (e: Exception) {
                state = TranslateUiState.Failure(tr("Text recognition failed"))
                return@launch
            } finally {
                bitmap.recycle()
            }

            if (sourceText.isEmpty()) {
                state = TranslateUiState.Failure(tr("No text on screen"))
                return@launch
            }

            val translation = try {
                state = TranslateUiState.Busy(tr("Translating…"))
                GameTextTranslator.translate(sourceText.replace('\n', ' '))
            } catch (e: Exception) {
                state = TranslateUiState.Failure(tr("Translation failed"))
                return@launch
            }

            state = TranslateUiState.Result(sourceText, translation)
            showInPlace(sourceText, translation)

            delay(9000)
            if (requestId == id) {
                state = TranslateUiState.Idle
            }
        }
    }

    var autoJob by remember { mutableStateOf<Job?>(null) }

    // Live pipeline: the native probe reports the line the game just fetched from its own
    // message table, so no screen capture or OCR is involved while this is running.
    fun startMemoryTranslation() {
        autoJob?.cancel()
        autoJob = scope.launch {
            state = TranslateUiState.Busy(tr("Watching game memory…"))

            val armed = withContext(Dispatchers.IO) {
                runCatching { NativeTextProbe.armAllTableWatch(8) }.getOrNull()
            }
            if (armed == null) {
                state = TranslateUiState.Failure(tr("Could not arm the memory watch"))
                return@launch
            }

            var last = ""
            while (true) {
                val latest = withContext(Dispatchers.IO) {
                    runCatching { NativeTextProbe.latestWatchText() }.getOrDefault("")
                }
                val line = cleanGuestLine(latest)

                if (line.isNotEmpty() && line != last) {
                    last = line
                    val translation = runCatching { GameTextTranslator.translate(line) }.getOrNull()
                    state = if (translation != null) {
                        TranslateUiState.Result(line, translation)
                    } else {
                        TranslateUiState.Failure(tr("Translation failed"))
                    }
                    if (translation != null) {
                        showInPlace(line, translation)
                    }
                }

                delay(250)
            }
        }
    }

    fun scanGuestMemory() {
        android.util.Log.d("AndWellUTr", "long press scan")

        // "auto" / "autostop" start and stop the live memory driven pipeline instead of
        // running a one shot probe.
        val probe = context.getExternalFilesDir(null)?.let { File(it, "needle.txt") }
        val probeText = if (probe != null && probe.exists()) probe.readText().trim() else ""
        if (probeText.startsWith("autostop")) {
            autoJob?.cancel()
            autoJob = null
            state = TranslateUiState.Failure("auto stopped")
            return
        }
        if (probeText.startsWith("auto")) {
            startMemoryTranslation()
            return
        }

        scope.launch {
            state = TranslateUiState.Busy(tr("Scanning memory…"))

            val result = withContext(Dispatchers.IO) {
                runCatching {
                    val dir = context.getExternalFilesDir(null)
                    // A needle file lets a debug shell ask "where does this string live in
                    // guest memory?" without rebuilding the APK.
                    val needleFile = File(dir, "needle.txt")
                    val needle = if (needleFile.exists()) needleFile.readText().trim() else ""
                    AtlasFold.load(context.assets)
                    dir?.let { policy.refresh(it) }

                    when {
                        needle.startsWith("corpus") -> {
                            // Dump every resident message line plus its translation. The glyph
                            // question answers itself from this file: any character the Japanese
                            // original uses is by definition in the atlas, so characters that show
                            // up only in the Chinese half are the ones that might be missing.
                            val maxLines = needle.removePrefix("corpus").removePrefix(":").trim()
                                .toIntOrNull() ?: 4000
                            NativeTextProbe.discoverTextTables(0)

                            val lines = ArrayList<Pair<String, String>>()
                            val seen = HashSet<String>()
                            var table = 0
                            while (lines.size < maxLines && table < 4096) {
                                val listing = NativeTextProbe.tableEntryTexts(table, 100000)
                                if (listing.startsWith("no such") || listing.startsWith("memory")) break
                                for (row in listing.lineSequence()) {
                                    val bar = row.indexOf('|')
                                    if (bar <= 0) continue
                                    val source = cleanGuestLine(row.substring(bar + 1))
                                    if (source.length < 2) continue
                                    if (!source.any { it in '\u3040'..'\u30FF' }) continue
                                    if (!seen.add(source)) continue
                                    val translated = translateCached(source)
                                    lines += source to (translated ?: "")
                                    if (lines.size >= maxLines) break
                                }
                                table++
                            }

                            val body = buildString {
                                for ((source, translated) in lines) append(source).append('\t').append(translated).append('\n')
                            }
                            File(dir, "corpus.txt").writeText(body)
                            val blocked = lines.count { !atlasEncodable(foldToAtlas(it.second)) }
                            "corpus lines=${lines.size} tables=$table blocked=$blocked"
                        }
                        needle.startsWith("subst:") -> {
                            // subst:auto   collect the lines the game is fetching, translate them
                            //            and stage them so the very same copy yields Chinese.
                            // subst:report / subst:clear
                            val arg = needle.removePrefix("subst:").trim()
                            when {
                                arg == "report" -> {
                                    val report = NativeTextProbe.replacementReport()
                                    File(dir, "subst.txt").writeText(report)
                                    report.lineSequence().firstOrNull() ?: "empty"
                                }
                                arg == "clear" -> {
                                    NativeTextProbe.clearReplacements()
                                    "cleared"
                                }
                                arg == "pre" || arg.startsWith("pre:") -> {
                                    // Translate whole message tables before the game reads them.
                                    val perTable = arg.substringAfter(':', "120").toIntOrNull() ?: 120
                                    val trace = StringBuilder()
                                    val discovery = NativeTextProbe.discoverTextTables(0)
                                    trace.append("discovery: ").append(discovery.lineSequence().firstOrNull()).append('\n')

                                    // Prefer the tables the screen is actually pulling from, so
                                    // item and place-name tables keep their original wording.
                                    val hits = NativeTextProbe.hitTableIndices()
                                    trace.append("hits: ").append(hits.replace('\n', ' ')).append('\n')
                                    val targets = hits
                                        .lineSequence()
                                        .mapNotNull { it.substringBefore('|').toIntOrNull() }
                                        .toList()
                                        .ifEmpty { (0 until 24).toList() }
                                    trace.append("targets: ${targets.joinToString(",")}\n")

                                    val seen = HashSet<String>()
                                    val review = StringBuilder()
                                    var staged = 0
                                    var scanned = 0
                                    var unrenderable = 0
                                    trace.append("policy: ").append(policy.loadedFrom).append('\n')
                                    for (table in targets) {
                                        val listing = NativeTextProbe.tableEntryTexts(table, perTable)
                                        val rows = listing.lineSequence().count { it.contains('|') } - 1
                                        trace.append("table $table rows=$rows ${listing.lineSequence().firstOrNull()}\n")
                                        if (listing.startsWith("no such") || listing.startsWith("memory")) continue
                                        for (row in listing.lineSequence()) {
                                            val bar = row.indexOf('|')
                                            if (bar <= 0) continue
                                            val offset = row.substring(0, bar).toIntOrNull(16) ?: continue
                                            val source = row.substring(bar + 1).trim()
                                            if (source.length < 2) continue
                                            if (!seen.add(source)) continue
                                            scanned++
                                            if (scanned > 400) break
                                            val translated = policy.translate(source) ?: continue
                                            if (translated.isBlank()) continue
                                            val folded = policy.finalise(translated)
                                            // Never write a glyph the atlas cannot draw: the game
                                            // would paint its missing-glyph marker over the line.
                                            if (!atlasEncodable(folded)) {
                                                unrenderable++
                                                review.append(source).append('\t')
                                                    .append(folded).append('\t')
                                                    .append(missingGlyphs(folded)).append('\n')
                                                continue
                                            }
                                            val outcome = NativeTextProbe.stageReplacement(
                                                offset, folded, 0,
                                            )
                                            if (outcome.startsWith("staged") || outcome.startsWith("updated")) staged++
                                        }
                                        if (scanned > 400) break
                                    }
                                    NativeTextProbe.armAllTableWatch(8)
                                    trace.append("scanned=$scanned staged=$staged skippedUnrenderable=$unrenderable\n")
                                    File(dir, "subst.txt").writeText(trace.toString())
                                    // source<TAB>current wording<TAB>chars the atlas cannot draw
                                    File(dir, "review.txt").writeText(
                                        "# 待定稿：译文含图集画不出的字，或需要你给权威译名\n" +
                                            "# 把最终中文写进 manual.txt（原文<TAB>定稿）即可生效，无需重新编译\n" +
                                            review.toString()
                                    )
                                    "subst:pre staged=$staged skipped=$unrenderable ${policy.loadedFrom}"
                                }
                                else -> {
                                    NativeTextProbe.armAllTableWatch(8)
                                    val staged = HashMap<String, String>()
                                    val reviewLive = StringBuilder()
                                    var rounds = 0
                                    var unrenderable = 0
                                    while (rounds < 40) {
                                        rounds++
                                        Thread.sleep(500)
                                        val log = NativeTextProbe.readWatchLog()
                                        for (row in log.lineSequence()) {
                                            val parts = row.split("|")
                                            if (parts.size < 5) continue
                                            if (!parts[2].startsWith("idx=")) continue
                                            val pointer = parts[3].toLongOrNull(16) ?: continue
                                            if (pointer < 0x10000000L) continue
                                            val offset = (pointer - 0x10000000L).toInt()
                                            val source = parts.subList(4, parts.size)
                                                .joinToString("|")
                                                .trim()
                                            if (source.length < 2) continue
                                            if (staged.containsKey(source)) continue
                                            staged[source] = ""

                                            val translation = policy.translate(source)
                                            if (translation.isNullOrBlank()) continue

                                            val folded = policy.finalise(translation)
                                            if (!atlasEncodable(folded)) {
                                                unrenderable++
                                                reviewLive.append(source).append('\t')
                                                    .append(folded).append('\t')
                                                    .append(missingGlyphs(folded)).append('\n')
                                                continue
                                            }
                                            NativeTextProbe.stageReplacement(offset, folded, 0)
                                            staged[source] = translation
                                        }
                                    }
                                    val applied = staged.values.count { it.isNotEmpty() }
                                    if (reviewLive.isNotEmpty()) File(dir, "review.txt").writeText(reviewLive.toString())
                                    "subst staged=$applied skipped=$unrenderable seen=${staged.size} rounds=$rounds"
                                }
                            }
                        }
                        needle.startsWith("press:") -> {
                            // press:<vpadButtonId>:<holdMs> - drive the emulated gamepad directly.
                            // Overlay touches never reach the game's virtual buttons, so scripted
                            // navigation has to go through the emulated controller instead.
                            val parts = needle.removePrefix("press:").split(":", limit = 2)
                            val button = parts.getOrNull(0)?.trim()?.toIntOrNull() ?: 0
                            val holdMs = parts.getOrNull(1)?.trim()?.toIntOrNull() ?: 90
                            if (button <= 0) {
                                "press: bad button"
                            } else {
                                NativeInput.onOverlayButton(0, button, true)
                                Thread.sleep(holdMs.toLong().coerceIn(20, 3000))
                                NativeInput.onOverlayButton(0, button, false)
                                "pressed vpad button $button for ${holdMs}ms"
                            }
                        }
                        needle.startsWith("live") -> {
                            // live / live:off - keep re-recognising the picture and paint the
                            // translation straight over the original text.
                            val arg = needle.removePrefix("live").removePrefix(":").trim()
                            if (arg == "off") {
                                liveJob?.cancel()
                                liveJob = null
                                blocks = emptyList()
                                "live off"
                            } else {
                                startLiveInPlace()
                                "live on"
                            }
                        }
                        needle.startsWith("writetext:") -> {
                            // writetext:<hexOffset>:<maxBytes>:<utf8 text>
                            // Poking the string lets the game draw the translation with its
                            // own font, which is the only way to get correct placement.
                            val rest = needle.removePrefix("writetext:")
                            val parts = rest.split(":", limit = 3)
                            val offset = parts.getOrNull(0)?.trim()?.toIntOrNull(16) ?: 0
                            val maxBytes = parts.getOrNull(1)?.trim()?.toIntOrNull() ?: 0
                            val body = parts.getOrNull(2) ?: ""
                            NativeTextProbe.writeGuestText(offset, body, maxBytes)
                        }
                        needle.startsWith("drawprobe") -> {
                            // Renderside records: which small draws look like glyph quads and
                            // where their vertices land on screen.
                            val arg = needle.removePrefix("drawprobe").removePrefix(":").trim()
                            when (arg) {
                                "on" -> {
                                    NativeTextProbe.setDrawProbeEnabled(true)
                                    "draw probe on"
                                }
                                "off" -> {
                                    NativeTextProbe.setDrawProbeEnabled(false)
                                    "draw probe off"
                                }
                                else -> {
                                    val log = NativeTextProbe.drawProbeLog()
                                    File(dir, "drawprobe.txt").writeText(log)
                                    log.lineSequence().firstOrNull() ?: "draw probe empty"
                                }
                            }
                        }
                        needle.startsWith("watchlog") -> {
                            val log = NativeTextProbe.readWatchLog()
                            File(dir, "textwatch.txt").writeText(log)
                            log.lineSequence().firstOrNull() ?: ""
                        }
                        needle.startsWith("unwatch") -> NativeTextProbe.disarmReadWatch()
                        needle.startsWith("tables") -> {
                            val arg = needle.removePrefix("tables").removePrefix(":").trim()
                            val scan = arg.toIntOrNull(16) ?: 0x0C000000
                            val tables = NativeTextProbe.discoverTextTables(scan)
                            File(dir, "texttables.txt").writeText(tables)
                            tables.lineSequence().firstOrNull() ?: ""
                        }
                        needle.startsWith("watchtable:") -> {
                            val index = needle.removePrefix("watchtable:").toIntOrNull() ?: 0
                            NativeTextProbe.armTableWatch(index)
                        }
                        needle.startsWith("watchall") -> {
                            val arg = needle.removePrefix("watchall").removePrefix(":").trim()
                            val limit = arg.toIntOrNull() ?: 0
                            NativeTextProbe.armAllTableWatch(limit)
                        }
                        needle.startsWith("latest") -> {
                            val latest = NativeTextProbe.latestWatchText()
                            File(dir, "textlatest.txt").writeText(latest)
                            latest
                        }
                        needle.startsWith("autostop") -> {
                            autoJob?.cancel()
                            autoJob = null
                            "auto stopped"
                        }
                        needle.startsWith("watch:") -> {
                            val parts = needle.removePrefix("watch:").split(":")
                            val offset = parts.getOrNull(0)?.toIntOrNull(16) ?: 0
                            val length = parts.getOrNull(1)?.toIntOrNull(16) ?: 0x1000
                            NativeTextProbe.armReadWatch(offset, length)
                        }
                        needle.isNotEmpty() -> {
                            val found = NativeTextProbe.searchGuestText(needle)
                            File(dir, "textsearch.txt").writeText(found)
                            found.lineSequence().firstOrNull() ?: ""
                        }
                        else -> {
                            val dump = NativeTextProbe.scanGuestText(-1)
                            File(dir, "textprobe.txt").writeText(dump)
                            dump.lineSequence().firstOrNull() ?: ""
                        }
                    }
                }
            }

            state = result.fold(
                onSuccess = { header ->
                    val parsed = Regex("runs=(\\d+) utf8=(\\d+) sjis=(\\d+)").find(header)
                    val searchHits = Regex("hits=(\\d+)").find(header)
                    val watchHits = Regex("watchHits=(\\d+)").find(header)
                    val armed = Regex("armed=([0-9a-f]+)").find(header)
                    val tables = Regex("^tables=(\\d+)").find(header)
                    val armedTable = Regex("^table=(\\d+) base=([0-9a-f]+) count=(\\d+)").find(header)
                    val watchAll = Regex("^watchall armed=(\\d+) ranges=(\\d+) of=(\\d+) best=([0-9a-f]+)").find(header)
                    when {
                        watchAll != null -> TranslateUiState.Failure(
                            "watch: ${watchAll.groupValues[1]} tables / ${watchAll.groupValues[2]} ranges (of ${watchAll.groupValues[3]}), best @ ${watchAll.groupValues[4]}",
                        )
                        armedTable != null -> TranslateUiState.Failure(
                            "watch table ${armedTable.groupValues[1]} @ ${armedTable.groupValues[2]} n=${armedTable.groupValues[3]}",
                        )
                        tables != null -> TranslateUiState.Failure("tables found: ${tables.groupValues[1]}")
                        armed != null -> TranslateUiState.Failure("watch armed at ${armed.groupValues[1]}")
                        watchHits != null -> TranslateUiState.Failure(
                            tr("Memory scan: {0} text runs", watchHits.groupValues[1]) + " watches",
                        )
                        parsed != null -> TranslateUiState.Failure(
                            tr("Memory scan: {0} text runs", parsed.groupValues[1]) +
                                " (utf8 " + parsed.groupValues[2] + " / sjis " + parsed.groupValues[3] + ")",
                        )
                        searchHits != null -> TranslateUiState.Failure(
                            tr("Memory scan: {0} text runs", searchHits.groupValues[1]) + " hits",
                        )
                        else -> TranslateUiState.Failure(tr("Memory scan failed"))
                    }
                },
                onFailure = { TranslateUiState.Failure(tr("Memory scan failed")) },
            )
        }
    }

    DisposableEffect(Unit) {
        GameTranslateController.requestTranslate = { translateCurrentScreen() }
        GameTranslateController.requestScan = { scanGuestMemory() }

        onDispose {
            GameTranslateController.requestTranslate = null
            GameTranslateController.requestScan = null
        }
    }

    Box(
        modifier = modifier
            .fillMaxSize()
            .onGloballyPositioned { coordinates ->
                val position = coordinates.positionInWindow()
                overlayOrigin = IntOffset(position.x.roundToInt(), position.y.roundToInt())
            },
    ) {
        val picture = pictureRect
        if (picture != null && blocks.isNotEmpty()) {
            blocks.forEach { block ->
                val blockLeftPx = (picture.left - overlayOrigin.x) + block.left * picture.width()
                val blockTopPx = (picture.top - overlayOrigin.y) + block.top * picture.height()
                val blockWidthPx = ((block.right - block.left) * picture.width()).coerceAtLeast(1f)
                val blockHeightPx = ((block.bottom - block.top) * picture.height()).coerceAtLeast(1f)
                val charCount = block.text.length.coerceAtLeast(1)
                val fittedPx = minOf(blockHeightPx * 0.58f, blockWidthPx / charCount * 1.05f)
                    .coerceIn(9f, blockHeightPx)

                Box(
                    modifier = Modifier
                        .offset { IntOffset(blockLeftPx.roundToInt(), blockTopPx.roundToInt()) }
                        .size(
                            with(density) { blockWidthPx.toDp() },
                            with(density) { blockHeightPx.toDp() },
                        )
                        .background(Color.Black.copy(alpha = 0.82f), RoundedCornerShape(3.dp)),
                    contentAlignment = Alignment.CenterStart,
                ) {
                    Text(
                        text = block.text,
                        color = Color.White,
                        fontSize = with(density) { fittedPx.toSp() },
                        lineHeight = with(density) { (fittedPx * 1.15f).toSp() },
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.padding(horizontal = 3.dp),
                    )
                }
            }
        }

        Box(
            modifier = Modifier
                .align(Alignment.TopStart)
                .padding(top = 16.dp, start = 16.dp)
                .size(44.dp)
                .background(Color.Black.copy(alpha = 0.45f), CircleShape)
                .combinedClickable(
                    onClick = { translateCurrentScreen() },
                    onLongClick = { scanGuestMemory() },
                ),
            contentAlignment = Alignment.Center,
        ) {
            if (state is TranslateUiState.Busy) {
                CircularProgressIndicator(
                    modifier = Modifier.size(20.dp),
                    color = Color.White,
                    strokeWidth = 2.dp,
                )
            } else {
                Text(text = "译", color = Color.White, fontSize = 18.sp)
            }
        }

        val panel = when (val current = state) {
            is TranslateUiState.Busy -> current.message
            is TranslateUiState.Failure -> current.message
            is TranslateUiState.Result -> current.translation
            TranslateUiState.Idle -> null
        }

        if (panel != null && !(state is TranslateUiState.Result && blocks.isNotEmpty())) {
            Column(
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .padding(horizontal = 16.dp, vertical = 24.dp)
                    .widthIn(max = 640.dp)
                    .background(Color.Black.copy(alpha = 0.72f), RoundedCornerShape(12.dp))
                    .padding(horizontal = 16.dp, vertical = 12.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                if (state is TranslateUiState.Result) {
                    Text(
                        text = (state as TranslateUiState.Result).source,
                        color = Color.White.copy(alpha = 0.6f),
                        fontSize = 13.sp,
                    )
                    Text(
                        text = panel,
                        color = Color.White,
                        fontSize = 18.sp,
                        fontWeight = FontWeight.Medium,
                    )
                } else {
                    Text(text = panel, color = Color.White, fontSize = 15.sp)
                }
            }
        }
    }
}