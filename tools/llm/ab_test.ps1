# Hy-MT3 A/B 对照（官方 prompt 模板版）
# 用法: .\ab_test.ps1 -Model <gguf> [-Work C:\Users\lvron\llmwork] [-Limit N] [-Modes free,gbnf] [-Sample sample150.tsv] [-Tag a]
param(
    [Parameter(Mandatory = $true)][string]$Model,
    [string]$Work = 'C:\Users\lvron\llmwork',
    [int]$Limit = 0,
    [string[]]$Modes = @('free', 'gbnf'),
    [string]$Sample = 'sample150.tsv',
    [string]$Tag = 'a',
    [int]$Threads = 14
)
$ErrorActionPreference = 'Stop'
$utf8 = New-Object System.Text.UTF8Encoding($false)
$exe = Join-Path $Work 'llama\llama-server.exe'
if (-not (Test-Path $exe)) { throw "找不到 $exe" }

# ---------- 闸门：折叠 -> Shift_JIS 可编（与 Kotlin 侧同判据）----------
$sjis = [Text.Encoding]::GetEncoding(932)
function Test-Gate([string]$s) {
    if ([string]::IsNullOrEmpty($s)) { return , @($false, 'EMPTY') }
    $miss = New-Object 'System.Collections.Generic.List[string]'
    foreach ($c in $s.ToCharArray()) {
        if ($c -le [char]0x7F) { continue }
        if ($c -ge [char]0x3041 -and $c -le [char]0x30FA) { continue }
        if ($c -in @([char]0x30FC, [char]0x3001, [char]0x3002, [char]0xFF01, [char]0xFF1F, [char]0x300C, [char]0x300D, [char]0xFF5E)) { continue }
        $b = $sjis.GetBytes([string]$c)
        if ($b.Length -eq 1 -and $b[0] -eq 0x3F) { $miss.Add([string]$c) }
    }
    return , @($miss.Count -eq 0, (($miss | Select-Object -Unique) -join ''))
}
$foldMap = @{}
$foldPath = Join-Path $Work 'fold_jp.txt'
if (Test-Path $foldPath) {
    foreach ($l in [IO.File]::ReadAllLines($foldPath, $utf8)) {
        if (-not $l.Trim() -or $l.StartsWith('#')) { continue }
        $p = $l -split "`t"; if ($p.Count -ge 2 -and $p[0]) { $foldMap[$p[0]] = $p[1] }
    }
}
function Invoke-Fold([string]$s) {
    if (-not $s) { return $s }
    $o = New-Object System.Text.StringBuilder
    foreach ($c in $s.ToCharArray()) {
        $k = [string]$c
        if ($foldMap.ContainsKey($k)) { [void]$o.Append($foldMap[$k][0]) } else { [void]$o.Append($c) }
    }
    return $o.ToString()
}

# ---------- 术语表 ----------
$glossPairs = @()
$gl = Join-Path $Work 'glossary.txt'
if (Test-Path $gl) {
    foreach ($l in [IO.File]::ReadAllLines($gl, $utf8)) {
        $p = $l -split "`t"; if ($p.Count -ge 2 -and $p[0] -and $p[1]) { $glossPairs += , @($p[0], $p[1]) }
    }
}
$allowKanji = [IO.File]::ReadAllText((Join-Path $Work 'allowed_kanji.txt'), $utf8)

# 官方 Terminology 模板：只注入本句命中的术语，省 prefill
function New-Prompt([string]$jp, [bool]$CharHint) {
    $sb = New-Object System.Text.StringBuilder
    $hit = @($glossPairs | Where-Object { $jp.Contains($_[0]) })
    if ($hit.Count) {
        [void]$sb.AppendLine('参考下面的翻译：')
        foreach ($h in $hit) { [void]$sb.AppendLine("$($h[0]) 翻译成 $($h[1])") }
        [void]$sb.AppendLine('')
    }
    if ($CharHint) {
        # 官方 Personalization 模板承载硬约束
        [void]$sb.AppendLine("*【待翻译文本】*")
        [void]$sb.AppendLine($jp)
        [void]$sb.AppendLine('')
        [void]$sb.AppendLine('*【翻译任务】*')
        [void]$sb.AppendLine('1、这是 Wii U《怪物猎人G3》的界面与对话文本，译文须简短、符合中文游戏用语习惯；')
        [void]$sb.AppendLine('2、只能使用下面【可用汉字】列出的汉字，列表之外的汉字一律不得输出，需要时改用同义字重写整句；')
        [void]$sb.AppendLine("【可用汉字】$allowKanji")
        [void]$sb.AppendLine('3、%d、%s、\n 等占位符与控制符必须原样保留，不得增删；')
        [void]$sb.AppendLine('4、猫伴口癖（ンバ、ッチャ～、ニャ 等）用中文语气词表达，禁止音译成拉丁字母；')
        [void]$sb.AppendLine('4、将【待翻译文本】翻译为 中文，只输出译文。')
    } else {
        [void]$sb.AppendLine('将以下文本翻译为 中文，注意只需要输出翻译后的结果，不要额外解释：')
        [void]$sb.AppendLine('要求：%d、%s、\n 等占位符原样保留；ンバ、ッチャ～、ニャ 等口癖用中文语气词表达，禁止音译为拉丁字母；只输出译文。')
        [void]$sb.AppendLine('')
        [void]$sb.AppendLine($jp)
    }
    return $sb.ToString()
}

# ---------- 样本 ----------
$rows = [IO.File]::ReadAllLines((Join-Path $Work $Sample), $utf8) | Where-Object { $_.Trim() }
if ($Limit -gt 0) { $rows = $rows | Select-Object -First $Limit }
"model   = $(Split-Path $Model -Leaf)"
"sample  = $($rows.Count) 行   glossary = $($glossPairs.Count) 条   fold = $($foldMap.Count) 条"

$summary = @()
foreach ($mode in $Modes) {
    "`n========== $Tag/$mode =========="
    $sa = @('-m', $Model, '--port', '18080', '-t', "$Threads", '-tb', "$Threads", '-c', '8192',
            '--temp', '0.7', '--top-p', '0.6', '--top-k', '20', '--repeat-penalty', '1.05',
            '--no-warmup')
    if ($mode -eq 'gbnf') { $sa += @('--grammar-file', (Join-Path $Work 'out_cn.gbnf')) }
    $log = Join-Path $Work "server_${Tag}_${mode}.log"
    $p = Start-Process -FilePath $exe -ArgumentList $sa -RedirectStandardError $log -PassThru -WindowStyle Hidden
    $ok = $false
    for ($i = 0; $i -lt 120; $i++) {
        Start-Sleep -Milliseconds 1500
        try { Invoke-WebRequest 'http://127.0.0.1:18080/health' -TimeoutSec 3 -UseBasicParsing | Out-Null; $ok = $true; break } catch { }
    }
    if (-not $ok) { "启动失败，日志尾："; Get-Content $log -Tail 20 -EA SilentlyContinue; throw 'server start failed' }
    "server up pid=$($p.Id)"

    $out = New-Object 'System.Collections.Generic.List[string]'
    $sw = [Diagnostics.Stopwatch]::StartNew(); $n = 0; $pass = 0; $latin = 0; $ph = 0; $phOk = 0
    foreach ($r in $rows) {
        $p2 = $r -split "`t"
        $jp = $p2[0]; $mlkit = if ($p2.Count -ge 2) { $p2[1] } else { '' }
        $body = @{
            messages    = @(@{ role = 'user'; content = (New-Prompt $jp ($mode -eq 'free')) })
            max_tokens  = 192
            temperature = 0.7; top_p = 0.6; seed = 42
        } | ConvertTo-Json -Depth 6 -Compress
        try {
            $resp = Invoke-RestMethod -Uri 'http://127.0.0.1:18080/v1/chat/completions' -Method Post `
                    -ContentType 'application/json; charset=utf-8' -Body ([Text.Encoding]::UTF8.GetBytes($body)) -TimeoutSec 180
            $cn = (($resp.choices[0].message.content) -replace "[\r\n]+", '').Trim()
        } catch { $cn = "<<ERR $($_.Exception.Message.Split("`n")[0])>>" }
        $folded = Invoke-Fold $cn
        $g = Test-Gate $folded
        if ($g[0]) { $pass++; $flag = 'ok' } else { $flag = "MISS:$($g[1])" }
        if ($cn -match '[A-Za-z]' -and $cn -notmatch '%[dsv]') { $latin++ }
        if ($jp -match '%[dsv]|\{[a-z_]+\}') { $ph++; if ($cn -match '%[dsv]|\{[a-z_]+\}') { $phOk++ } }
        $out += ($jp, $mlkit, $cn, $flag -join "`t")
        $n++
        if ($n % 25 -eq 0) { "  $n/$($rows.Count)  $($sw.Elapsed.TotalSeconds.ToString('0'))s" }
    }
    $sw.Stop()
    [IO.File]::WriteAllLines((Join-Path $Work "mt3_${Tag}_${mode}.tsv"), $out, $utf8)
    Stop-Process -Id $p.Id -Force -EA SilentlyContinue
    Start-Sleep -Seconds 2
    "耗时 $([math]::Round($sw.Elapsed.TotalSeconds,1))s   平均 $([math]::Round($sw.Elapsed.TotalSeconds/$n,2))s/行"
    "闸门通过 $pass/$n = $([math]::Round(100*$pass/$n,1))%"
    "含拉丁乱码 $latin/$n = $([math]::Round(100*$latin/$n,1))%"
    if ($ph) { "占位符保留 $phOk/$ph = $([math]::Round(100*$phOk/$ph,1))%" } else { "占位符样本 0 条" }
    $summary += [pscustomobject]@{ tag = $Tag; mode = $mode; n = $n; gate = [math]::Round(100*$pass/$n, 1); latin = [math]::Round(100*$latin/$n, 1); secPer = [math]::Round($sw.Elapsed.TotalSeconds/$n, 2) }
}

# ---------- ML Kit 基线 ----------
"`n========== $Tag/mlkit(基线) =========="
$bPass = 0; $bLatin = 0; $bn = 0
foreach ($r in $rows) {
    $p2 = $r -split "`t"; $ml = if ($p2.Count -ge 2) { $p2[1] } else { '' }
    if (-not $ml) { continue }
    $bn++; if ((Test-Gate (Invoke-Fold $ml))[0]) { $bPass++ }
    if ($ml -match '[A-Za-z]' -and $ml -notmatch '%[dsv]') { $bLatin++ }
}
if ($bn) { "闸门通过 $bPass/$bn = $([math]::Round(100*$bPass/$bn,1))%   含拉丁乱码 $bLatin = $([math]::Round(100*$bLatin/$bn,1))%" }
$summary += [pscustomobject]@{ tag = $Tag; mode = 'mlkit'; n = $bn; gate = [math]::Round(100*$bPass/$bn, 1); latin = [math]::Round(100*$bLatin/$bn, 1); secPer = 0.05 }
"`n===== SUMMARY ($Tag) ====="
$summary | Format-Table -AutoSize | Out-String -Width 120
