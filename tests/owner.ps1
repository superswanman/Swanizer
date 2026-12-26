# 使用中の取り違えを防ぐ仕組みのテスト。始めたものだけが操作でき、緊急停止は誰でもできることを確かめる。テストアプリだけを使う。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'owner'
. "$PSScriptRoot\common.ps1"
$env:SWANIZE_KEY = $null   # 合言葉を渡さない、普段の使い方から始める
$exe = "$bin\swanize.exe"
function Start-Target($Name) {
    $script:log = "$logs\$Bits-$Name-app.tsv"; $script:out = "$logs\$Bits-$Name-swanize.txt"; Remove-Item $script:log, $script:out -ErrorAction Ignore
    $run = Start-Process $exe -PassThru -WindowStyle Hidden -RedirectStandardOutput $script:out -RedirectStandardError "$logs\$Bits-$Name-error.txt" `
        -ArgumentList "run `"$bin\testapp$Bits.exe`" --no-activate --exit-after 30000 --log `"$script:log`""
    $null = $run.Handle
    for ($i = 0; $i -lt 50; $i++) { Start-Sleep -Milliseconds 100; if ((Test-Path $script:log) -and (Select-String -Quiet $script:log -Pattern "`tLAYOUT`t")) { Start-Sleep -Milliseconds 300; return $run } }
    throw 'テストアプリが始まりません'
}
function Try-Swanize { $text = & $exe @args 2>&1; [pscustomobject]@{ Code = $LASTEXITCODE; Text = "$text" } }
function Close-App {
    $id = [regex]::Match((Get-Content -Raw $script:out), 'INJECT\t.*pid=(\d+)').Groups[1].Value
    if ($id -and ($p = Get-Process -Id $id -ErrorAction Ignore)) { $null = $p.CloseMainWindow(); $null = $p.WaitForExit(5000) }
}
$run = $null; $png = "$logs\$Bits.png"
try {
    $run = Start-Target 'main'
    $key = [regex]::Match((Get-Content -Raw $script:out), 'KEY\t(\w+)').Groups[1].Value
    Add-Result '始めたものに合言葉を知らせる' ($key -match '^[0-9a-f]{16}$')
    $file = Get-ChildItem "$bin\..\..\logs\swanize-*-$($run.Id).tsv"
    Add-Result '合言葉をログに残さない' ($key -and $file -and -not (Select-String -Quiet $file -Pattern $key))
    $before = @(Get-Content $script:log | Where-Object { $_ -match "`t(MSG|EDIT|RAW)`t" }).Count
    foreach ($case in @('合言葉なし', @()), @('違う合言葉', @('--key', '0123456789abcdef'))) {
        $k = $case[1]; Remove-Item $png -ErrorAction Ignore
        foreach ($c in @('send'), @('release'), @('shot')) {
            [string[]]$rest = switch ($c) { 'send' { 'click', '200', '200' } 'shot' { $png } default { } }
            $r = Try-Swanize $c @k @rest
            Add-Result "$($case[0])の$($c)を断る" ($r.Code -eq 1 -and $r.Text -match '使用中') $r.Text
        }
        Add-Result "$($case[0])では画像を残さない" (-not (Test-Path $png))
    }
    $after = @(Get-Content $script:log | Where-Object { $_ -match "`t(MSG|EDIT|RAW)`t" }).Count
    Add-Result '断った操作は対象に届かない' ($before -eq $after) "$before → $after"
    $r = Try-Swanize run "$bin\testapp$Bits.exe" --no-activate
    Add-Result '使用中に、別に始めることを断る' ($r.Code -eq 1 -and $r.Text -match '動作中') $r.Text
    $e = (Read-Layout).edit
    $r = Try-Swanize send --key $key click ($e[0] + 60) ($e[1] + 20) text ok
    Add-Result '始めたものは操作できる' ($r.Code -eq 0 -and (Select-String $script:log -Pattern "`tEDIT`t" | Select-Object -Last 1).Line -match 'ok$') $r.Text
    $r = Try-Swanize shot --key $key $png
    Add-Result '始めたものは撮れる' ($r.Code -eq 0 -and (Test-Path $png))
    $env:SWANIZE_KEY = $key
    $r = Try-Swanize release; $env:SWANIZE_KEY = $null
    Add-Result '環境変数の合言葉で返せる' ($r.Code -eq 0 -and $run.WaitForExit(5000)) $r.Text
    Close-App

    $run = Start-Target 'stop'
    $r = Try-Swanize stop
    Add-Result '緊急停止は合言葉なしで効く' ($r.Code -eq 0 -and $run.WaitForExit(5000) -and $run.ExitCode -eq 0) $r.Text
    Close-App

    # 呼び出し元が落ちたら止まる
    $owner = Start-Process pwsh -PassThru -WindowStyle Hidden -ArgumentList '-NoProfile', '-Command', 'Start-Sleep 60'
    $env:SWANIZE_OWNER = "$($owner.Id)"; $run = Start-Target 'owner'; $env:SWANIZE_OWNER = $null
    Add-Result '呼び出し元がいる間は動く' (-not $run.HasExited)
    Stop-Process -Id $owner.Id
    $ended = $run.WaitForExit(3000)
    Add-Result '呼び出し元が落ちたら止まる' ($ended -and (Get-Content -Raw $script:out) -match '呼び出し元のプログラムが終わった')
    $id = [regex]::Match((Get-Content -Raw $script:out), 'INJECT\t.*pid=(\d+)').Groups[1].Value
    Add-Result '止まっても対象は残る' ($null -ne (Get-Process -Id $id -ErrorAction Ignore))

    # 普段の使い方では、ログのファイルを残さない。注入前の表示は変わらない
    $env:SWANIZE_LOG = $null
    $dir = "$bin\..\..\logs"; $old = @((Get-ChildItem $dir -Filter *.tsv).Name)
    $text = (& $exe run "$bin\testapp$Bits.exe" --no-activate --exit-after 1500 2>&1) -join "`n"
    $new = @((Get-ChildItem $dir -Filter *.tsv).Name | Where-Object { $_ -notin $old })
    Add-Result '既定ではログを残さない' ($new.Count -eq 0 -and $text -match "INJECT\tname=testapp$Bits\.exe pid=\d+ .*path=" -and $text -match 'DONE') "$new"
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    if ($run -and -not $run.HasExited) { & $exe stop | Out-Null }
    Close-App
}
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
