# 途中からの引き継ぎのテスト。起動済みのテストアプリに途中から注入し、引き渡しと取り戻しを記録から判定する。
# 前面は使わない。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'attach'
. "$PSScriptRoot\common.ps1"

function Count-Log($Pattern) { @(Read-Log | Where-Object { $_ -match $Pattern }).Count }
function Wait-Until([scriptblock]$Condition, [int]$Ms = 3000) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) {
        if ($watch.ElapsedMilliseconds -gt $Ms) { return $false }
        Start-Sleep -Milliseconds 25
    }
    $true
}
function Start-App($Name, $Extra) {
    $script:log = Join-Path $logs "$Bits-$Name-app.tsv"
    Remove-Item $script:log -ErrorAction Ignore
    $app = Start-Process "$bin\testapp$Bits.exe" -PassThru -ArgumentList "$Extra --log `"$script:log`""
    $null = $app.Handle
    if (-not (Wait-Until { (Test-Path $script:log) -and (Count-Log "`tLAYOUT`t") } 5000)) { throw 'テストアプリが始まりません' }
    $app
}
function Start-Attach($Name, [int]$ProcessId, [int]$Wait = 5000) {
    $script:out = Join-Path $logs "$Bits-$Name-swanize.txt"
    $run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -ArgumentList "attach $ProcessId --wait $Wait" `
        -RedirectStandardOutput $script:out -RedirectStandardError ($script:out -replace 'swanize\.txt$', 'error.txt')
    $null = $run.Handle
    $run
}
function Wait-Active($Run) {
    Wait-Until { $Run.HasExited -or (Select-String -Quiet $script:out -Pattern "`tACTIVE`t") } 8000 | Out-Null
    -not $Run.HasExited
}
function Get-LastEdit { $e = @(Read-Log | Where-Object { $_ -match "`tEDIT`t" }); if ($e) { ($e[-1] -split "`t")[2] } }
function Get-ErrorText { (Get-Content -Raw ($script:out -replace 'swanize\.txt$', 'error.txt')) }

$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList `
    "--seconds 40 --log `"$logs\$Bits-monitor.tsv`""
$before = Read-Real
# 許可していない対象は、何もせずに断る
$run = Start-Attach 'refuse' $monitor.Id
$run.WaitForExit(5000) | Out-Null
Add-Result '許可していない対象を断る' ($run.ExitCode -eq 1 -and -not $monitor.HasExited) (Get-ErrorText)

# --idleは、入力もタイマーもなくGetMessageの中で待ち続ける状態
$app = Start-App 'attach' '--no-activate --idle --exit-after 38000'
try {
    $l = Read-Layout
    $edit = ($l.edit[0] + 60), ($l.edit[1] + 20)
    $canvas = ($l.canvas[0] + 60), ($l.canvas[1] + 60)
    $typing = @('click') + $edit + 'key', 'end', 'key', 'shift+home', 'text'

    # 1回目: 途中から渡し、操作し、返す
    $run = Start-Attach '1' $app.Id
    Add-Result '起動済みの対象に注入' (Wait-Active $run) (Get-ErrorText)
    Send ($typing + '漢字')
    Add-Result '待機中だった対象に入力が届く' ((Get-LastEdit) -eq '漢字') (Get-LastEdit)
    Add-Result 'アクティブの通知が届く' ((Count-Log 'WM_ACTIVATE to=main\S* w=1 ') -eq 1)
    Send (@('move') + $canvas + 'down', 'left', 'moverel', 20, 20)
    $text = & "$bin\swanize.exe" release 2>&1
    Add-Result 'ボタンが押されたままなら返さない' ($LASTEXITCODE -eq 1 -and -not $run.HasExited) "$text"
    Send 'up', 'left'
    $text = & "$bin\swanize.exe" release 2>&1
    $code = $LASTEXITCODE
    $run.WaitForExit(3000) | Out-Null
    Add-Result '離した後は返せる' ($code -eq 0 -and $run.HasExited -and $run.ExitCode -eq 0) "$text"
    Add-Result '返した後、アクティブでない状態に戻る' (Wait-Until { (Count-Log 'WM_ACTIVATE to=main\S* w=0 ') -eq 1 -and (Count-Log 'WM_KILLFOCUS to=edit|WM_KILLFOCUS to=main') -ge 1 })
    & "$bin\swanize.exe" send @typing 'NG' 2>$null | Out-Null
    Add-Result '返した後の操作は断る' ($LASTEXITCODE -eq 1 -and (Get-LastEdit) -eq '漢字')

    # 2回目: 同じ対象にもう一度。ダイアログを開いたまま返す
    $run = Start-Attach '2' $app.Id
    Add-Result '同じ対象にもう一度渡す' (Wait-Active $run) (Get-ErrorText)
    Send ($typing + '二回目')
    Add-Result '2回目も入力が届く' ((Get-LastEdit) -eq '二回目') (Get-LastEdit)
    Send 'key', 'alt+a', 'key', 'end', 'key', 'up', 'key', 'up', 'key', 'up', 'key', 'up', 'key', 'up', 'key', 'enter'
    $opened = Wait-Until { (Count-Log "ACTION`tdialog") -eq 1 }
    & "$bin\swanize.exe" release 2>&1 | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Add-Result 'ダイアログを開いたまま返す' ($opened -and $run.ExitCode -eq 0)

    # 3回目: 開いているダイアログから引き継ぎ、ドラッグの途中で緊急停止する
    $run = Start-Attach '3' $app.Id
    $null = Wait-Active $run
    Send 'text', 'ok', 'key', 'enter'
    Add-Result '開いていたダイアログを操作して閉じる' ((Count-Log 'RESULT\tdialog=1') -eq 1)
    # 四角の中を押すとドラッグが始まる
    $ends = Count-Log 'DRAG\tbox end'
    $box = ($l.canvas[0] + $l.box[0] + 20), ($l.canvas[1] + $l.box[1] + 20)
    Send (@('move') + $canvas + 'down', 'left', 'moverel', 20, 20)
    & "$bin\swanize.exe" stop | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Add-Result '緊急停止で、途中のドラッグを取り消す' ((Wait-Until { (Count-Log 'WM_CANCELMODE to=canvas') -eq 1 }) -and (Count-Log 'DRAG\tbox end') -eq $ends)

    # 4回目: 制御側が落ちても、対象は素通しに戻り、また渡せる
    $run = Start-Attach '4' $app.Id
    $null = Wait-Active $run
    $n = Count-Log 'WM_ACTIVATE to=main\S* w=0 '
    # 参加した直後の通知の途中で落とすのが、最も漏れやすい
    Stop-Process -Id $run.Id -Force  # 自分が起動した制御側だけ
    Add-Result '制御側が落ちたら、アクティブでない状態に戻る' (Wait-Until { (Count-Log 'WM_ACTIVATE to=main\S* w=0 ') -eq $n + 1 })
    # 通知の途中で止める機会を増やすため、時間を変えて繰り返す
    $bad = 0
    foreach ($ms in 0, 15, 30, 45, 60, 90) {
        $run = Start-Attach 'race' $app.Id 1000
        if (-not (Wait-Active $run)) { $bad++; continue }
        Start-Sleep -Milliseconds $ms
        if ($ms % 2) { & "$bin\swanize.exe" stop | Out-Null } else { Stop-Process -Id $run.Id -Force }
        $run.WaitForExit(3000) | Out-Null
        Start-Sleep -Milliseconds 150
    }
    Add-Result '通知の途中で止めても、すべてまた渡せる' ($bad -eq 0) "失敗 $bad / 6"
    $run = Start-Attach '5' $app.Id
    Add-Result 'その後もう一度渡す' (Wait-Active $run) (Get-ErrorText)
    Send ($typing + '五回目')
    Add-Result '5回目も入力が届く' ((Get-LastEdit) -eq '五回目') (Get-LastEdit)
    Send 'key', 'alt+f4'
    $closed = $app.WaitForExit(3000)
    $run.WaitForExit(3000) | Out-Null
    Add-Result '対象を閉じて終わる' ($closed -and $app.ExitCode -eq 0 -and $run.ExitCode -eq 0) "対象 $($app.ExitCode) swanize $($run.ExitCode)"
} catch { Add-Result 'テストが途中で止まった' $false "$_" }
finally {
    if ($run -and -not $run.HasExited) { & "$bin\swanize.exe" stop | Out-Null }
    if (-not $app.HasExited) { Stop-Process -Id $app.Id }  # 自分が起動したテストアプリだけ
}
$after = Read-Real
if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT)`t" -and $_ -match 'testapp(32|64)\.exe' })
Add-Result '前面を奪わない' ($fg.Count -eq 0) "$($fg.Count) 回"
if ($before.Time -eq $after.Time) {
    Add-Result '本物のカーソルが動かない' ($before.X -eq $after.X -and $before.Y -eq $after.Y)
}
$results | Format-Table -AutoSize -Wrap
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
