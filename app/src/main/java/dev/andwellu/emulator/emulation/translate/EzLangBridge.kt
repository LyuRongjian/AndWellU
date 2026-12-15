package dev.andwellu.emulator.emulation.translate

import android.content.Context
import android.os.Bundle
import android.util.Log
import com.ezlang.api.EzLangClient
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * 独立翻译服务 EzLang 的接入桥。
 *
 * 定位：EzLang 是**可选增强**，不是依赖。服务没装、被杀、协议不匹配、binder 抖一下，
 * 一律退回应用内那条老路（manual.txt 查表 + ML Kit）。游戏因为翻译服务挂掉而起不来，
 * 是不可接受的故障，所以这里每条对外路径都满足三件事：不抛异常、不在调用线程做阻塞 IO、
 * 失败只会退步不会卡住。
 *
 * 热路径只有 [lookup]（binder 查表，微秒级）；绑定、送翻、写状态文件全在 [io] 线程。
 */
object EzLangBridge {
    /** 目前只有 Wii U 一条产品线；命名空间按服务要求留着，换平台改这一处。 */
    const val PLATFORM = "wiiu"

    private const val TAG = "EzLangBridge"

    /** 服务侧 MAX_BATCH=256、MAX_SOURCE_LEN=256。长度留余量，超长整句会被服务丢弃。 */
    private const val FLUSH_AT = 256
    private const val MAX_SUBMIT_LEN = 250
    private const val FLUSH_INTERVAL_MS = 15_000L

    /** 连续失败到阈值就熔断，别让每帧都去撞一个已经死掉的 binder。 */
    private const val FAILURE_THRESHOLD = 3
    private const val COOLDOWN_MS = 120_000L

    /** 补报字形集的重试间隔：够短能尽早报上，够长不会每帧起任务。 */
    private const val GLYPH_RETRY_MS = 4_000L

    @Volatile private var client: EzLangClient? = null
    @Volatile private var sessionId: String? = null
    @Volatile private var gameId: String = ""
    @Volatile private var connecting = false
    @Volatile private var circuitOpenUntil = 0L
    @Volatile private var app: Context? = null
    @Volatile private var glyphReported = false
    @Volatile private var lastGlyphTry = 0L

    private val failures = AtomicInteger()
    private val lastFlush = AtomicLong(System.currentTimeMillis())
    private val misses = LinkedHashSet<String>()

    private val io = Executors.newSingleThreadExecutor { r ->
        Thread(r, "ezlang-io").apply { isDaemon = true }
    }

    /**
     * 字形重试**不能占用 [io]**：那是单线程队列，送翻 flush 也在上面排。
     * 重试要等表读盘，等于把送翻饿住几十秒，所以给它自己的调度线程。
     */
    private val glyphRetry = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "ezlang-glyph").apply { isDaemon = true }
    }

    val isConnected: Boolean get() = client != null

    @Volatile private var launchPath: String? = null

    /**
     * 从游戏列表启动：这里能拿到真实 titleId，直接用，并把 path 记下来。
     */
    fun rememberAndAttach(context: Context, titleId: Long, titleName: String?, path: String?) {
        val ctx = context.applicationContext
        if (path != null) {
            launchPath = path
            writeLaunchRecord(ctx, path, titleId, titleName)
        }
        attach(ctx, titleId, titleName)
    }

    /**
     * 桌面快捷方式启动：Intent 里只有路径没有 titleId，而 titleId 恰恰是语料的命名空间主键。
     *
     * 不去反查 native（要么抢一个已被游戏列表占用的回调，要么加 JNI 重编 C++），
     * 而是复用上次列表启动写下的记录。记录跟当前路径不一致就什么都不做——
     * 拿错 titleId 比不接服务糟得多：会把 A 游戏的译文当 B 游戏的整句定稿显示出来。
     */
    fun attachByPath(context: Context, path: String?) {
        if (path == null) return
        if (path == launchPath) return
        val ctx = context.applicationContext
        val rec = readLaunchRecord(ctx) ?: return
        if (rec.path != path) {
            status("launch path 与记录不符，跳过接入：$path")
            return
        }
        launchPath = path
        attach(ctx, rec.titleId, rec.titleName)
    }

    private class LaunchRecord(val path: String, val titleId: Long, val titleName: String?)

    private fun recordFile(ctx: Context): File? =
        runCatching { File(ctx.getExternalFilesDir(null), "ezlang_launch.txt") }.getOrNull()

    private fun writeLaunchRecord(ctx: Context, path: String, titleId: Long, titleName: String?) {
        val f = recordFile(ctx) ?: return
        runCatching { f.writeText("$path\t$titleId\t${titleName ?: ""}\n") }
    }

    private fun readLaunchRecord(ctx: Context): LaunchRecord? {
        val f = recordFile(ctx) ?: return null
        return runCatching {
            val parts = f.readText().trim().split('\t')
            if (parts.size < 2) return null
            LaunchRecord(parts[0], parts[1].toLong(), parts.getOrNull(2)?.takeIf { it.isNotEmpty() })
        }.getOrNull()
    }

    /**
     * 游戏启动时调用。幂等：同一 title 重复调用只重开会话，不重复绑定。
     *
     * files/ezlang.txt 写成 "off" 可整条关掉——真机 A/B 必须能一行命令退回旧行为，
     * 而不是为此重编 APK。
     */
    fun attach(context: Context, titleId: Long, titleName: String?) {
        val ctx = context.applicationContext
        app = ctx

        // 服务的 gameId 是 16 位补零的十六进制串。少了前导零就跟已导入的语料对不上，
        // 症状是"导入成功、一条都查不到"，很难往这里想。
        val gid = titleId.toString(16).padStart(16, '0')
        gameId = gid

        if (switchOff(ctx)) {
            status("disabled by files/ezlang.txt (title=$gid)")
            return
        }
        if (client != null) {
            openSession(gid, titleName)
            AutoTextApply.maybeStart(ctx.getExternalFilesDir(null))
            return
        }
        if (connecting) return
        connecting = true
        io.execute {
            val c = EzLangClient(ctx)
            if (!c.connect()) {
                connecting = false
                // 装了却拉不起来，和压根没装，得分开说。
                // MIUI 的自启动管理会直接拒掉跨应用 bindService（真机 logcat：
                // WakePathChecker AutoStart Reject caller=dev.andwellu.emulator.debug），
                // 这时报"未安装"会让人去翻安装包，白找——该去权限设置里放行。
                val why = if (serviceInstalled(ctx)) {
                    "bind failed — 已安装但拉不起来：ROM 的自启动/后台限制拦了，去权限里放行 EzLang，或先手动开一次它"
                } else {
                    "bind failed — EzLang 未安装"
                }
                status("$why title=$gid")
                return@execute
            }
            client = c
            connecting = false
            openSession(gid, titleName)
            // 连上就启动“启动期自动套用”：扫描 MEM2，查 EzLang，写回内存。不需要 adb 探针。
            AutoTextApply.maybeStart(ctx.getExternalFilesDir(null))
            val caps = runCatching { c.capabilities() }.getOrNull()
            status(
                "connected title=$gid modelReady=${caps?.getBoolean("modelReady") ?: false} " +
                    // 服务侧用 putStringArray（String[]），必须 getStringArray 读；读错类型不崩，
                    // 只静默返回 null 并在 logcat 打一条 Bundle 警告——真机第一轮就是这么丢信息的。
                    "backends=${caps?.getStringArray("backends")?.joinToString() ?: "-"}"
            )
        }
    }

    /** 送翻前必须让服务认账（会话里存约束），字形闸门的数据也在这一步交出去。 */
    private fun openSession(gid: String, titleName: String?) {
        val c = client ?: return
        val cfg = Bundle().apply {
            putString("platform", PLATFORM)
            putString("gameId", gid)
            putString("titleName", titleName ?: gid)
        }
        sessionId = runCatching { c.beginSession(cfg) }.getOrNull()
        glyphReported = false
        retryGlyphsUntilReported()
    }

    /**
     * 字形证据要**惰性补报**：启动时热更表往往还没读完（读盘在 overlay 侧，比绑定晚），
     * 真机实测第一次 attach 拿到的证据是空串——只在 openSession 报一次的话，
     * 恰恰是"第一次进这个游戏"这条最需要的链永远不发。
     *
     * 补报走 io 线程：lookup 在帧路径上，binder 调用一次都不能留在那里。
     */
    private fun maybeReportGlyphs() {
        if (glyphReported || client == null || gameId.isEmpty()) return
        val now = System.currentTimeMillis()
        if (now - lastGlyphTry < GLYPH_RETRY_MS) return
        lastGlyphTry = now
        val c = client ?: return
        io.execute {
            if (glyphReported) return@execute
            val evidence = runCatching { atlasGlyphEvidence(app?.getExternalFilesDir(null)) }.getOrDefault("")
            if (evidence.isEmpty()) return@execute
            if (runCatching { c.setGlyphSet(PLATFORM, gameId, evidence) }.isSuccess) {
                glyphReported = true
                status("glyphset reported: ${evidence.length} chars title=$gameId")
            }
        }
    }

    /**
     * attach 之后自己重试，**不能只挂在 lookup/miss 上**：本地定稿表命中的句子不会走查表，
     * 真机验证时 3993 条全在 manual 里命中，热路径一次都没触发，字形集因此永远没报出去。
     * 表读盘在 overlay 侧、比绑定晚，所以要给它时间。
     */
    private fun retryGlyphsUntilReported() {
        var tries = 0
        glyphRetry.schedule(object : Runnable {
            override fun run() {
                val c = client
                if (glyphReported || c == null || gameId.isEmpty()) return
                val evidence = runCatching { atlasGlyphEvidence(app?.getExternalFilesDir(null)) }.getOrDefault("")
                if (evidence.isNotEmpty() &&
                    runCatching { c.setGlyphSet(PLATFORM, gameId, evidence) }.isSuccess
                ) {
                    glyphReported = true
                    status("glyphset reported: ${evidence.length} chars title=$gameId")
                    return
                }
                // 表还没读到就多等几轮；一直读不到就算了，热路径上的 maybeReportGlyphs 还会补。
                if (++tries < 30) glyphRetry.schedule(this, GLYPH_RETRY_MS, TimeUnit.MILLISECONDS)
            }
        }, GLYPH_RETRY_MS, TimeUnit.MILLISECONDS)
    }

    private fun serviceInstalled(ctx: Context): Boolean = runCatching {
        ctx.packageManager.getPackageInfo("com.ezlang", 0)
        true
    }.getOrDefault(false)

    /**
     * 热路径查表。没连上、熔断中、服务没这条，统统返回 null 让调用方走原有路径。
     */
    fun lookup(text: String): String? {
        val c = client ?: return null
        if (gameId.isEmpty() || System.currentTimeMillis() < circuitOpenUntil) return null
        val hit = runCatching { c.lookup(PLATFORM, gameId, text) }
        if (hit.isFailure) {
            trip("lookup")
            return null
        }
        failures.set(0)
        if (!glyphReported) maybeReportGlyphs()
        return hit.getOrNull()?.takeIf { it.isNotBlank() }
    }

    /**
     * 批量查表：给启动期自动套用用，一次 binder 拿回几百条译文，避免逐条往返。
     * 未连接或失败返回空列表，调用方自然当作“没有可套用的”。
     */
    fun lookupBatch(texts: List<String>): List<String?> {
        val c = client ?: return emptyList()
        if (gameId.isEmpty() || texts.isEmpty() || System.currentTimeMillis() < circuitOpenUntil) return emptyList()
        val out = ArrayList<String?>(texts.size)
        var from = 0
        while (from < texts.size) {
            val chunk = texts.subList(from, minOf(from + 200, texts.size))
            val got = runCatching { c.lookupBatch(PLATFORM, gameId, chunk) }.getOrElse {
                trip("lookupBatch")
                return out
            }
            out.addAll(got)
            from += chunk.size
        }
        failures.set(0)
        return out
    }

    /** 查不到的原文攒起来送翻，让新游戏第一次遇到的句子有机会进服务而不是永远只走本地。 */
    fun miss(text: String) {
        if (client == null || gameId.isEmpty()) return
        if (!glyphReported) maybeReportGlyphs()
        val t = text.trim()
        if (t.isEmpty() || t.length > MAX_SUBMIT_LEN) return
        var due = false
        synchronized(misses) {
            if (misses.add(t)) {
                due = misses.size >= FLUSH_AT ||
                    System.currentTimeMillis() - lastFlush.get() >= FLUSH_INTERVAL_MS
            }
        }
        if (due) flush()
    }

    /**
     * 把攒下的未命中句子交给服务。必须走 [io] 线程：真机日志证明 binder 往返会抖到帧循环，
     * 一次提交一批而不是一条一事务。
     */
    fun flush() {
        val c = client ?: return
        val sid = sessionId ?: return
        val batch: List<String>
        synchronized(misses) {
            if (misses.isEmpty()) return
            batch = misses.take(FLUSH_AT).toList()
            misses.removeAll(batch.toSet())
            lastFlush.set(System.currentTimeMillis())
        }
        io.execute {
            val accepted = runCatching { c.submit(sid, batch) }.getOrDefault(0)
            if (accepted > 0) {
                failures.set(0)
                Log.i(TAG, "submitted $accepted/${batch.size} for $gameId")
            } else {
                // 全被拒通常是超长或会话已失效，丢回去重集合等下一轮，不重试同一批。
                trip("submit")
            }
        }
    }

    /** 服务侧改完规则要重刷整句译文，端上的缓存必须跟着作废，否则屏幕上是旧结果。 */
    fun invalidateLocal(reason: String) {
        Log.i(TAG, "local cache invalidated: $reason")
    }

    private fun trip(where: String) {
        if (failures.incrementAndGet() < FAILURE_THRESHOLD) return
        circuitOpenUntil = System.currentTimeMillis() + COOLDOWN_MS
        Log.w(TAG, "circuit open ${COOLDOWN_MS / 1000}s after $FAILURE_THRESHOLD failures at $where")
        status("circuit open after failure in $where")
    }

    private fun switchOff(ctx: Context): Boolean =
        runCatching { File(ctx.getExternalFilesDir(null), "ezlang.txt").readText().trim() }
            .getOrNull()?.equals("off", ignoreCase = true) == true

    private fun status(line: String) {
        val ctx = app ?: return
        runCatching {
            val dir = ctx.getExternalFilesDir(null) ?: return
            File(dir, "ezlang_status.txt").writeText(
                line + "\nconnected=" + (client != null) +
                    "\ntitle=" + gameId +
                    "\nqueued=" + synchronized(misses) { misses.size } +
                    "\n"
            )
        }
    }

    /** 给界面/探针看的一行状态，不参与逻辑。 */
    fun statusLine(): String =
        "connected=${client != null} title=$gameId session=${sessionId != null} " +
            "queued=${synchronized(misses) { misses.size }} cooldown=${System.currentTimeMillis() < circuitOpenUntil}"
}
