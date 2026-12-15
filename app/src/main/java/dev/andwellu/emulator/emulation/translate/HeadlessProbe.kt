package dev.andwellu.emulator.emulation.translate

import android.content.Context
import android.util.Log
import dev.andwellu.emulator.nativeinterface.NativeTextProbe
import java.io.File
import java.util.concurrent.Executors

/**
 * 无界面探针：`files/probe_cmd.txt` 存在就在后台把命令跑一遍，结果写 `files/probe_out.txt`。
 *
 * 为什么要这一层：`needle.txt` 那套调试入口挂在 overlay 的按钮动作上，非要先在界面上点一下
 * 才会执行。改字体形态要判的是"游戏资源读进内存之后 MEM2 里有没有东西"，那必须能在电脑侧
 * 一条 adb 命令跑完，不能依赖手点——手点这条路之前已经被证明延时高到没法用。
 *
 * 只读不改内存，且只在 debug 包生效：这是诊断工具，不该进正式包。
 */
object HeadlessProbe {
    private const val BOOT_WAIT_MS = 3_000L
    private const val DRAW_COLLECT_MS = 12_000L
    private const val MAX_SECTION = 6_000
    private const val POLL_MS = 5_000L

    private val io = Executors.newSingleThreadExecutor { r ->
        Thread(r, "probe-io").apply { isDaemon = true }
    }
    @Volatile private var watching = false

    /**
     * 起一个轮询：`probe_cmd.txt` 一出现就跑，跑完删掉。
     *
     * 只在建 Activity 时读一次是不够的——要看的文字往往在开场动画之后才出现（动画两百秒），
     * 那一刻才能采到真正的字形绘制。轮询让电脑侧随时下命令，不需要在游戏界面上点任何东西。
     */
    fun maybeRun(ctx: Context) {
        if (!isDebuggable(ctx) || watching) return
        watching = true
        val app = ctx.applicationContext
        io.execute {
            while (true) {
                val dir = app.getExternalFilesDir(null)
                val cmd = dir?.let { File(it, "probe_cmd.txt") }
                if (cmd != null && cmd.exists()) {
                    val script = runCatching { cmd.readText() }.getOrDefault("")
                    runCatching { cmd.delete() }
                    runCatching { File(dir, "probe_out.txt").delete() }
                    runCatching { run(app, script) }
                        .onFailure { Log.w("HeadlessProbe", "probe failed", it) }
                }
                Thread.sleep(POLL_MS)
            }
        }
    }


    private fun isDebuggable(ctx: Context): Boolean = runCatching {
        (ctx.applicationInfo.flags and android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0
    }.getOrDefault(false)

    private fun run(ctx: Context, script: String) {
        val dir = ctx.getExternalFilesDir(null) ?: return
        val out = StringBuilder()
        var wantDraw = false

        out.append("boot wait ${BOOT_WAIT_MS / 1000}s\n")
        Thread.sleep(BOOT_WAIT_MS)

        for (raw in script.lines()) {
            val line = raw.trim()
            if (line.isEmpty() || line.startsWith("#")) continue
            val name = line.substringBefore(':').lowercase()
            val arg = line.substringAfter(':', "")
            out.append("### ").append(line).append('\n')
            val text = when (name) {
                // 原始字节搜索。MEM2 里有没有 TTF 残留，看的就是 glyf/cmap/OS/2 这几个表名。
                "search" -> safe { NativeTextProbe.searchGuestText(arg) }
                // 同 search，但把 MEM1 / 模块代码区等所有已映射的 MMU 窗口也一起搜。
                "vsearch" -> safe { NativeTextProbe.searchGuestText("all:$arg") }
                // 读监控：`watch:<offsetHex>:<len>`，游戏读到该页时记下地址与 PC。
                "watch" -> safe {
                    val parts = arg.split(':')
                    val off = parts[0].trim().toIntOrNull(16) ?: -1
                    val len = parts.getOrNull(1)?.trim()?.toIntOrNull() ?: 64
                    if (off < 0) "bad args" else NativeTextProbe.armReadWatch(off, len)
                }
                "watchlog" -> safe { NativeTextProbe.readWatchLog() }
                "unwatch" -> safe { NativeTextProbe.disarmReadWatch() }
                "scan" -> safe { NativeTextProbe.scanGuestText(arg.toIntOrNull() ?: 120) }
                "tables" -> safe { NativeTextProbe.discoverTextTables(arg.toIntOrNull() ?: 0) }
                // 落盘原始字节：`dump:<offsetHex>:<lengthDec>:<fileName>`
                // 图集是 4MB 级，只有写成文件再 adb pull 才拿得回来。
                "dump" -> safe {
                    val parts = arg.split(':')
                    val off = parts[0].trim()
                    val len = parts[1].trim().toIntOrNull() ?: 4 * 1024 * 1024
                    val name = parts.getOrNull(2)?.trim()?.takeIf { it.isNotEmpty() } ?: "mem2.bin"
                    val path = File(ctx.getExternalFilesDir(null), name).absolutePath
                    NativeTextProbe.searchGuestText("dumpfile:$off:${len.toString(16)}:$path")
                }
                "drawon" -> {
                    wantDraw = true
                    safe { NativeTextProbe.setDrawProbeEnabled(true); "enabled" }
                }
                // 让渲染层把指定物理地址的纹理按 GX2 tile 解码并写成 TGA：
                // `texdump:<physAddrHex>`。图集是烘焙位图，线性读 MEM2 只有斜纹，
                // 走渲染器现成的解码器才拿得到真正的字形图。
                "texdump" -> safe {
                    val a = arg.trim().removePrefix("0x").lowercase()
                    if (a == "large") NativeTextProbe.setTexDumpTarget(0xFFFFFFFFL)
                    else {
                        val addr = a.toLongOrNull(16)
                        if (addr == null) "bad address" else NativeTextProbe.setTexDumpTarget(addr)
                    }
                }
                "texlog" -> safe { NativeTextProbe.writeTexLog() }
                // 直接改 guest 里的文本，让游戏用自己的字体把字画出来：
                // `write:<offsetHex>:<utf8Hex>[:<maxBytes>]`
                // 这是验证"能不能不靠 overlay 直接换文本"的关键一步 —— 图集缺字就会露馅。
                "write" -> safe {
                    val parts = arg.split(':')
                    val off = parts[0].trim().toIntOrNull(16)
                    val hex = parts[1].trim()
                    if (off == null || hex.length % 2 != 0) "bad args"
                    else {
                        val bytes = ByteArray(hex.length / 2) {
                            hex.substring(it * 2, it * 2 + 2).toInt(16).toByte()
                        }
                        val maxBytes = parts.getOrNull(2)?.trim()?.toIntOrNull() ?: bytes.size
                        NativeTextProbe.writeGuestText(off, String(bytes, Charsets.UTF_8), maxBytes)
                    }
                }
                "wait" -> {
                    Thread.sleep(((arg.toLongOrNull() ?: 5L) * 1000L).coerceAtMost(60_000L))
                    "ok"
                }
                else -> "unknown command"
            }
            out.append(text.take(MAX_SECTION)).append('\n')
        }

        if (wantDraw) {
            out.append("### drawProbeLog (after ${DRAW_COLLECT_MS / 1000}s)\n")
            Thread.sleep(DRAW_COLLECT_MS)
            out.append(safe { NativeTextProbe.drawProbeLog() }.take(MAX_SECTION)).append('\n')
        }

        runCatching { File(dir, "probe_out.txt").writeText(out.toString()) }
    }

    private inline fun safe(block: () -> String): String =
        runCatching(block).getOrElse { "error: ${it.javaClass.simpleName}: ${it.message}" }
}
