package dev.andwellu.emulator.emulation.translate

import android.util.Log
import dev.andwellu.emulator.nativeinterface.NativeTextProbe
import java.io.File

/**
 * 启动期自动套用：从 EzLang 查译文写回游戏内存，不依赖 adb / probe_cmd.txt。
 *
 * 流程（全在手机本地完成）：
 *   1. 等游戏把内存表和文本池读进 MEM2；
 *   2. NativeTextProbe.listGuestStrings 列出 MEM2 里所有 NUL 结尾的 UTF-8 日文串（含地址与字节长）；
 *   3. EzLangBridge.lookupBatch 批量查 EzLang 语料库（语料存在 EzLang 自己的 DB 里）；
 *   4. 命中的译文直接写回原地址（长度放不下就跳过，绝不越界）。
 *
 * 多趟扫描是刻意的：游戏可能在后面的流程里重新装载文本池，或者到下一个场景才把
 * 新一批字符串读进来；每一趟都只看当前还留在内存里的日文，已替换掉的不会重复命中。
 * 这一整条链路只用模拟器自带的 JNI + 模拟器侧的 EzLang 客户端，不碰网络。
 */
object AutoTextApply {
    private const val TAG = "EzLangAutoApply"

    /** 最多扫多少趟、每趟间隔。~96 秒覆盖 CG + 标题 + 进入菜单。 */
    private const val PASSES = 12
    private const val PASS_INTERVAL_MS = 8_000L
    private const val FIRST_DELAY_MS = 4_000L
    private const val MEMORY_WAIT_RETRY = 90

    @Volatile private var started = false

    fun maybeStart(dir: File?) {
        if (dir == null) return
        synchronized(this) {
            if (started) return
            started = true
        }
        Thread({ run(dir) }, "ezlang-autoapply").apply {
            isDaemon = true
            priority = Thread.NORM_PRIORITY - 1
            start()
        }
    }

    private fun status(dir: File, text: String) {
        runCatching { File(dir, "ezlang_autotext.txt").writeText(text) }
    }

    private fun run(dir: File) {
        val report = StringBuilder()
        fun line(s: String) {
            report.append(s).append('\n')
            if (report.length > 6000) report.delete(0, report.length - 5000)
            status(dir, report.toString())
        }

        try {
            Thread.sleep(FIRST_DELAY_MS)

            // 等内存映射好并且游戏已经读入至少一批日文串。
            var ready = false
            for (i in 1..MEMORY_WAIT_RETRY) {
                val raw = runCatching { NativeTextProbe.listGuestStrings() }.getOrNull().orEmpty()
                if (raw.isNotEmpty() && !raw.startsWith("memory not mapped")) {
                    ready = true
                    break
                }
                Thread.sleep(1_000)
            }
            if (!ready) {
                line("memory never became readable")
                return
            }

            var totalWritten = 0
            var totalSeenSources = 0
            for (pass in 1..PASSES) {
                if (!EzLangBridge.isConnected) {
                    line("pass $pass: EzLang not connected, skip")
                    Thread.sleep(PASS_INTERVAL_MS)
                    continue
                }
                val raw = runCatching { NativeTextProbe.listGuestStrings() }.getOrNull().orEmpty()
                if (raw.isEmpty() || raw.startsWith("memory not mapped")) {
                    line("pass $pass: memory not mapped")
                    Thread.sleep(PASS_INTERVAL_MS)
                    continue
                }

                val occurrences = LinkedHashMap<String, MutableList<Pair<Int, Int>>>()
                var rows = 0
                for (row in raw.lineSequence()) {
                    if (row.startsWith("strings=") || row.isEmpty()) continue
                    val a = row.indexOf('|')
                    if (a <= 0) continue
                    val b = row.indexOf('|', a + 1)
                    if (b <= 0) continue
                    val offset = row.substring(0, a).toIntOrNull(16) ?: continue
                    val len = row.substring(a + 1, b).toIntOrNull() ?: continue
                    val text = unescape(row.substring(b + 1))
                    if (text.isEmpty()) continue
                    rows++
                    occurrences.getOrPut(text) { ArrayList(1) }.add(offset to len)
                }

                val sources = occurrences.keys.toList()
                var hits = 0
                var written = 0
                var tooLong = 0
                var from = 0
                while (from < sources.size) {
                    val chunk = sources.subList(from, minOf(from + 200, sources.size))
                    val got = EzLangBridge.lookupBatch(chunk)
                    for (i in chunk.indices) {
                        val hit = got.getOrNull(i) ?: continue
                        val src = chunk[i]
                        if (hit.isBlank() || hit == src) continue
                        hits++
                        val need = hit.toByteArray(Charsets.UTF_8).size
                        for ((offset, origLen) in occurrences[src].orEmpty()) {
                            // 槽位 = 原串字节 + NUL。译文放不下就跳过这一处，绝不越界。
                            if (need > origLen) {
                                tooLong++
                                continue
                            }
                            val outcome = runCatching {
                                NativeTextProbe.writeGuestText(offset, hit, origLen + 1)
                            }.getOrNull().orEmpty()
                            if (outcome.startsWith("wrote")) written++
                        }
                    }
                    from += chunk.size
                }

                totalWritten += written
                totalSeenSources = sources.size
                line("pass $pass: strings=$rows sources=${sources.size} hits=$hits written=$written tooLong=$tooLong total=$totalWritten")
                if (written > 0) Log.i(TAG, "pass $pass wrote $written strings from EzLang (total $totalWritten)")
                Thread.sleep(PASS_INTERVAL_MS)
            }
            line("done: totalWritten=$totalWritten lastSources=$totalSeenSources")
        } catch (t: Throwable) {
            line("failed: ${t.javaClass.simpleName}: ${t.message}")
            Log.w(TAG, "auto apply failed", t)
        }
    }

    private fun unescape(s: String): String {
        if (!s.contains('\\')) return s
        val sb = StringBuilder(s.length)
        var i = 0
        while (i < s.length) {
            val c = s[i]
            if (c == '\\' && i + 1 < s.length) {
                when (s[i + 1]) {
                    'n' -> sb.append('\n')
                    'r' -> sb.append('\r')
                    't' -> sb.append('\t')
                    '\\' -> sb.append('\\')
                    else -> sb.append(s[i + 1])
                }
                i += 2
            } else {
                sb.append(c)
                i++
            }
        }
        return sb.toString()
    }
}