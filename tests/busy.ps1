# 実際の作業で見つかった問題の再発を見る。前面は使わない。
#  1. 休みなくメッセージを見るアプリが、Windowsから「応答なし」に見えない
#  2. 閉じた窓の後で本体が有効に戻るアプリでも、キー入力の行き先が本体に戻る
#  3. 行き先のないキー入力を、成功と報告しない
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'busy'
. "$PSScriptRoot\common.ps1"
Add-Type -Namespace Swan -Name Hung -MemberDefinition '[DllImport("user32.dll")] public static extern bool IsHungAppWindow(System.IntPtr h);'
function Wait-Until([scriptblock]$Condition, [int]$Ms = 3000) {
    $w = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) { if ($w.ElapsedMilliseconds -gt $Ms) { return $false }; Start-Sleep -Milliseconds 25 }
    $true
}
function Has($Pattern) { (Test-Path $script:log) -and (Select-String -Quiet $script:log -Pattern $Pattern) }
function Start-Target($Name, $Extra) {
    $script:log = "$logs\$Bits-$Name-app.tsv"; Remove-Item $script:log -ErrorAction Ignore
    $r = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput "$logs\$Bits-$Name-swanize.txt" -RedirectStandardError "$logs\$Bits-$Name-error.txt" `
        -ArgumentList "run `"$bin\testapp$Bits.exe`" --no-activate --log `"$script:log`" $Extra"
    $null = $r.Handle
    if (-not (Wait-Until { Has "`tLAYOUT`t" } 5000)) { throw 'テストアプリが始まりません' }
    $r
}
function Stop-Target($Run) {
    & "$bin\swanize.exe" stop | Out-Null; $null = $Run.WaitForExit(3000)
    $id = [regex]::Match((Get-Content -Raw $script:log), "START\tpid=(\d+)").Groups[1].Value
    Get-Process -Id $id -ErrorAction Ignore | Where-Object ProcessName -Match '^testapp' | Stop-Process
}
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 40 --log `"$logs\$Bits-monitor.tsv`""
$run = $null
try {
    $run = Start-Target 'spin' '--spin --idle --exit-after 25000'
    $id = [regex]::Match((Get-Content -Raw $log), "START\tpid=(\d+)").Groups[1].Value
    $h = (Get-Process -Id $id).MainWindowHandle
    $l = Read-Layout
    # 「応答なし」になるのは約5秒後。入力を送り続ける間と、何も送らない間の両方を見る
    $hung = 0; $seen = 0
    $w = [Diagnostics.Stopwatch]::StartNew()
    while ($w.ElapsedMilliseconds -lt 7000) {
        Send 'move', ($l.canvas[0] + 100), ($l.canvas[1] + 100), 'moverel', 20, 0, 'moverel', -20, 0
        $seen++; if ([Swan.Hung]::IsHungAppWindow($h)) { $hung++ }
    }
    Add-Result '入力が続く間、応答なしに見えない' ($h -ne 0 -and $hung -eq 0) "$hung / $seen 回"
    $hung = 0; 1..28 | ForEach-Object { Start-Sleep -Milliseconds 250; if ([Swan.Hung]::IsHungAppWindow($h)) { $hung++ } }
    Add-Result '入力がない間も、応答なしに見えない' ($hung -eq 0) "$hung / 28 回"
    $null = & "$bin\swanize.exe" shot "$logs\$Bits.png" 2>&1
    Add-Result '休みなく動くアプリも撮れる' ($LASTEXITCODE -eq 0)
    Send 'click', ($l.edit[0] + 60), ($l.edit[1] + 20), 'text', '忙しい'
    Add-Result '休みなく動くアプリに入力' (Wait-Until { Has "`tEDIT`t忙しい$" })
    Stop-Target $run

    $run = Start-Target 'late' '--lateowner --delay 500 --exit-after 12000'
    $null = Wait-Until { Has "`tLATE`tclosed" } 5000
    $text = & "$bin\swanize.exe" send key a 2>&1
    Add-Result '行き先のないキー入力はエラーにする' ($LASTEXITCODE -eq 1 -and -not (Has 'QUEUE\tWM_KEYDOWN .*w=41')) "$text"
    $null = Wait-Until { Has "`tLATE`tenabled" } 5000
    $text = & "$bin\swanize.exe" send key w 2>&1
    Add-Result '有効に戻った本体に、キー入力が届く' ((Wait-Until { Has 'QUEUE\tWM_KEYDOWN .*w=57' } 1500) -and -not $LASTEXITCODE) "$text"
    Add-Result '続けられる' (-not $run.HasExited)
    Stop-Target $run
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($run -and -not $run.HasExited) { Stop-Target $run }
    if (-not $monitor.HasExited) { Stop-Process -Id $monitor.Id }
}
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match 'testapp(32|64)\.exe' })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
$results | Format-Table -AutoSize -Wrap | Out-String -Width 160
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
