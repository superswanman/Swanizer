# 仮想入力のテスト。テストアプリに注入し、swanize sendの操作が矛盾なく届くかを記録から判定する。
# テストアプリは作業中の窓の後ろに出る。前面も本物のカーソルも動かないのが正しい。
# -Typingは、人が保持役の入力欄に文字を打ち続ける間に、対象を操作し続ける。保持役は前面に出る。
param([ValidateSet(64, 32)][int]$Bits = 64, [switch]$Typing)
$ErrorActionPreference = 'Stop'
$stage = 'input'
. "$PSScriptRoot\common.ps1"

function Start-Target($Name, $Extra) {
    $script:log = Join-Path $logs "$Bits-$Name-app.tsv"
    $script:base = Join-Path $logs "$Bits-$Name"
    Remove-Item $script:log -ErrorAction Ignore
    $run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput "$script:base-swanize.txt" -RedirectStandardError "$script:base-error.txt" `
        -ArgumentList "run `"$bin\testapp$Bits.exe`" --no-activate --log `"$script:log`" $Extra"
    $null = $run.Handle
    for ($i = 0; $i -lt 50; $i++) {
        Start-Sleep -Milliseconds 100
        if ((Test-Path $script:log) -and (Select-String -Quiet $script:log -Pattern "`tLAYOUT`t")) { return $run }
    }
    throw "テストアプリが始まりません: $(Get-Content -Raw "$script:base-error.txt")"
}
if ($Typing) {
    $seconds = 25
    $holder = Start-Process "$bin\testapp64.exe" -PassThru -ArgumentList `
        "--holder --exit-after $(($seconds + 9) * 1000) --log `"$logs\typing-$Bits-holder.tsv`""
    $monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList `
        "--seconds $($seconds + 6) --log `"$logs\typing-$Bits-monitor.tsv`""
    Write-Host '開いたテストアプリの入力欄をクリックし、閉じるまで半角の文字を打ち続けてください。'
    Start-Sleep -Seconds 5
    $run = Start-Target 'typing' "--exit-after $(($seconds + 8) * 1000)"
    $l = Read-Layout
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $rounds = 0
    $look = @('move', ($l.canvas[0] + 250), ($l.canvas[1] + 200), 'down', 'right')
    1..40 | ForEach-Object { $look += 'moverel', 20, -7 }; $look += 'up', 'right'
    while ($watch.Elapsed.TotalSeconds -lt $seconds -and -not $run.HasExited) {
        Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'key', 'end', 'key', 'shift+home', 'text', '漢字'
        Send $look
        Send 'key', 'alt', 'key', 'down', 'key', 'end', 'key', 'up', 'key', 'up', 'key', 'up', 'key', 'enter'
        Send 'key', 'down', 'key', 'down', 'key', 'right', 'key', 'enter'
        $rounds++
    }
    Send 'key', 'alt+f4'
    $run.WaitForExit(10000) | Out-Null
    $monitor.WaitForExit(20000) | Out-Null
    $holder.WaitForExit(20000) | Out-Null
    $t = Read-Log
    $h = Get-Content "$logs\typing-$Bits-holder.tsv"
    $edits = @($t -match "`tEDIT`t" | ForEach-Object { ($_ -split "`t")[2] })
    $on = $false; $rx = 0; $ry = 0
    foreach ($line in $t) {
        if ($line -match 'look start') { $on = $true }
        if ($line -match 'look end') { $on = $false }
        if ($on -and $line -match 'RAW\tmouse .*dx=(-?\d+) dy=(-?\d+)') { $rx += [int]$Matches[1]; $ry += [int]$Matches[2] }
    }
    $keys = @($t -match 'QUEUE\tWM_KEYDOWN').Count
    $menus = @($t | Where-Object { $_ -match "RESULT`tTrackPopupMenu=[1-9]" }).Count
    $stolen = @(Get-Content "$logs\typing-$Bits-monitor.tsv" | Where-Object {
            $_ -match "`t(POLL|EVENT)`t" -and $_ -match 'testapp(32|64)\.exe' -and $_ -notmatch "pid=$($holder.Id) " })
    [pscustomobject]@{
        '人の入力欄に届いた文字数' = @($h -match 'WM_CHAR to=edit').Count
        '人の側に混ざったAIの文字' = @($h -match "`tEDIT`t.*[漢字]").Count
        '対象に混ざった人の文字' = @($edits | Where-Object { $_ -notmatch '^[漢字]*$' }).Count
        '対象のキー（実際／予定）' = "$keys / $($rounds * 5)"
        '対象のRawInput（実際／予定）' = "$rx,$ry / $($rounds * 800),$($rounds * -280)"
        '対象のメニュー（実際／予定）' = "$menus / $rounds"
        '前面を奪われた回数' = $stolen.Count
        '手前に重なった記録' = @($h -match "`tCOVERED`t").Count
        '失敗した送信' = $results.Count
        '終了コード' = $run.ExitCode
    } | Format-List
    $results | Format-Table -AutoSize -Wrap
    return
}

$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList `
    "--seconds 25 --log `"$logs\$Bits-monitor.tsv`""
$before = Read-Real

# 1. マウスとキーボード
$run = Start-Target 'input' '--exit-after 15000'
$l = Read-Layout
$bx = [int](($l.button[0] + $l.button[2]) / 2); $by = [int](($l.button[1] + $l.button[3]) / 2)
Send 'click', $bx, $by
Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'key', 'a', 'key', 'shift+b', 'text', 'c漢字'
# 標準のEDITはCtrl+Aに対応していないので、届いたことだけを見る。選択はShift+Homeで確かめる
Send 'key', 'ctrl+a', 'key', 'end', 'key', 'shift+home', 'text', 'xyz', 'key', 'backspace'
$x = $l.canvas[0] + 60; $y = $l.canvas[1] + 60
Send 'move', $x, $y, 'down', 'left', 'moverel', 30, 10, 'moverel', 40, 20, 'up', 'left'
Send 'move', ($l.canvas[0] + 250), ($l.canvas[1] + 200), 'wheel', 2, 'wheel', -5
$look = @('down', 'right'); 1..40 | ForEach-Object { $look += 'moverel', 20, -7 }; $look += 'up', 'right'
Send $look
Send 'move', ($l.main[0] + 300), ($l.main[1] + 12), 'down', 'left', 'moverel', 25, 15, 'moverel', 25, 15, 'up', 'left'
$moved = Read-Layout
Send 'key', 'alt+f4'  # 閉じる操作の確認を兼ねる
$run.WaitForExit(15000) | Out-Null
$t = Read-Log
$edits = @($t | Where-Object { $_ -match "`tEDIT`t" } | ForEach-Object { ($_ -split "`t")[2] })
Add-Result 'ボタンのクリック' (@($t -match 'button clicked').Count -eq 1)
Add-Result '文字とShift、日本語' ($edits -contains 'aBc漢字') ($edits -join ' / ')
Add-Result 'Ctrl+Aが制御文字として届く' (@($t -match 'WM_CHAR to=edit\S* w=1 ').Count -eq 1)
Add-Result 'Shift+Homeで選択して置き換え、Backspace' ($edits.Count -and $edits[-1] -eq 'xy') $(if ($edits) { $edits[-1] })
$drag = @($t -match 'DRAG\tbox end')
Add-Result '左ドラッグ' ($drag.Count -eq 1 -and $drag[0] -match 'left=110 top=70') "$drag"
$wheel = 0; $t | Where-Object { $_ -match 'WM_MOUSEWHEEL to=canvas\S* w=([0-9A-F]+)' } | ForEach-Object {
    $null = $_ -match ' w=([0-9A-F]+)'; $v = [Convert]::ToInt64($Matches[1], 16) -shr 16 -band 0xFFFF
    $wheel += $(if ($v -ge 0x8000) { $v - 0x10000 } else { $v }) }
Add-Result 'ホイール' ($wheel -eq -360) "合計 $wheel"
$end = @($t -match 'DRAG\tlook end')
Add-Result '視点操作（カーソルを戻し続ける）' ($end.Count -eq 1 -and $end[0] -match 'yaw=800 pitch=-280') "$end"
$on = $false; $rx = 0; $ry = 0
foreach ($line in $t) {
    if ($line -match 'look start') { $on = $true }
    if ($line -match 'look end') { $on = $false }
    if ($line -match 'RAW\tmouse flags=(\S+) .*dx=(-?\d+) dy=(-?\d+)' -and $on) { $rx += [int]$Matches[2]; $ry += [int]$Matches[3] }
}
Add-Result 'RawInputの相対移動' ($rx -eq 800 -and $ry -eq -280) "合計 $rx,$ry"
Add-Result 'タイトルバーで窓を移動' ($moved.main[0] -eq $l.main[0] + 50 -and $moved.main[1] -eq $l.main[1] + 30) "$($l.main) → $($moved.main)"
# vk=E7（VK_PACKET）は文字を直接送るもので、キー状態を持たない
$bad = @($t | Where-Object { $_ -notmatch 'vk=E7' -and $_ -match 'QUEUE\tWM_(\w+DOWN|\w+UP) .*keystate=(\d)' -and
        (($Matches[1] -like '*DOWN') -ne ($Matches[2] -eq '1')) })
Add-Result 'メッセージとキー状態の一致' ($bad.Count -eq 0) "不一致 $($bad.Count)"
$keys = @($t -match 'QUEUE\tWM_KEYDOWN').Count
Add-Result '送ったキーだけが届く' ($keys -eq 15) "$keys 件（予定15）"
Add-Result 'Alt+F4で閉じる' (@($t -match 'SENT\tWM_CLOSE').Count -eq 1 -and @($t -match "`tEXIT`t--exit-after").Count -eq 0)
Add-Result '終了コード' ($run.ExitCode -eq 0) $run.ExitCode

# 2. モーダルダイアログ（標準の待機ループ）
$run = Start-Target 'dialog' '--action dialog --delay 300 --exit-after 2500'
Start-Sleep -Milliseconds 700
Send 'text', 'ok', 'key', 'enter'
$run.WaitForExit(10000) | Out-Null
$t = Read-Log
Add-Result 'ダイアログに入力してEnterで閉じる' (@($t -match 'RESULT\tdialog=1').Count -eq 1)
$state = @($t -match "STATE`tforeground=")
Add-Result '閉じた後、本体に戻る' ($state.Count -and $state[-1] -match 'foreground=main') $(if ($state) { ($state[-1] -split "`t")[2] })
Add-Result '終了コード（ダイアログ）' ($run.ExitCode -eq 0) $run.ExitCode

# 3. メニュー（置き換えたもの）。項目の位置は、テストアプリが記録した窓の大きさから求める
function Read-Menu([int]$Items) {
    for ($i = 0; $i -lt 20; $i++) {
        $line = (Select-String $script:log -Pattern "`tMENU`t" | Select-Object -Last 1).Line
        if ($line -match 'hwnd=(\w+) class=(\w+) items=(\d+) rect=(-?\d+),(-?\d+),(-?\d+),(-?\d+)' -and [int]$Matches[3] -eq $Items) {
            return [pscustomobject]@{ Hwnd = [IntPtr][Convert]::ToInt64($Matches[1], 16); Class = $Matches[2]; Items = $Items
                L = [int]$Matches[4]; T = [int]$Matches[5]; R = [int]$Matches[6]; B = [int]$Matches[7] }
        }
        Start-Sleep -Milliseconds 25
    }
    throw "項目数${Items}のメニューが開きません: $line"
}
function Get-ItemPoint($Menu, [int]$Index) {
    [int](($Menu.L + $Menu.R) / 2)
    [int]($Menu.T + 3 + ($Index + 0.5) * ($Menu.B - $Menu.T - 6) / $Menu.Items)
}
function Save-Window($Menu, $Path) {
    Add-Type -AssemblyName System.Drawing
    $bitmap = [Drawing.Bitmap]::new($Menu.R - $Menu.L, $Menu.B - $Menu.T)
    $g = [Drawing.Graphics]::FromImage($bitmap); $dc = $g.GetHdc()
    [void][Swan.Native]::PrintWindow($Menu.Hwnd, $dc, 2)
    $g.ReleaseHdc($dc); $bitmap.Save($Path); $g.Dispose(); $bitmap.Dispose()
}
function Get-Result($Pattern) { @(Read-Log | Where-Object { $_ -match "RESULT`t$Pattern" }) }
$run = Start-Target 'menu' '--exit-after 10000'
try {
    $l = Read-Layout
    $bar = [int](($l.bar[0] + $l.bar[2]) / 2), [int](($l.bar[1] + $l.bar[3]) / 2)
    Send (@('click') + $bar)
    $menu = Read-Menu 14
    Send (@('move') + (Get-ItemPoint $menu 1))
    Save-Window $menu "$logs\$Bits-menu.png"
    Send (@('click') + (Get-ItemPoint $menu 1))
    Add-Result 'メニューバーをマウスで操作' ((Get-Result 'bringtop=').Count -eq 1) $menu.Class
    Send 'key', 'alt+a', 'key', 'down', 'key', 'down', 'key', 'enter'
    Add-Result 'Alt+文字と矢印、Enterで操作' ((Get-Result 'postop=').Count -eq 1)
    # 標準の入力欄は内部から標準処理を呼ぶため、そこにフォーカスがある場合も確かめる
    Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'key', 'alt+a', 'key', 'enter'
    Add-Result '入力欄からAlt+文字' ((Get-Result 'foreground=').Count -eq 1)
    Send 'key', 'alt', 'key', 'esc'
    # Altだけでメニューバーに移り、下から4番目のTrackPopupMenuを選ぶ
    $open = 'key', 'alt', 'key', 'down', 'key', 'end', 'key', 'up', 'key', 'up', 'key', 'up', 'key', 'enter'
    Send $open
    $menu = Read-Menu 2
    Send 'key', 'down', 'key', 'down', 'key', 'right', 'key', 'enter'
    $sub = @(Get-Result 'TrackPopupMenu=')
    Add-Result '下位メニューをキーで選ぶ' ($sub.Count -eq 1 -and $sub[0] -notmatch '=0$') "$sub"
    Send $open
    $menu = Read-Menu 2
    Send (@('move') + (Get-ItemPoint $menu 1))
    $child = Read-Menu 1
    Send (@('click') + (Get-ItemPoint $child 0))
    $sub = @(Get-Result 'TrackPopupMenu=')
    Add-Result '下位メニューをマウスで選ぶ' ($sub.Count -eq 2 -and $sub[1] -notmatch '=0$') "$($sub[-1])"
    Send $open; Send 'key', 'esc'
    $sub = @(Get-Result 'TrackPopupMenu=')
    Add-Result 'Escで取り消す' ($sub.Count -eq 3 -and $sub[2] -match '=0$')
    Send $open; Send 'click', ($l.main[2] - 60), ($l.main[3] - 60)
    $sub = @(Get-Result 'TrackPopupMenu=')
    Add-Result '外のクリックで取り消す' ($sub.Count -eq 4 -and $sub[3] -match '=0$')
    Send 'key', 'alt+space'
    $menu = Read-Menu 7
    Send 'key', 'esc'
    Add-Result '本物の標準メニューが開かない' (@((Read-Log) -match 'class=#32768').Count -eq 0)
    Add-Result 'Alt+Spaceでシステムメニュー' (@((Read-Log) -match 'SENT\tWM_EXITMENULOOP').Count -eq @((Read-Log) -match 'SENT\tWM_ENTERMENULOOP').Count)
    # 開いている間に緊急停止すると、何も選ばずに閉じ、対象は動き続ける
    Send $open
    & "$bin\swanize.exe" stop | Out-Null
    Start-Sleep -Milliseconds 400
    $sub = @(Get-Result 'TrackPopupMenu=')
    Add-Result '表示中の緊急停止で閉じる' ($sub.Count -eq 5 -and $sub[4] -match '=0$' -and @((Read-Log) -match "`tEXIT`t").Count -eq 0)
} catch { Add-Result 'メニューのテストが途中で止まった' $false "$_" }
$run.WaitForExit(12000) | Out-Null
# 停止した後はswanizeが先に終わるので、対象自身の記録で終了を待つ
for ($i = 0; $i -lt 80 -and @((Read-Log) -match "`tEXIT`t").Count -eq 0; $i++) { Start-Sleep -Milliseconds 100 }
Add-Result '対象が最後まで動く（メニュー）' (@((Read-Log) -match "`tEXIT`t").Count -eq 1) "swanizeの終了コード $($run.ExitCode)"

$after = Read-Real
$monitor.WaitForExit(20000) | Out-Null
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT)`t" -and $_ -match 'testapp(32|64)\.exe' })
Add-Result '前面を奪わない' ($fg.Count -eq 0) "$($fg.Count) 回"
if ($before.Time -eq $after.Time) {
    Add-Result '本物のカーソルが動かない' ($before.X -eq $after.X -and $before.Y -eq $after.Y) "$($before.X),$($before.Y) → $($after.X),$($after.Y)"
} else {
    $results.Add([pscustomobject]@{ Bits = $Bits; 項目 = '本物のカーソルが動かない'; 判定 = '判定不可'; 詳細 = 'テスト中に人の入力があった' })
}
$results | Format-Table -AutoSize -Wrap
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
