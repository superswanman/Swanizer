# WPFのアプリのテスト。自作のwpfapp.exeに注入し、仮想入力で操作する。前面は使わない。
$ErrorActionPreference = 'Stop'
$Bits = 64
$stage = 'wpf'
. "$PSScriptRoot\common.ps1"
function Get-Last($Kind) {
    $e = @(Get-Content $log -ErrorAction Ignore | Where-Object { $_ -match "`t$Kind`t" }); if ($e) { ($e[-1] -split "`t")[2] }
}
function Wait-Until([scriptblock]$Condition, [int]$Ms = 2000) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) {
        if ($watch.ElapsedMilliseconds -gt $Ms) { return $false }
        Start-Sleep -Milliseconds 25
    }
    $true
}
$log = "$logs\app.tsv"
$out = "$logs\swanize.txt"
Remove-Item $log -ErrorAction Ignore
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 40 --log `"$logs\monitor.tsv`""
$run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput $out -RedirectStandardError "$logs\error.txt" `
    -ArgumentList "run `"$bin\wpfapp\wpfapp.exe`" --exit-after 25000 --log `"$log`""
$null = $run.Handle
try {
    Add-Result '注入して起動' (Wait-Until { Get-Last 'LAYOUT' } 8000)
    $l = @{}
    foreach ($m in [regex]::Matches((Get-Last 'LAYOUT'), '(\w+)=(-?\d+),(-?\d+),(-?\d+),(-?\d+)')) {
        $l[$m.Groups[1].Value] = [int[]]($m.Groups[2..5].Value)
    }
    Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'text', '漢字abc'
    Add-Result '文字入力' (Wait-Until { (Get-Last 'EDIT') -eq '漢字abc' }) (Get-Last 'EDIT')
    Send 'key', 'ctrl+a', 'key', 'x'
    Add-Result 'ショートカット（Ctrl+A）と上書き' (Wait-Until { (Get-Last 'EDIT') -eq 'x' }) (Get-Last 'EDIT')
    Send 'move', ($l.box[0] + 20), ($l.box[1] + 20), 'down', 'left', 'wait', '50', 'move', ($l.box[0] + 70), ($l.box[1] + 40), 'wait', '50', 'move', ($l.box[0] + 120), ($l.box[1] + 60), 'wait', '50', 'up', 'left'
    Add-Result 'ドラッグ' (Wait-Until { (Get-Last 'DRAG') -eq '140,80' }) (Get-Last 'DRAG')
    Send 'move', ($l.list[0] + 100), ($l.list[1] + 40), 'wheel', '-3'
    Add-Result 'ホイールでスクロール' (Wait-Until { [int](Get-Last 'SCROLL') -gt 0 }) (Get-Last 'SCROLL')
    $wheel = [int](Get-Last 'SCROLL')
    Send 'click', ($l.list[2] - 9), ($l.list[3] - 9)
    Add-Result 'スクロールバーのボタン' (Wait-Until { [int](Get-Last 'SCROLL') -gt $wheel }) (Get-Last 'SCROLL')
    Send 'click', ($l.menu[0] + 20), ($l.menu[1] + 8)
    Start-Sleep -Milliseconds 400
    Send 'click', ($l.menu[0] + 40), ($l.menu[3] + 14)
    Add-Result 'メニューをクリックで選ぶ' (Wait-Until { (Get-Last 'MENU') -eq 'A' })
    $before = @(Select-String $log -Pattern "`tMENU`t").Count
    Send 'key', 'alt+f'
    Start-Sleep -Milliseconds 400
    Send 'key', 'a'
    Add-Result 'メニューをキーで選ぶ' (Wait-Until { @(Select-String $log -Pattern "`tMENU`t").Count -gt $before })
    Send 'click', ($l.button[0] + 60), ($l.button[1] + 16)
    Add-Result 'ダイアログを開く' (Wait-Until { (Get-Last 'DIALOG') -eq 'open' })
    Start-Sleep -Milliseconds 500
    Send 'key', 'enter'
    Add-Result 'ダイアログをEnterで閉じる' (Wait-Until { (Get-Last 'DIALOG') -eq 'closed' }) (Get-Last 'DIALOG')
    Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'key', 'ctrl+a', 'text', '続き'
    Add-Result '閉じた後も入力できる' (Wait-Until { (Get-Last 'EDIT') -eq '続き' }) (Get-Last 'EDIT')
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
$alive = -not $run.HasExited
& "$bin\swanize.exe" stop | Out-Null
$run.WaitForExit(3000) | Out-Null
Add-Result '最後まで止まらない' $alive ((Select-String $out -Pattern 'STOPPED.*|REFUSED.*|SKIP.*' | ForEach-Object { $_.Matches[0].Value }) -join ' / ')
$app = Get-Process wpfapp -ErrorAction Ignore | Where-Object Path -EQ (Resolve-Path "$bin\wpfapp\wpfapp.exe").Path
Add-Result '対象が動き続けている' ($null -ne $app)
$app | Stop-Process
if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
$fg = @(Get-Content "$logs\monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT)`t" -and $_ -match 'wpfapp\.exe' })
Add-Result '前面を奪わない' ($fg.Count -eq 0) "$($fg.Count) 回"
$cover = @(Get-Content "$logs\monitor.tsv" | Where-Object { $_ -match "`tCOVERED`t" })
Add-Result '作業中の窓を覆わない' ($cover.Count -eq 0) (($cover | ForEach-Object { ($_ -split "`t")[2] } | Select-Object -First 3) -join ' / ')
$results | Format-Table -AutoSize -Wrap
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\result.csv"
Save-Failure
