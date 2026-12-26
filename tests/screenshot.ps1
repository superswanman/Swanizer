# 撮影のテスト。swanize shotで、ほかの窓に隠れた対象を撮り、画像の位置で操作できるかを確かめる。
# 前面は使わない。ただし対象を隠すため、数秒間、明るい紫色の窓を手前に出す（前面は取らない）。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'screenshot'
. "$PSScriptRoot\common.ps1"
. "$PSScriptRoot\shot.ps1"
function Start-Target($Name, $Extra) {
    $script:log = "$logs\$Bits-$Name-app.tsv"; Remove-Item $script:log -ErrorAction Ignore
    $run = Start-Process "$bin\swanize.exe" -PassThru -WindowStyle Hidden -RedirectStandardOutput "$logs\$Bits-$Name-swanize.txt" -RedirectStandardError "$logs\$Bits-$Name-error.txt" `
        -ArgumentList "run `"$bin\testapp$Bits.exe`" --no-activate --exit-after 30000 --log `"$script:log`" $Extra"
    $null = $run.Handle
    for ($i = 0; $i -lt 50; $i++) { Start-Sleep -Milliseconds 100; if ((Test-Path $script:log) -and (Select-String -Quiet $script:log -Pattern "`tLAYOUT`t")) { Start-Sleep -Milliseconds 300; return $run } }
    throw 'テストアプリが始まりません'
}

$s = Shot 'none'
Add-Result '動作中でなければ断る' ($s.Code -eq 1 -and "$($s.Text)" -match '動作中のswanizeはありません') "$($s.Text)"
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 60 --log `"$logs\$Bits-monitor.tsv`""
$before = Read-Real
$cover = $null; $run = $null
try {
    $run = Start-Target 'main' ''
    $l = Read-Layout
    $open = Shot 'open'
    Add-Result '撮影できる' ($open.Code -eq 0 -and $open.Windows.Count -eq 1) "$($open.Image.Size) $($open.Ms)ms $($open.Text | Where-Object { $_ -match '注意' })"
    Add-Result '画像の左上が、画面の座標と合う' ($l.main[0] -le $open.X -and $open.X -le $l.main[0] + 12 -and [math]::Abs($open.Y - $l.main[1]) -le 2) "画像 $($open.X),$($open.Y) 窓 $($l.main -join ',')"

    # 対象全体を覆う
    $cover = New-Cover $open; Pump 400
    $covered = [Px]::Covers($cover.Handle, $l.main[0], $l.main[1], $l.main[2], $l.main[3])
    $edit = $l.edit
    $empty = Shot 'covered'
    Send 'click', ($edit[0] + 60), ($edit[1] + 20), 'text', '████████', 'wait', '300'
    Pump 100
    $typed = Shot 'covered-typed'
    $covered = $covered -and [Px]::Covers($cover.Handle, $l.main[0], $l.main[1], $l.main[2], $l.main[3])
    Add-Result '対象は全体が隠れている' $covered
    Add-Result '隠れたまま撮れる' ($empty.Code -eq 0 -and (In-Shot $empty $edit 2) -gt 1000) "入力欄の明るい点 $(In-Shot $empty $edit 2)"
    Add-Result '覆った窓は写らない' ((In-Shot $empty $l.main 0) -eq 0 -and (In-Shot $typed $l.main 0) -eq 0)
    $dark = (In-Shot $empty $edit 1), (In-Shot $typed $edit 1)
    Add-Result '隠れている間に打った文字が写る' ($dark[1] -gt $dark[0] + 300) "暗い点 $($dark -join ' → ')"

    # メニューは別の窓。本体と一緒に、開いた位置に写る
    Send 'click', ([int](($l.bar[0] + $l.bar[2]) / 2)), ([int](($l.bar[1] + $l.bar[3]) / 2)), 'wait', '200'
    $menu = Shot 'covered-menu'
    Add-Result '開いたメニューも写る' ($menu.Code -eq 0 -and $menu.Windows.Count -eq 2 -and "$($menu.Windows[0])" -match 'SwanMenu') "$($menu.Windows.Count) 窓"
    Send 'key', 'esc', 'key', 'esc'

    # 画像の中の位置を、左上の座標を足して画面の座標に直し、操作する
    $part = Shot 'area' @("$($edit[0])", "$($edit[1])", "$($edit[2] - $edit[0])", "$($edit[3] - $edit[1])")
    Add-Result '範囲を指定できる' ($part.Code -eq 0 -and $part.X -eq $edit[0] -and $part.Y -eq $edit[1] -and $part.Image.Width -eq $edit[2] - $edit[0]) "$($part.X),$($part.Y) $($part.Image.Size)"
    Send 'click', ($part.X + 100), ($part.Y + 20), 'key', 'end', 'text', 'x'
    Add-Result '画像の位置で操作できる' ((Select-String $log -Pattern "`tEDIT`t" | Select-Object -Last 1).Line -match '█x$')

    $s = Shot 'outside' @('-30000', '-30000', '10', '10')
    Add-Result '対象の窓がない範囲は断る' ($s.Code -eq 1) "$($s.Text)"
    $null = & "$bin\swanize.exe" shot "$logs\bad.txt" 2>&1
    Add-Result 'png以外は断る' ($LASTEXITCODE -eq 2 -and -not (Test-Path "$logs\bad.txt"))
    Add-Result '撮影しても止まらない' (-not $run.HasExited)
    & "$bin\swanize.exe" stop | Out-Null; $null = $run.WaitForExit(5000)
    $s = Shot 'stopped'
    Add-Result '止めた後は断る' ($s.Code -eq 1) "$($s.Text)"
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($cover) { $cover.Close() }
    if ($run -and -not $run.HasExited) { & "$bin\swanize.exe" stop | Out-Null }
    $id = [regex]::Match((Get-Content -Raw "$logs\$Bits-main-swanize.txt"), 'INJECT\t.*pid=(\d+)').Groups[1].Value
    if ($id -and ($p = Get-Process -Id $id -ErrorAction Ignore)) { $null = $p.CloseMainWindow(); $null = $p.WaitForExit(5000) }
}
$after = Read-Real
Stop-Process -Id $monitor.Id
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match "testapp$Bits\.exe|pid=$PID " })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
if ($before.Time -eq $after.Time) { Add-Result '本物のカーソルが動かない' ($before.X -eq $after.X -and $before.Y -eq $after.Y) }
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
