# 自動テストをまとめて流す。自作のテストアプリだけを使い、前面は奪わない。途中でテスト用の窓がいくつか開く。
# 同時に操作できる対象は1つだけなので、順番に実行する。
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$jobs = foreach ($t in 'owner', 'input', 'attach', 'targets', 'screenshot', 'busy', 'isolate', 'outside', 'two-places', 'mcp', 'mcp-ask') { foreach ($b in 64, 32) { , @($t, $b) } }
if (Test-Path "$PSScriptRoot\..\bin\Release\wpfapp\wpfapp.exe") { $jobs += , @('wpf', 0); $jobs += , @('wpf-clip', 0) }
else { 'wpfappがないので、WPFのテストは省きます（dotnet build src/wpfapp -c Release で作れます）' }
$bad = 0
foreach ($j in $jobs) {
    $a = if ($j[1]) { '-Bits', $j[1] } else { @() }
    $text = @(& pwsh -NoProfile -File "$PSScriptRoot\$($j[0]).ps1" @a 2>&1 | ForEach-Object { "$_" })
    $code = $LASTEXITCODE
    $known = @($text -match ' 既知の制約 ').Count
    "{0,-12} {1,2}  {2}  合格 {3}{4}" -f $j[0], $(if ($j[1]) { $j[1] } else { 64 }), $(if ($code) { '不合格' } else { 'OK' }), @($text -match ' 合格( |$)').Count, $(if ($known) { "、既知の制約 $known" })
    if ($code) { $bad++; $text -match ' 不合格 ' }
}
if ($bad) { "$bad 件のテストが不合格です。記録はlogs/failedにあります"; exit 1 }
'すべて合格しました'
