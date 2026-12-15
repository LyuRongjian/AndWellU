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

    val japanese = lines.filter { it.hasJapanese }
    if (japanese.isNotEmpty()) {
        val matched = if (sourceLine.isNotBlank()) {
            japanese.filter { sharedCharacterCount(it.text, sourceLine) * 2 >= it.text.count { c -> !c.isWhitespace() } }
        } else {
            emptyList()
        }
        val group = matched.ifEmpty {
            listOfNotNull(japanese.maxByOrNull { it.bottom })
        }

        val translation = (knownTranslation ?: "")
            .ifBlank { runCatching { GameTextTranslator.translate(group.joinToString(" ") { it.text }) }.getOrDefault("") }

        if (translation.isNotBlank()) {
            blocks.add(
                InPlaceBlock(
                    left = group.minOf { it.left } / width,
                    top = group.minOf { it.top } / height,
                    right = group.maxOf { it.right } / width,
                    bottom = group.maxOf { it.bottom } / height,
                    text = translation,
                ),
            )
        }
    }

    // Latin lines (button prompts and the like). Brand and logo lines are left alone.
    val latin = lines
        .filter { !it.hasJapanese }
        .filter { it.text.count { c -> c.isLetter() } >= 4 && it.text.trim().contains(' ') }
        .filter { !brandLineRegex.containsMatchIn(it.text) }
        .take(3)

    for (line in latin) {
        val translation = runCatching { GameTextTranslator.translate(line.text) }.getOrNull()
        if (translation.isNullOrBlank()) continue
        if (translation.equals(line.text, ignoreCase = true)) continue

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
    fun showInPlace(sourceLine: String, translation: String?) {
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

            delay(6000)
            blocks = emptyList()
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

                    when {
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