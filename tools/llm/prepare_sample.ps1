# 从 MH3G 语料构造 A/B 对照样本 + 图集可渲染字符白名单
$ErrorActionPreference = 'Stop'
$dir  = 'C:\Users\lvron\Projects\AndWellU\tools\llm'
$corpusPath = Join-Path $env:TEMP 'corpus.txt'
$reviewPath = Join-Path $env:TEMP 'review.txt'
$foldPath = 'C:\Users\lvron\Projects\AndWellU\app\src\main\assets\translate\fold_jp.txt'
$utf8 = New-Object System.Text.UTF8Encoding($false)

# ---------- 1. 读语料 ----------
$corpus = @()
foreach ($l in [IO.File]::ReadAllLines($corpusPath, $utf8)) {
    if (-not $l.Trim()) { continue }
    $p = $l -split "`t"
    if ($p.Count -ge 2) { $corpus += , @($p[0], $p[1]) } else { $corpus += , @($p[0], '') }
}
"corpus rows = $($corpus.Count)"

# ---------- 2. 屏幕上真实用过的字符集（= 图集一定画得出的实证集合）----------
$sjis = [Text.Encoding]::GetEncoding(932)
function Test-Sjis([char]$c) {
    $b = $sjis.GetBytes([string]$c)
    return -not ($b.Length -eq 1 -and $b[0] -eq 0x3F)
}
$jpChars = New-Object 'System.Collections.Generic.HashSet[char]'
foreach ($r in $corpus) { foreach ($c in $r[0].ToCharArray()) { [void]$jpChars.Add($c) } }
$jpKanji = @($jpChars | Where-Object { $_ -ge [char]0x4E00 -and $_ -le [char]0x9FFF } | Sort-Object)
"原文汉字数 = $($jpKanji.Count)   其中 JIS 可编 = $(@($jpKanji | Where-Object { Test-Sjis $_ }).Count)"

# 折叠表目标字并入
$foldTargets = @()
foreach ($l in [IO.File]::ReadAllLines($foldPath, $utf8)) {
    if (-not $l.Trim() -or $l.StartsWith('#')) { continue }
    $p = $l -split "`t"
    if ($p.Count -ge 2) { $foldTargets += , @($p[0], $p[1]) }
}
$foldChars = @($foldTargets | ForEach-Object { $_[$_.Length-1] } | ForEach-Object { [string]$_ } | ForEach-Object { $_.ToCharArray() })
$foldExtra = @($foldChars | Where-Object { -not $jpChars.Contains($_) })
"折叠表目标新增字 = $($foldExtra.Count)"

# ---------- 3. 大陆专用、图集里不该出现的字（黑名单，双保险）----------
$ban = @('你','您','们','吗','吧','呢','啦','呗','咱','啥','这','那','没','么','样','儿','妈','姐','哥','门','长','阳','电','车','马','鸟','鱼','麦','黄','黑','白') |
       Where-Object { -not $jpChars.Contains($_) }
# 只黑名单"不在游戏用字集里"的，避免误伤（如 白/黑/长 游戏自己就在用）
"黑名单（不在图集用字集内的简体专用字）= $(@($ban).Count) : $(($ban) -join '')"

# ---------- 4. 白名单 = 游戏实证汉字 ∪ 折叠目标字 ----------
$allowSet = New-Object 'System.Collections.Generic.HashSet[char]'
foreach ($c in $jpKanji) { [void]$allowSet.Add($c) }
foreach ($c in $foldChars) { if ((Test-Sjis $c) -and $ban -notcontains $c) { [void]$allowSet.Add($c) } }
$allowKanji = @($allowSet | Sort-Object)
"白名单汉字 = $($allowKanji.Count)"
[IO.File]::WriteAllText((Join-Path $dir 'allowed_kanji.txt'), ($allowKanji -join ''), $utf8)

# ---------- 5. 样本：已知错译 + review + 高频专名 + 随机 ----------
$keys = @('メイン画面','コック','狩猟船団','加工屋','看板娘','スノーダンバー','ハンター','リオレウス','リオレイア',
          'ボウガン','ウラガンキン','キノコ','プーギー','アイルー','ンバ','ッチャ','ナルガクルガ','ディアブロス',
          'ギルド','村長','案内所','闘技大会','マイセット','セーブデータ','スタミナ','モンスター','クエスト',
          'ジンオウガ','タマゴ','農場','狩猟','竜','ネコ','イカ','魚群','帆船')
$sample = New-Object 'System.Collections.Generic.List[string]'
$seen = New-Object 'System.Collections.Generic.HashSet[string]'
foreach ($r in $corpus) {
    if ($seen.Contains($r[0])) { continue }
    $hit = $false
    foreach ($k in $keys) { if ($r[0].Contains($k)) { $hit = $true; break } }
    if ($hit) { $seen.Add($r[0]) | Out-Null; $sample.Add(($r -join "`t")) }
}
"命中专名/已知错译样本 = $($sample.Count)"

# review.txt 的原文并入
if (Test-Path $reviewPath) {
    foreach ($l in [IO.File]::ReadAllLines($reviewPath, $utf8)) {
        $p = $l -split "`t"
        if ($p.Count -ge 1 -and $p[0] -and -not $seen.Contains($p[0])) {
            $seen.Add($p[0]) | Out-Null
            $m = $corpus | Where-Object { $_[0] -eq $p[0] } | Select-Object -First 1
            $cn = if ($m) { $m[1] } else { '' }
            $sample.Add("$($p[0])`t$cn")
        }
    }
}
"含 review 后 = $($sample.Count)"

# 随机 40 行补常规语境
$rnd = New-Object System.Random(20261215)
$idx = 0..($corpus.Count-1) | Get-Random -Count 60 -SetSeed 20261215
foreach ($i in $idx) {
    $r = $corpus[$i]
    if (-not $seen.Contains($r[0]) -and $r[0].Length -ge 6) { $seen.Add($r[0]) | Out-Null; $sample.Add(($r -join "`t")) }
}
"最终样本 = $($sample.Count)"
[IO.File]::WriteAllLines((Join-Path $dir 'sample.tsv'), $sample, $utf8)

# ---------- 6. GBNF：把输出锁进白名单 ----------
# root ::= (hanzi|kana|ascii|punct)+ ; 逐字符交替，llama.cpp 在 token 层面等价于 token 白名单
$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine('root ::= piece+')
[void]$sb.AppendLine('piece ::= hanzi | hiragana | katakana | digit | alpha | punct | space')
$grp = {
    param($list)
    $quoted = $list | ForEach-Object { '"' + $_ + '"' }
    ($quoted -join ' | ')
}
[void]$sb.AppendLine("hanzi ::= $( & $grp @($allowKanji) )")
$kana = 0x3041..0x3096 | ForEach-Object { [char]$_ }
[void]$sb.AppendLine("hiragana ::= $( & $grp @($kana) )")
$ka = 0x30A1..0x30FA + 0x30FC | ForEach-Object { [char]$_ }
[void]$sb.AppendLine("katakana ::= $( & $grp @($ka) )")
$dg = '0123456789'.ToCharArray()
[void]$sb.AppendLine("digit ::= $( & $grp @($dg) )")
$az = ('a'..'z') + ('A'..'Z')
[void]$sb.AppendLine("alpha ::= $( & $grp @($az) )")
# 允许 %d 这类占位符所需符号
$pc = '、。，：；！？・「」『』（）…ー~%*+/[]{}#$&<>=_-()0123456789'.ToCharArray() + @(' ','"',"'",'|','．','｢','｣','｡','ﾞ','ﾟ','゜','〜')
[void]$sb.AppendLine("punct ::= $( & $grp @($pc) )")
[void]$sb.AppendLine('space ::= " " | "\n"')
[IO.File]::WriteAllText((Join-Path $dir 'out_cn.gbnf'), $sb.ToString(), $utf8)
"GBNF 字节数 = $((Get-Item (Join-Path $dir 'out_cn.gbnf')).Length)"
