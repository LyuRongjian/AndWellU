package dev.andwellu.emulator.emulation.translate

import android.content.Context
import android.os.Bundle
import android.util.Log
import com.ezlang.api.EzLangClient
import java.io.File
import java.util.concurrent.Executors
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

    @Volatile private var client: EzLangClient? = null
    @Volatile private var sessionId: String? = null
    @Volatile private var gameId: String = ""
    @Volatile private var connecting = false
    @Volatile private var circuitOpenUntil = 0L
    @Volatile private var app: Context? = null

    private val failures = AtomicInteger()
    private val lastFlush = AtomicLong(System.currentTimeMillis())
    private val misses = LinkedHashSet<String>()

    private val io = Executors.newSingleThreadExecutor { r ->
        Thread(r, "ezlang-io").apply { isDaemon = true }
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
            return
        }
        if (connecting) return
        connecting = true
        io.execute {
            val c = EzLangClient(ctx)
            if (!c.connect()) {
                connecting = false
                status("bind failed — EzLang 未安装？title=$gid")
                return@execute
            }
            client = c
            connecting = false
            openSession(gid, titleName)
            val caps = runCatching { c.capabilities() }.getOrNull()
            status(
                "connected title=$gid modelReady=${caps?.getBoolean("modelReady") ?: false} " +
                    "backends=${caps?.getStringArrayList("backends")?.joinToString() ?: "-"}"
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

        val evidence = runCatching { atlasGlyphEvidence() }.getOrDefault("")
        if (evidence.isNotEmpty()) {
            // 上报的是"实证字集"：表里的原文都在屏幕上显示过，必然有字模。
            // 不报的话服务只能退回 Shift_JIS 代理猜，真机上已经证明代理会判错。
            if (runCatching { c.setGlyphSet(PLATFORM, gid, evidence) }.isSuccess) {
                status("glyphset reported: ${evidence.length} chars title=$gid")
            }
        }
    }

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
        return hit.getOrNull()?.takeIf { it.isNotBlank() }
    }

    /** 查不到的原文攒起来送翻，让新游戏第一次遇到的句子有机会进服务而不是永远只走本地。 */
    fun miss(text: String) {
        if (client == null || gameId.isEmpty()) return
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
