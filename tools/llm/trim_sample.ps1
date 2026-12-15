# 按关键词分层裁剪样本，总量约 150 条
$ErrorActionPreference = 'Stop'
$utf8 = New-Object System.Text.UTF8Encoding($false)
$dir = 'C:\Users\lvron\Projects\AndWellU\tools\llm'
$rows = [IO.File]::ReadAllLines((Join-Path $dir 'sample.tsv'), $utf8) | Where-Object { $_.Trim() }

$keys = @('メイン画面','コック','狩猟船団','加工屋','看板娘','スノーダンバー','ハンター','リオレウス','リオレイア',
          'ボウガン','ウラガンキン','キノコ','プーギー','アイルー','ンバ','ッチャ','ナルガクルガ','ディアブロス',
          'ギルド','村長','案内所','闘技大会','マイセット','セーブデータ','スタミナ','モンスター','クエスト',
          'ジンオウガ','タマゴ','農場','ネコ')
$picked = New-Object 'System.Collections.Generic.List[string]'
$seen = New-Object 'System.Collections.Generic.HashSet[string]'
foreach ($k in $keys) {
    $hits = @($rows | Where-Object { $_.Split("`t")[0].Contains($k) } | Select-Object -First 4)
    foreach ($h in $hits) { if ($seen.Add($h)) { $picked.Add($h) } }
}
# review 全量保留（这些正是被闸门拦下的）
$revPath = Join-Path $env:TEMP 'review.txt'
if (Test-Path $revPath) {
    foreach ($l in [IO.File]::ReadAllLines($revPath, $utf8)) {
        $jp = ($l -split "`t")[0]
        if (-not $jp) { continue }
        $m = $rows | Where-Object { $_.Split("`t")[0] -eq $jp } | Select-Object -First 1
        if ($m -and $seen.Add($m)) { $picked.Add($m) }
    }
}
# 长度分布补样：短句 / 中字 / 长句各若干
$all = @($rows | Where-Object { -not $seen.Contains($_) })
foreach ($bucket in @(,@(1,12) + ,@(13,25) + ,@(26,60))) {
    $lo = $bucket[0]; $hi = $bucket[1]
    $sub = @($all | Where-Object { $len = $_.Split("`t")[0].Length; ($len -ge $lo -and $len -le $hi) } | Get-Random -Count 20 -SetSeed 7)
    foreach ($s in $sub) { if ($seen.Add($s)) { $picked.Add($s) } }
}
"PICKED = $($picked.Count)"
[IO.File]::WriteAllLines((Join-Path $dir 'sample150.tsv'), $picked, $utf8)
foreach ($p in $picked | Select-Object -First 6) { "  " + ($p -replace "`t", '  =>  ') }
