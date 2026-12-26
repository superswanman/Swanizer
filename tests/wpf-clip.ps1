# WPF（OLEのクリップボード）のコピーと貼り付けが、AIの操作中は専用のクリップボードで働き、人のものと混ざらないか。
# 人のクリップボードは読まず、書き換えない。変わっていないことは番号だけで見る。前面は使わない。
$ErrorActionPreference = 'Stop'
$Bits = 64
$stage = 'wpf-clip'
. "$PSScriptRoot\common.ps1"
if (Get-Process swanize, monitor, wpfapp -ErrorAction Ignore) { throw 'swanize、monitor、wpfappのどれかがすでに動いています' }
Add-Type -Namespace Swan -Name Clip -MemberDefinition '[DllImport("user32.dll")] public static extern uint GetClipboardSequenceNumber();'
function Has($Pattern) { (Test-Path $log) -and (Select-String -Quiet $log -Pattern $Pattern) }
function Get-Last($Kind) { $e = @(Get-Content $log | Where-Object { $_ -match "`t$Kind`t" }); if ($e) { ($e[-1] -split "`t")[2] } }
function Wait-Until([scriptblock]$Condition, [int]$Ms = 3000) {
    $w = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) { if ($w.ElapsedMilliseconds -gt $Ms) { return $false }; Start-Sleep -Milliseconds 25 }
    $true
}
$log = "$logs\app.tsv"
Remove-Item "$logs\*.tsv", "$logs\*.txt" -ErrorAction Ignore
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 40 --log `"$logs\monitor.tsv`""
$run = $app = $null
try {
    $before = [Swan.Clip]::GetClipboardSequenceNumber()
    $run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput "$logs\swanize.txt" -RedirectStandardError "$logs\error.txt" `
        -ArgumentList "run `"$bin\wpfapp\wpfapp.exe`" --clip --exit-after 25000 --log `"$log`""
    $null = $run.Handle
    $done = Wait-Until { (Has "`tCLIP`t(done|private=False)") -and (Has "`tLAYOUT`t") } 12000
    if (-not (Has "`tCLIP`tprivate=True")) { throw '専用のクリップボードになっていないので、コピーは試さない' }
    Add-Result 'アプリのコードからの確認が終わる' $done
    $app = Get-Process -Id ([regex]::Match((Get-Content -Raw $log), "START\tpid=(\d+)").Groups[1].Value); $null = $app.Handle
    foreach ($t in ([ordered]@{ '空から始まる' = 'empty'; '独自の形式と文字（残す指定）' = 'data keep=True'; '独自の形式と文字（残さない指定）' = 'data keep=False'; '画像' = 'image'; '消去' = 'clear' }).GetEnumerator()) {
        $got = [regex]::Match((Get-Content -Raw $log), "\tCLIP\t$($t.Value)=([^\r\n]*)").Groups[1].Value
        Add-Result "コードから: $($t.Key)" ($got -eq 'True') $got
    }
    $l = [int[]]([regex]::Match((Get-Last 'LAYOUT'), 'edit=(-?\d+),(-?\d+)').Groups[1, 2].Value)
    Send 'click', ($l[0] + 60), ($l[1] + 20), 'text', '白い鳥', 'key', 'ctrl+a', 'key', 'ctrl+c', 'key', 'end', 'key', 'ctrl+v'
    Add-Result 'AIのコピーと貼り付け' (Wait-Until { (Get-Last 'EDIT') -eq '白い鳥白い鳥' }) (Get-Last 'EDIT')
    Send 'key', 'ctrl+a', 'key', 'ctrl+x', 'text', 'x', 'key', 'ctrl+v'
    Add-Result 'AIの切り取りと貼り付け' (Wait-Until { (Get-Last 'EDIT') -eq 'x白い鳥白い鳥' }) (Get-Last 'EDIT')
    $mid = [Swan.Clip]::GetClipboardSequenceNumber()
    Add-Result '操作中、人のクリップボードが変わらない' ($mid -eq $before) "$before → $mid（人がコピーしても変わる）"
    & "$bin\swanize.exe" release | Out-Null; $null = $run.WaitForExit(5000)
    Add-Result '返せる' ($run.HasExited -and $run.ExitCode -eq 0)
    $null = $app.CloseMainWindow()
    Add-Result '対象が異常なく終わる' ($app.WaitForExit(5000) -and $app.ExitCode -eq 0) $app.ExitCode
    # OLEは、終わるときに持っている内容を書き出すことがある
    Start-Sleep -Milliseconds 300
    $after = [Swan.Clip]::GetClipboardSequenceNumber()
    Add-Result '対象が終わった後も、人のクリップボードが変わらない' ($after -eq $before) "$before → $after（人がコピーしても変わる）"
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($run -and -not $run.HasExited) { & "$bin\swanize.exe" stop | Out-Null }
    if ($app -and -not $app.HasExited) { Stop-Process -Id $app.Id }
    if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
}
$fg = @(Get-Content "$logs\monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match 'wpfapp\.exe' })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\result.csv"
Save-Failure
