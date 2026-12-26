# AIの操作中に人が対象を最小化しても、コピーしても、AIの作業に影響しないことを、人の操作なしで確かめる。前面は使わない。
# 人のクリップボードは読まず、書き換えない。変わっていないことは番号だけで見る。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'isolate'
. "$PSScriptRoot\common.ps1"
if (Get-Process swanize, monitor -ErrorAction Ignore) { throw 'swanizeかmonitorがすでに動いています' }
Add-Type @'
using System;using System.Runtime.InteropServices;
public static class Iso {
  [StructLayout(LayoutKind.Sequential)] public struct W { public int length, flags, showCmd, a, b, c, d, e, f, g, h; }
  [DllImport("user32.dll")] public static extern uint GetClipboardSequenceNumber();
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool ShowWindowAsync(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("user32.dll")] public static extern int GetWindowLongW(IntPtr h, int i);
  [DllImport("user32.dll")] static extern bool GetWindowPlacement(IntPtr h, ref W w);
  [DllImport("user32.dll")] static extern bool SetWindowPlacement(IntPtr h, ref W w);
  public static void Place(IntPtr h, int cmd) { var w = new W { length = 44 }; GetWindowPlacement(h, ref w); w.showCmd = cmd; SetWindowPlacement(h, ref w); }
}
'@
function Wait-Until([scriptblock]$Condition, [int]$Ms = 3000) {
    $w = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) { if ($w.ElapsedMilliseconds -gt $Ms) { return $false }; Start-Sleep -Milliseconds 25 }
    $true
}
function Has($Pattern) { (Test-Path $log) -and (Select-String -Quiet $log -Pattern $Pattern) }
function Last-Edit { (Select-String $log -Pattern "`tEDIT`t(.*)$")[-1].Matches[0].Groups[1].Value }
$log = "$logs\$Bits-app.tsv"; $out = "$logs\$Bits-swanize.txt"
Remove-Item $log, $out -ErrorAction Ignore
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 50 --log `"$logs\$Bits-monitor.tsv`""
$run = $app = $null
try {
    $before = [Iso]::GetClipboardSequenceNumber()
    $run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput $out -RedirectStandardError "$logs\$Bits-error.txt" -ArgumentList "run `"$bin\testapp$Bits.exe`" --no-activate --clip --exit-after 40000 --log `"$log`""
    $null = $run.Handle
    if (-not (Wait-Until { Has "`tCLIP`tdone" } 5000)) { throw 'テストアプリが始まりません' }
    $app = Get-Process -Id ([regex]::Match((Get-Content -Raw $log), "START\tpid=(\d+)").Groups[1].Value); $null = $app.Handle
    $h = $app.MainWindowHandle
    $l = Read-Layout

    $ex = [Iso]::GetWindowLongW($h, -20)
    Add-Result '切り替えの一覧とタスクバーに出ない指定' (($ex -band 0x08000000) -and -not ($ex -band 0x00040000)) ('{0:X}' -f $ex)

    if (-not (Has "`tCLIP`tprivate=1 formats=0")) { throw '専用のクリップボードになっていないので、コピーは試さない' }
    Add-Result '専用のクリップボードは空から始まる' $true
    Add-Result '後から用意する形式と、文字の変換' (Has "`tCLIP`tlazy=1")
    Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'key', 'ctrl+v', 'text', '白い鳥', 'key', 'home', 'key', 'shift+end', 'key', 'ctrl+c', 'key', 'end', 'key', 'ctrl+v'
    Add-Result 'AIのコピーと貼り付け' (Wait-Until { (Last-Edit) -eq '白い鳥白い鳥' }) (Last-Edit)
    Add-Result 'コピーしたことが、対象に知らされる' (Wait-Until { Has "`tCLIP`tupdate" })
    Send 'key', 'home', 'key', 'shift+end', 'key', 'ctrl+x', 'text', 'x', 'key', 'ctrl+v'
    Add-Result 'AIの切り取りと貼り付け' (Wait-Until { (Last-Edit) -eq 'x白い鳥白い鳥' }) (Last-Edit)
    $after = [Iso]::GetClipboardSequenceNumber()
    Add-Result '人のクリップボードが変わらない' ($after -eq $before) "$before → $after（この間に人がコピーしても変わる）"

    # 対象の外からの最小化
    $ways = [ordered]@{
        'ShowWindow(MINIMIZE)' = { $null = [Iso]::ShowWindow($h, 6) }
        'ShowWindowAsync(SHOWMINNOACTIVE)' = { $null = [Iso]::ShowWindowAsync($h, 7) }
        'ShowWindowAsync(FORCEMINIMIZE)' = { $null = [Iso]::ShowWindowAsync($h, 11) }
        'SetWindowPlacement' = { [Iso]::Place($h, 7) }
    }
    foreach ($w in $ways.GetEnumerator()) {
        & $w.Value
        $gone = Wait-Until { [Iso]::IsIconic($h) } 500
        $mark = "$([array]::IndexOf(@($ways.Keys), $w.Key))"
        Send 'key', 'home', 'key', 'shift+end', 'text', "m$mark"
        Add-Result "外からの最小化を断る: $($w.Key)" (-not $gone -and -not $run.HasExited -and (Wait-Until { (Last-Edit) -eq "m$mark" })) "最小化=$gone"
        # 別のプログラムがこの2つを直接呼ぶ最小化は、まだ断れない。合格とは数えず、既知の制約として示す
        if ($gone -and $w.Key -in 'ShowWindow(MINIMIZE)', 'SetWindowPlacement') { $results[-1].判定 = '既知の制約' }
        if ($gone) { $null = [Iso]::ShowWindow($h, 4); $back = Wait-Until { -not [Iso]::IsIconic($h) } 1000; if (-not $back) { throw '復元できず、残りの方法を判定できない' } }
    }
    # 対象が自分でする最小化は通す
    Send 'key', 'alt+space', 'wait', '300', 'key', 'n'
    Add-Result 'AIがメニューから最小化できる' (Wait-Until { [Iso]::IsIconic($h) })
    Add-Result '続けられる' (-not $run.HasExited)
    & "$bin\swanize.exe" stop | Out-Null; $null = $run.WaitForExit(5000)
    Add-Result '終わった後、印が外れる' (Wait-Until { -not ([Iso]::GetWindowLongW($h, -20) -band 0x08000000) } 4000)
    $null = [Iso]::ShowWindowAsync($h, 4)
    $up = Wait-Until { -not [Iso]::IsIconic($h) }
    $null = [Iso]::ShowWindowAsync($h, 7)
    Add-Result '終わった後は、普段どおり最小化と復元ができる' ($up -and (Wait-Until { [Iso]::IsIconic($h) }))
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($run -and -not $run.HasExited) { & "$bin\swanize.exe" stop | Out-Null }
    if ($app -and -not $app.HasExited) { $null = $app.CloseMainWindow(); if (-not $app.WaitForExit(3000)) { Stop-Process -Id $app.Id } }
    if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
}
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match 'testapp(32|64)\.exe' })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
$results | Format-Table -AutoSize -Wrap | Out-String -Width 160
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
