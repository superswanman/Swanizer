# 人の操作が、入力とは別の形で届く経路（どの窓でも効くショートカット、ドロップ、カーソルの位置）を、AIの操作中だけ断るか。
# テストアプリが同じ通知を自分で起こす。操作の前後では届き、操作中は届かないのが正しい。前面は使わない。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'outside'
. "$PSScriptRoot\common.ps1"
if (Get-Process swanize, monitor -ErrorAction Ignore) { throw 'swanizeかmonitorがすでに動いています' }
Add-Type -Namespace Swan -Name Freeze -MemberDefinition @'
[DllImport("ntdll.dll")] public static extern int NtSuspendProcess(System.IntPtr h);
[DllImport("ntdll.dll")] public static extern int NtResumeProcess(System.IntPtr h);
'@
Add-Type -Namespace Swan -Name Hit -MemberDefinition @'
[DllImport("user32.dll")] public static extern int GetWindowLongW(System.IntPtr h, int i);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern System.IntPtr FindWindowExW(System.IntPtr p, System.IntPtr a, string c, string t);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(System.IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out R r); public struct R { public int L, T, Ri, B; }
[DllImport("user32.dll")] public static extern bool IsZoomed(System.IntPtr h);
'@
Remove-Item "$logs\$Bits-*" -ErrorAction Ignore
function Wait-Until([scriptblock]$Condition, [int]$Ms = 5000) {
    $w = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) { if ($w.ElapsedMilliseconds -gt $Ms) { return $false }; Start-Sleep -Milliseconds 25 }
    $true
}
# 指定した時間の記録を集め、種類ごとに数える
function Watch-Log([int]$Ms) {
    $skip = @(Read-Log).Count
    Start-Sleep -Milliseconds $Ms
    $new = @(Read-Log | Select-Object -Skip $skip)
    $pos = @($new -match "`tPOS`t")
    [pscustomobject]@{
        Key = @($new -match "`tHOTKEY`t").Count; Files = @($new -match "`tDROPFILES`t").Count; Drop = @($new -match "`tDROP`t").Count
        Open = @($new -match "`tPROBE`t.*enter=1 over=1$").Count; Shut = @($new -match "`tPROBE`t.*enter=0 over=0$").Count
        Pos = $pos.Count; Odd = @($pos | Where-Object { $_ -notmatch 'pos=(\S+) pt=\1 cursor=\1$' }).Count; Last = "$($pos | Select-Object -Last 1)" -replace '.*POS\t'
    }
}
# 外から見て、窓に最大化ボタンがあるという指定（WS_MAXIMIZEBOX）があるか。あると、人が重ねたときに窓の配置の候補が出る
function Get-Main {
    $h = [IntPtr]::Zero; $id = 0u
    while (($h = [Swan.Hit]::FindWindowExW([IntPtr]::Zero, $h, 'SwanTestMain', [NullString]::Value)) -ne [IntPtr]::Zero) { [void][Swan.Hit]::GetWindowThreadProcessId($h, [ref]$id); if ($id -eq $app.Id) { return $h } }
}
function Get-MaxPoint { $r = [Swan.Hit+R]::new(); [void][Swan.Hit]::GetWindowRect((Get-Main), [ref]$r); $r.Ri - 60; $r.T + 16 }
function Has-Max { ([Swan.Hit]::GetWindowLongW((Get-Main), -16) -band 0x10000) -ne 0 }
function Test-Open($Name) {
    Add-Result "${Name}: 最大化ボタンがある" (Has-Max)
    $n = Watch-Log 900
    Add-Result "${Name}: 通知が普段どおり届く" ($n.Key -ge 2 -and $n.Files -ge 2 -and $n.Drop -ge 4 -and $n.Open -ge 2 -and $n.Shut -eq 0) "$n"
}
function Test-Shut($Name) {
    $l = Read-Layout; $x = $l.canvas[0] + 33; $y = $l.canvas[1] + 44
    Send 'move', $x, $y
    Start-Sleep -Milliseconds 100
    Add-Result "${Name}: 外からは最大化ボタンがない" (-not (Has-Max))
    $n = Watch-Log 1500
    Add-Result "${Name}: ショートカットの通知が届かない" ($n.Pos -ge 4 -and $n.Key -eq 0) $n.Key
    Add-Result "${Name}: ファイルのドロップの通知が届かない" ($n.Pos -ge 4 -and $n.Files -eq 0) $n.Files
    Add-Result "${Name}: ドロップを断る" ($n.Shut -ge 4 -and $n.Open -eq 0 -and $n.Drop -eq 0) "断った $($n.Shut) 受けた $($n.Open)"
    Add-Result "${Name}: 位置が仮想のカーソルになる" ($n.Pos -ge 4 -and $n.Odd -eq 0 -and $n.Last -match "^pos=$x,$y ") $n.Last
}
function Start-Swanize($Arguments, $Name) {
    $script:out = "$logs\$Bits-$Name-swanize.txt"
    $p = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput $out -RedirectStandardError "$logs\$Bits-$Name-error.txt" -ArgumentList $Arguments
    $null = $p.Handle
    $null = Wait-Until { $p.HasExited -or ((Test-Path $out) -and (Select-String -Quiet $out -Pattern "`tACTIVE`t")) } 8000
    if ($p.HasExited) { throw "始められません: $(Get-Content -Raw "$logs\$Bits-$Name-error.txt")" }
    $p
}
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 50 --log `"$logs\$Bits-monitor.tsv`""
$run = $app = $null; $frozen = $false
try {
    # 起動済みの対象に、途中から適用する
    $log = "$logs\$Bits-attach-app.tsv"
    $app = Start-Process "$bin\testapp$Bits.exe" -PassThru -ArgumentList "--no-activate --outside --exit-after 40000 --log `"$log`""; $null = $app.Handle
    if (-not (Wait-Until { (Test-Path $log) -and (Select-String -Quiet $log -Pattern "`tOUTSIDE`tdragdrop=00000000 hotkey=1") })) { throw 'テストアプリの準備に失敗しました' }
    Test-Open '注入前'
    $run = Start-Swanize "attach $($app.Id) --wait 8000" 'attach'
    Test-Shut '途中から'
    & "$bin\swanize.exe" release | Out-Null; $null = $run.WaitForExit(5000)
    Test-Open '返した後'
    # 制御側が固まったら、今までどおり素通しに戻る（スリープとは区別する）
    $run = Start-Swanize "attach $($app.Id) --wait 8000" 'again'
    Test-Shut '2回目'
    $null = [Swan.Freeze]::NtSuspendProcess($run.Handle); $frozen = $true
    Start-Sleep -Milliseconds 3400
    Test-Open '制御側が固まった後'
    $null = [Swan.Freeze]::NtResumeProcess($run.Handle); $frozen = $false
    Add-Result '固まっていた制御側が戻っても再開しない' ($run.WaitForExit(5000) -and $run.ExitCode -eq 3) $run.ExitCode
    $null = $app.CloseMainWindow(); Add-Result '対象が異常なく終わる' ($app.WaitForExit(3000) -and $app.ExitCode -eq 0) $app.ExitCode

    # 起動から適用する
    $log = "$logs\$Bits-run-app.tsv"
    $run = Start-Swanize "run `"$bin\testapp$Bits.exe`" --no-activate --outside --replace --exit-after 20000 --log `"$log`"" 'run'
    if (-not (Wait-Until { (Test-Path $log) -and (Select-String -Quiet $log -Pattern "`tOUTSIDE`tdragdrop=00000000 hotkey=1") })) { throw 'テストアプリの準備に失敗しました' }
    $app = Get-Process -Id ([regex]::Match((Get-Content -Raw $log), "START\tpid=(\d+)").Groups[1].Value); $null = $app.Handle
    Test-Shut '起動から'
    $style = "$(@(Read-Log) -match "`tSTYLE`t" | Select-Object -Last 1)" -replace '.*\t'
    Add-Result 'アプリには最大化ボタンがあるように見える' (([Convert]::ToInt64($style, 16) -band 0x10000) -ne 0) $style
    $x, $y = Get-MaxPoint
    Send 'click', $x, $y
    Add-Result 'AIは最大化ボタンを押せる' (Wait-Until { [Swan.Hit]::IsZoomed((Get-Main)) } 2000)
    # 最大化した窓をアプリが置き直そうとしても、普段どおり無視される。操作していないときの結果と同じことを、返した後に見る
    $null = Wait-Until { @(Read-Log) -match "`tPLACE`t" } 2000; Start-Sleep -Milliseconds 700
    $during = @(@(Read-Log) -match "`tPLACE`t" -replace '.*PLACE\t' | Select-Object -Unique)
    & "$bin\swanize.exe" release | Out-Null; $null = $run.WaitForExit(5000)
    $n = @(Read-Log).Count; Start-Sleep -Milliseconds 900
    $usual = @(@(Read-Log | Select-Object -Skip $n) -match "`tPLACE`t" -replace '.*PLACE\t' | Select-Object -Unique)
    Add-Result '最大化した窓の置き直しが、普段と同じ結果になる' ($usual.Count -eq 1 -and "$during" -ceq "$usual") "操作中 $($during -join ' / ') 普段 $($usual -join ' / ')"
    $run = Start-Swanize "attach $($app.Id) --wait 8000" 'zoomed'
    Start-Sleep -Milliseconds 700
    Add-Result '最大化した窓を途中から操作しても、大きさが変わらない' ("$(@(@(Read-Log) -match "`tPLACE`t" -replace '.*PLACE\t' | Select-Object -Last 1))" -ceq "$usual")
    $x, $y = Get-MaxPoint
    Send 'click', $x, $y
    Add-Result 'AIは元の大きさに戻せる' (Wait-Until { -not [Swan.Hit]::IsZoomed((Get-Main)) } 2000)
    & "$bin\swanize.exe" release | Out-Null; $null = $run.WaitForExit(5000)
    Test-Open '起動から、返した後'
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($frozen) { $null = [Swan.Freeze]::NtResumeProcess($run.Handle) }
    if ($run -and -not $run.HasExited) { & "$bin\swanize.exe" stop | Out-Null }
    if ($app -and -not $app.HasExited) { $null = $app.CloseMainWindow(); if (-not $app.WaitForExit(3000)) { Stop-Process -Id $app.Id } }
    if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
}
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match 'testapp(32|64)\.exe' })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
