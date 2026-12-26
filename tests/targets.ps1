# 対象の扱いのテスト。対象の限定、複数のスレッドとプロセス、補助プロセス、漏れの安全網を確かめる。
# 前面は使わない。rawmenuだけは、わざと本物のメニューを約0.5秒、手前に表示する。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'targets'
. "$PSScriptRoot\common.ps1"
Remove-Item "$logs\$Bits-*" -ErrorAction Ignore  # 前回の記録を、今回のものと取り違えないようにする

function Wait-Until([scriptblock]$Condition, [int]$Ms = 3000) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) {
        if ($watch.ElapsedMilliseconds -gt $Ms) { return $false }
        Start-Sleep -Milliseconds 25
    }
    $true
}
function Has($Path, $Pattern) { (Test-Path $Path) -and (Select-String -Quiet $Path -Pattern $Pattern) }
function Start-Swanize($Name, $Arguments) {
    $script:out = Join-Path $logs "$Bits-$Name-swanize.txt"
    $run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -ArgumentList $Arguments `
        -RedirectStandardOutput $script:out -RedirectStandardError "$logs\$Bits-$Name-error.txt"
    $null = $run.Handle
    $run
}
function Get-Last($Path, $Kind) {
    $e = @(Get-Content $Path | Where-Object { $_ -match "`t$Kind`t" }); if ($e) { ($e[-1] -split "`t")[2] }
}

$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 70 --log `"$logs\$Bits-monitor.tsv`""

# 1. 対象の限定。注入はせず、判定だけを見る
$expect = [ordered]@{
    "$bin\testapp$Bits.exe" = 'inject'; "$bin\monitor.exe" = 'skip'; "$bin\swanize.exe" = 'refuse'
    'C:\Windows\explorer.exe' = 'refuse'; 'C:\Windows\System32\notepad.exe' = 'refuse'
    'C:\Temp\testapp64.exe' = 'refuse'; "$bin\..\Release\testapp$Bits.exe" = 'refuse'
}
$wrong = @($expect.GetEnumerator() | Where-Object { (& "$bin\swanize.exe" check $_.Key) -ne $_.Value } | ForEach-Object Key)
Add-Result '了承した対象だけを許す' ($wrong.Count -eq 0) ($wrong -join ' ')

# 引数の条件。別の場所に写したswanizeに、試験用の一覧を読ませて判定だけを見る
$place = "$logs\place"; New-Item -ItemType Directory -Force $place | Out-Null
Copy-Item "$bin\swanize.exe" $place
$one = 'C:\Example\One.exe'; $two = 'C:\Example\Two.exe'
@("skip $one | --type=", "inject $one | --user-data-dir=C:\Example\data", "inject $two | C:\Example\Copy") | Set-Content "$place\targets.txt"
$cases = @(@($one, 'x', 'refuse'), @($one, '--user-data-dir=C:\Example\data', 'inject'), @($one, '--type=renderer --user-data-dir=C:\Example\data', 'skip'),
    @($two, '-projectPath C:\Example\Original', 'refuse'), @($two, '-projectPath C:/example/copy', 'inject'))
$wrong = @($cases | Where-Object { (& "$place\swanize.exe" check $_[0] $_[1]) -ne $_[2] } | ForEach-Object { $_[1] })
Add-Result '引数の条件で対象を分ける' ($wrong.Count -eq 0) ($wrong -join ' ')

try {
    # 2. 別のスレッドの窓
    $log = "$logs\$Bits-thread-app.tsv"
    $app = Start-Process "$bin\testapp$Bits.exe" -PassThru -ArgumentList "--no-activate --second-thread --exit-after 12000 --log `"$log`""
    $null = Wait-Until { (Has $log "`tLAYOUT2`t") -and (Has $log "`tLAYOUT`t") } 5000
    $run = Start-Swanize 'thread' "attach $($app.Id) --wait 3000"
    Add-Result '複数スレッドの対象に注入' (Wait-Until { Has $script:out "`tACTIVE`t" } 6000)
    $l = Read-Layout
    $second = [int[]]((Get-Last $log 'LAYOUT2') -replace 'edit=' -split ',')
    # 前面を、元の窓、別スレッドの窓、元の窓の順に移す。窓は一部だけ重なるので、見えている側を押す
    Send 'click', ($l.main[0] + 300), ($l.main[1] + 12)
    Send 'click', ($second[2] - 30), ($second[1] + 12), 'text', '別', 'key', 'a'
    $null = Wait-Until { (Get-Last $log 'EDIT2') -eq '別a' } 1500
    Add-Result '別スレッドの窓に入力' ((Get-Last $log 'EDIT2') -eq '別a') (Get-Last $log 'EDIT2')
    Add-Result '元の窓は、アクティブでなくなる' (Wait-Until { Has $log 'WM_ACTIVATE to=main\S* w=0 ' } 1000)
    Add-Result 'RawInputは登録した側のスレッドに届く' (Wait-Until { Has $log 'RAW\tkeyboard vk=41' } 1000)
    Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'text', '本'
    Add-Result '元の窓に戻って入力' (Wait-Until { (Get-Last $log 'EDIT') -eq '本' } 1500) (Get-Last $log 'EDIT')
    Add-Result '別スレッドの窓は、アクティブでなくなる' (Wait-Until { Has $log 'WM_ACTIVATE to=own\S* w=0 ' } 1000)
    & "$bin\swanize.exe" release | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Add-Result '複数スレッドの対象を返す' ($run.ExitCode -eq 0) (Get-Content -Raw $script:out | Select-String 'STOPPED.*' | ForEach-Object { $_.Matches[0].Value })
    Stop-Process -Id $app.Id -ErrorAction Ignore

    # 3. 子プロセスごと引き継ぐ。子はAIに開かせ、前面を奪わせない
    $log = "$logs\$Bits-family-app.tsv"
    $before = Get-Date
    $app = Start-Process "$bin\testapp$Bits.exe" -PassThru -ArgumentList "--no-activate --exit-after 12000 --log `"$log`""
    $null = Wait-Until { Has $log "`tLAYOUT`t" } 5000
    $run = Start-Swanize 'family1' "attach $($app.Id) --wait 3000"
    $null = Wait-Until { Has $script:out "`tACTIVE`t" } 6000
    Send 'key', 'alt+a', 'key', 'end', 'key', 'up', 'key', 'enter'  # 違うbit数の子プロセス
    $null = Wait-Until { Has $log 'RESULT\tCreateProcess=1' } 5000
    $childPid = [int]([regex]::Match((Get-Last $log 'RESULT'), 'pid=(\d+)').Groups[1].Value)
    $childLog = $null
    $null = Wait-Until {
        $script:childLog = Get-ChildItem "$PSScriptRoot\..\logs" -Filter '*.tsv' | Where-Object { $_.LastWriteTime -ge $before -and (Has $_.FullName "START\tpid=$childPid ") -and (Has $_.FullName "`tLAYOUT`t") } | Select-Object -First 1 -ExpandProperty FullName
        $null -ne $script:childLog } 4000
    & "$bin\swanize.exe" release | Out-Null
    $run.WaitForExit(3000) | Out-Null
    $run = Start-Swanize 'family2' "attach $($app.Id) --wait 3000"
    $null = Wait-Until { $run.HasExited -or (Has $script:out "`tACTIVE`t") } 8000
    Add-Result '子プロセスごと引き継ぐ' (Has $script:out 'ACTIVE.*processes=2') (Get-Content -Raw "$logs\$Bits-family2-error.txt")
    foreach ($case in @(, @('子', $childLog)) + @(, @('親', $log))) {
        $script:log = $case[1]
        $l = Read-Layout
        # 窓は重なっている。見えている右下の一覧（スクロールバーは避ける）を先に押して手前に出し、入力欄を押せるようにする
        Send 'click', ($l.main[2] - 100), ($l.main[3] - 60)
        Send 'click', ($l.edit[0] + 6), ($l.edit[1] + 6), 'text', $case[0]
        $ok = Wait-Until { (Get-Last $case[1] 'EDIT') -eq $case[0] } 1500
        Add-Result "$($case[0])のプロセスに入力" $ok (Get-Last $case[1] 'EDIT')
    }
    & "$bin\swanize.exe" stop | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Stop-Process -Id $app.Id, $childPid -ErrorAction Ignore

    # 4. 補助プロセス。一覧にあれば注入せずに続け、なければ止める
    $run = Start-Swanize 'skip' "run `"$bin\testapp$Bits.exe`" --no-activate --delay 300 --exit-after 1500 --spawn `"$bin\monitor.exe --seconds 1`" --log `"$logs\$Bits-skip-app.tsv`""
    $run.WaitForExit(8000) | Out-Null
    Add-Result '一覧にある補助プロセスは注入せずに続ける' ($run.ExitCode -eq 0 -and (Has $script:out "`tSKIP`tname=monitor.exe")) "終了コード $($run.ExitCode)"
    $run = Start-Swanize 'refuse' "run `"$bin\testapp$Bits.exe`" --no-activate --delay 300 --exit-after 1500 --spawn C:\Windows\System32\hostname.exe --log `"$logs\$Bits-refuse-app.tsv`""
    $run.WaitForExit(8000) | Out-Null
    Add-Result '一覧にない子プロセスでは止める' ($run.ExitCode -eq 3 -and (Has $script:out "`tREFUSED`t") -and -not (Has $script:out 'INJECT.*hostname')) "終了コード $($run.ExitCode)"

    # 最大化。前面にせずに広げ、元の位置に戻せるか。止めた後にWindowsの機能で戻しても同じ位置か
    Add-Type -Namespace Swan -Name Win -MemberDefinition '[DllImport("user32.dll")] public static extern bool ShowWindowAsync(System.IntPtr h, int c); [DllImport("user32.dll")] public static extern bool GetWindowRect(System.IntPtr h, out R r); public struct R { public int L, T, Ri, B; }'
    Add-Type -AssemblyName System.Windows.Forms
    $log = "$logs\$Bits-max-app.tsv"
    $run = Start-Swanize 'max' "run `"$bin\testapp$Bits.exe`" --no-activate --maximize --delay 300 --exit-after 4000 --log `"$log`""
    $null = Wait-Until { (Has $log "`tMAX`t") -and @(Select-String $log -Pattern "`tMAX`t").Count -ge 3 } 4000
    $max = @(Select-String $log -Pattern "`tMAX`t(.*)" | ForEach-Object { $_.Matches[0].Groups[1].Value })
    $rect = $max[0] -replace 'before='
    $area = [Windows.Forms.Screen]::FromPoint([Drawing.Point]::new([int]($rect -split ',')[0] + 50, [int]($rect -split ',')[1] + 50)).WorkingArea
    $want = "zoomed=1 rect=$($area.Left - 8),$($area.Top - 8),$($area.Right + 8),$($area.Bottom + 8)"
    Add-Result '最大化' ($max[1] -eq $want) $max[1]
    Add-Result '元の大きさに戻す' ($max[2] -eq "restored zoomed=0 rect=$rect") $max[2]
    Start-Sleep -Milliseconds 200
    Add-Result '最大化しても続けられる' (-not $run.HasExited)
    & "$bin\swanize.exe" stop | Out-Null
    $run.WaitForExit(3000) | Out-Null
    $app = Get-Process -Id ([regex]::Match((Get-Content -Raw $log), "START\tpid=(\d+)").Groups[1].Value)
    [void][Swan.Win]::ShowWindowAsync($app.MainWindowHandle, 4)  # 4: アクティブにせずに元へ戻す
    Start-Sleep -Milliseconds 400
    $r = [Swan.Win+R]::new(); [void][Swan.Win]::GetWindowRect($app.MainWindowHandle, [ref]$r)
    Add-Result '停止した後も、元の大きさに戻せる' ("$($r.L),$($r.T),$($r.Ri),$($r.B)" -eq $rect) "$($r.L),$($r.T),$($r.Ri),$($r.B)"
    $app | Stop-Process

    # RawInputを、別のスレッドでまとめて読むアプリ
    $log = "$logs\$Bits-rawbuf-app.tsv"
    $run = Start-Swanize 'rawbuf' "run `"$bin\testapp$Bits.exe`" --no-activate --rawbuffer --exit-after 5000 --log `"$log`""
    $null = Wait-Until { (Has $log "`tRAWBUF`tready") -and (Has $log "`tLAYOUT`t") } 4000
    $l = Read-Layout
    Send 'move', ($l.canvas[0] + 200), ($l.canvas[1] + 200)
    $null = Wait-Until { Has $log 'RAWBUF\tmouse' } 1000
    $sum = [int[]](([regex]::Match((Get-Last $log 'RAWBUF'), 'sum=(\S+)').Groups[1].Value) -split ',')
    Send 'down', 'right', 'moverel', '10', '5', 'moverel', '10', '5', 'moverel', '10', '5', 'up', 'right', 'key', 'w'
    Add-Result 'まとめ読みのRawInput（キー）' (Wait-Until { Has $log 'RAWBUF\tkey vk=57 flags=1' } 1000)
    $want = "sum=$($sum[0] + 30),$($sum[1] + 15)"
    Add-Result 'まとめ読みのRawInput（相対移動）' ((Get-Last $log 'RAWBUF') -notmatch 'error' -and (Has $log "RAWBUF\tmouse buttons=8 $want ")) $want
    Add-Result 'まとめ読みでも止まらない' (-not $run.HasExited)
    & "$bin\swanize.exe" stop | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Stop-Process -Id ([regex]::Match((Get-Content -Raw $log), "START\tpid=(\d+)").Groups[1].Value) -ErrorAction Ignore

    # DragDetect。右、動かさない左、Esc、動かした左の順に、本物と同じ答えになるか
    $log = "$logs\$Bits-drag-app.tsv"
    $run = Start-Swanize 'drag' "run `"$bin\testapp$Bits.exe`" --no-activate --dragdetect --exit-after 6000 --log `"$log`""
    $null = Wait-Until { Has $log "`tLAYOUT`t" } 4000
    $l = Read-Layout
    $at = ($l.canvas[0] + 200), ($l.canvas[1] + 200)
    Send (@('rclick') + $at + 'rclick' + $at + 'click' + $at)
    Send 'down', 'left', 'wait', '100', 'key', 'esc', 'up', 'left'
    Send 'down', 'left', 'moverel', '1', '0', 'wait', '100', 'moverel', '20', '0', 'up', 'left', 'key', 'w'
    $null = Wait-Until { @(Select-String $log -Pattern "`tDRAGDETECT`t").Count -ge 5 } 1500
    $got = @(Select-String $log -Pattern "`tDRAGDETECT`t(.*)" | ForEach-Object { $_.Matches[0].Groups[1].Value }) -join ' / '
    Add-Result 'DragDetectの答え' ($got -eq 'right=0 / right=0 / left=0 capture=0 / left=0 capture=0 / left=1 capture=0') $got
    Add-Result 'DragDetectの後も入力が届く' (Wait-Until { Has $log 'QUEUE\tWM_KEYDOWN .*w=57' } 1000)
    Add-Result 'DragDetectで止まらない' (-not $run.HasExited)
    # 判定の途中で止めても、対象が固まらない
    Send 'down', 'left'
    & "$bin\swanize.exe" stop | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Add-Result 'DragDetectの途中で止めても対象は動く' (Wait-Until { (@(Select-String $log -Pattern "`tDRAGDETECT`t").Count -eq 6) -and (Has $log "`tEXIT`t--exit-after") } 7000)

    # OLEのドラッグ&ドロップは、人のアプリに落としうるので、始める前に止める
    $log = "$logs\$Bits-ole-app.tsv"
    $run = Start-Swanize 'ole' "run `"$bin\testapp$Bits.exe`" --no-activate --dragdrop --exit-after 2500 --log `"$log`""
    $null = Wait-Until { Has $log "`tLAYOUT`t" } 4000
    $l = Read-Layout
    & "$bin\swanize.exe" send move ($l.canvas[0] + 200) ($l.canvas[1] + 200) down left 2>&1 | Out-Null
    $run.WaitForExit(3000) | Out-Null
    Add-Result 'ドラッグ&ドロップは始める前に止める' ($run.ExitCode -eq 3 -and (Has $script:out 'STOPPED.*DoDragDrop') -and (Has $log 'DRAGDROP\thr=00040101 effect=0')) (Get-Last $script:out 'STOPPED')
    Add-Result '止めた後も対象は動く' (Wait-Until { Has $log "`tEXIT`t--exit-after" } 4000)

    # コンソールの窓。別のプロセスが作るため、前面に出ようとした記録（EVENT_MISMATCHも含む）がないことを見る
    foreach ($how in 'alloc', 'child') {
        $log = "$logs\$Bits-console-$how-app.tsv"
        $seen = @(Get-Content "$logs\$Bits-monitor.tsv").Count  # 前から前面にある、人の端末は数えない
        $run = Start-Swanize "console-$how" "run `"$bin\testapp$Bits.exe`" --no-activate --console $how --delay 300 --exit-after 2000 --log `"$log`""
        $run.WaitForExit(8000) | Out-Null
        $made = (Has $log "CONSOLE\t$how=1$(if ($how -eq 'alloc') { ' visible=1' })")
        $tried = @(Get-Content "$logs\$Bits-monitor.tsv" | Select-Object -Skip $seen | Select-String 'ConsoleWindowClass|CASCADIA_HOSTING')
        Add-Result "コンソールの窓（$how）が前面に出ようとしない" ($made -and $run.ExitCode -eq 0 -and $tried.Count -eq 0) "作成=$made 終了コード=$($run.ExitCode) 記録=$($tried.Count)"
    }

    # 5. わざと漏れを作り、制御側が見つけて止めるか
    $log = "$logs\$Bits-raw-app.tsv"
    $run = Start-Swanize 'raw' "run `"$bin\testapp$Bits.exe`" --no-activate --delay 300 --exit-after 1800 --rawmenu --log `"$log`""
    $run.WaitForExit(8000) | Out-Null
    Add-Result '本物のメニューが始まったら止める' ($run.ExitCode -eq 3 -and (Has $script:out 'STOPPED.*本物のメニュー')) (Get-Last $script:out 'STOPPED')
    Add-Result '止めた後も対象は動き続ける' (Wait-Until { Has $log "`tEXIT`t--exit-after" } 4000)
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($run -and -not $run.HasExited) { & "$bin\swanize.exe" stop | Out-Null }
    foreach ($id in $app.Id, $childPid) { if ($id) { Get-Process -Id $id -ErrorAction Ignore | Where-Object ProcessName -Match '^testapp' | Stop-Process } }
    if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
}
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT)`t" -and $_ -match 'testapp(32|64)\.exe' })
Add-Result '前面を奪わない' ($fg.Count -eq 0) "$($fg.Count) 回"
$results | Format-Table -AutoSize -Wrap
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
