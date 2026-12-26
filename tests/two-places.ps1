# 別の場所に置いた版を、同じ対象に重ねて注入しないことを確かめる。テストアプリだけを使う。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'two-places'
. "$PSScriptRoot\common.ps1"
$other = "$logs\place\bin\Release"; New-Item -ItemType Directory -Force $other | Out-Null
Copy-Item "$bin\swanize.exe", "$bin\swaninject32.exe", "$bin\swanhook64.dll", "$bin\swanhook32.dll" $other
"inject $bin\testapp$Bits.exe" | Set-Content "$other\targets.txt"
function Start-Attach($Dir, $Id, $Name) {
    $run = Start-Process "$Dir\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput "$logs\$Bits-$Name.txt" -RedirectStandardError "$logs\$Bits-$Name-error.txt" -ArgumentList "attach $Id"
    $null = $run.Handle
    for ($i = 0; $i -lt 50 -and -not $run.HasExited -and "$(Get-Content -Raw "$logs\$Bits-$Name.txt")" -notmatch "`tACTIVE`t"; $i++) { Start-Sleep -Milliseconds 100 }
    $run
}
$app = Start-Process "$bin\testapp$Bits.exe" -PassThru -WindowStyle Hidden -ArgumentList "--no-activate --exit-after 30000 --log `"$logs\$Bits-app.tsv`""
try {
    Start-Sleep -Milliseconds 1000
    $a = Start-Attach $bin $app.Id 'first'
    Add-Result '1つ目の場所の版は始められる' (-not $a.HasExited)
    & "$other\swanize.exe" stop | Out-Null
    Add-Result '別の場所の版からも緊急停止できる' ($a.WaitForExit(5000))
    $b = Start-Attach $other $app.Id 'second'
    $null = $b.WaitForExit(5000)
    $text = "$(Get-Content -Raw "$logs\$Bits-second.txt")"
    Add-Result '別の場所の版は、理由を示して断る' ($b.HasExited -and $b.ExitCode -ne 0 -and ($text -match '別の場所のDLL' -or $text -match 'swaninject32')) (($text -split "`n" -match 'ERROR') -join ' ')
    $app.Refresh()
    Add-Result '対象は残り、DLLは1つだけ' (-not $app.HasExited -and @(Get-Process -Id $app.Id -Module -ErrorAction Ignore | Where-Object ModuleName -Match swanhook).Count -le 1)
    $c = Start-Attach $bin $app.Id 'third'
    Add-Result '元の版では、もう一度始められる' (-not $c.HasExited)
    & "$bin\swanize.exe" stop | Out-Null; $null = $c.WaitForExit(5000)
} finally { if (-not $app.HasExited) { $null = $app.CloseMainWindow(); $null = $app.WaitForExit(5000) } }
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
Save-Failure
