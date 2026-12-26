# MCPサーバー（swanize mcp）のテスト。AIのアプリの代わりに標準入出力で話し、テストアプリだけを操作する。前面は使わない。
param([ValidateSet(64, 32)][int]$Bits = 64)
$ErrorActionPreference = 'Stop'
$stage = 'mcp'
. "$PSScriptRoot\common.ps1"
. "$PSScriptRoot\shot.ps1"
Add-Type -Namespace Swan -Name Move -MemberDefinition '[DllImport("user32.dll")] public static extern bool SetWindowPos(System.IntPtr h, System.IntPtr a, int x, int y, int w, int t, uint f);'
$env:SWANIZE_KEY = $null
$exe = "$bin\swanize.exe"; $app = "$bin\testapp$Bits.exe"
$utf8 = [Text.UTF8Encoding]::new($false)
$modern = @{ 'io.modelcontextprotocol/protocolVersion' = '2026-07-28'; 'io.modelcontextprotocol/clientCapabilities' = @{} }

function New-Server {
    $i = [Diagnostics.ProcessStartInfo]::new($exe, 'mcp')
    $i.UseShellExecute = $false; $i.CreateNoWindow = $true
    $i.RedirectStandardInput = $i.RedirectStandardOutput = $i.RedirectStandardError = $true
    $i.StandardInputEncoding = $i.StandardOutputEncoding = $utf8
    [pscustomobject]@{ P = [Diagnostics.Process]::Start($i); Id = 0; Read = $null }
}
function Send-Line($S, $Line) { $S.P.StandardInput.Write("$Line`n"); $S.P.StandardInput.Flush() }
function Read-Line($S, $Ms = 60000) {
    if (-not $S.Read) { $S.Read = $S.P.StandardOutput.ReadLineAsync() }
    if (-not $S.Read.Wait($Ms)) { return $null }
    $line = $S.Read.Result; $S.Read = $null
    if ($line) { $line | ConvertFrom-Json }
}
function Ask($S, $Method, $Params = @{}) {
    $S.Id++
    Send-Line $S (@{ jsonrpc = '2.0'; id = $S.Id; method = $Method; params = $Params } | ConvertTo-Json -Depth 12 -Compress)
    $r = Read-Line $S
    if ($r.id -ne $S.Id) { throw "返事の番号が違います: $($r | ConvertTo-Json -Compress -Depth 5)" }
    $r
}
function Use-Tool($S, $Name, $Arguments = @{}) {
    $r = Ask $S 'tools/call' @{ name = $Name; arguments = $Arguments; _meta = $modern }
    if ($r.error) { throw "$($r.error.code) $($r.error.message)" }
    $c = $r.result.content
    [pscustomobject]@{ Bad = $r.result.isError; Text = "$(($c | Where-Object type -EQ text).text)"; Png = ($c | Where-Object type -EQ image).data; Kind = $r.result.resultType }
}
function Get-Picture($R) {
    $bytes = [Convert]::FromBase64String($R.Png); $image = [Drawing.Bitmap]::new([IO.MemoryStream]::new($bytes))
    [pscustomobject]@{ Id = [regex]::Match($R.Text, 'image_id: (\S+)').Groups[1].Value; Image = $image }
}
function Wait-Layout { for ($i = 0; $i -lt 50; $i++) { Start-Sleep -Milliseconds 100; if ((Test-Path $script:log) -and (Select-String -Quiet $script:log -Pattern "`tLAYOUT`t")) { Start-Sleep -Milliseconds 300; return } }; throw 'テストアプリが始まりません' }
function Get-Edit { (Select-String $script:log -Pattern "`tEDIT`t" | Select-Object -Last 1).Line }
function Close-App($Id) { if ($Id -and ($p = Get-Process -Id $Id -ErrorAction Ignore)) { $null = $p.CloseMainWindow(); $null = $p.WaitForExit(5000) } }
function New-Log($Name) { $script:log = "$logs\$Bits-$Name-app.tsv"; Remove-Item $script:log -ErrorAction Ignore }
function Start-App($S, $Name) {
    New-Log $Name
    $r = Use-Tool $S start @{ path = $app; args = @('--no-activate', '--exit-after', '60000', '--log', $script:log) }
    if ($r.Bad) { throw $r.Text }
    Wait-Layout
    [int][regex]::Match($r.Text, 'pid=(\d+)').Groups[1].Value
}

$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 120 --log `"$logs\$Bits-monitor.tsv`""
$before = Read-Real
$servers = @(); $ids = @()
try {
    # やり取りの形
    $s = New-Server; $servers += $s
    foreach ($pair in @('2025-11-25', '2025-11-25'), @('2025-06-18', '2025-06-18'), @('2025-03-26', '2024-11-05'), @('2099-01-01', '2025-11-25')) {
        $r = Ask $s initialize @{ protocolVersion = $pair[0]; capabilities = @{}; clientInfo = @{ name = 'test'; version = '1' } }
        Add-Result "initialize $($pair[0])" ($r.result.protocolVersion -eq $pair[1] -and $r.result.serverInfo.name -eq 'swanizer' -and $r.result.instructions) $r.result.protocolVersion
    }
    Send-Line $s '{"jsonrpc":"2.0","method":"notifications/initialized"}'
    $r = Ask $s ping
    Add-Result '通知には返事をせず、pingに返す' ($null -ne $r.result -and -not $r.error)
    $r = Ask $s tools/list
    Add-Result '古い版の道具の一覧' (($r.result.tools.name -join ',') -eq 'list_targets,start,screenshot,operate,finish' -and -not $r.result.resultType) ($r.result.tools.name -join ',')
    $r = Ask $s server/discover @{ _meta = $modern }
    Add-Result '新しい版のdiscover' ($r.result.supportedVersions -contains '2026-07-28' -and $r.result.resultType -eq 'complete' -and $r.result.ttlMs -gt 0 -and $r.result.cacheScope)
    $r = Ask $s tools/list @{ _meta = $modern }
    Add-Result '新しい版の道具の一覧' ($r.result.tools.Count -eq 5 -and $r.result.resultType -eq 'complete' -and $r.result.cacheScope)
    $r = Ask $s tools/list @{ _meta = @{ 'io.modelcontextprotocol/protocolVersion' = '1900-01-01'; 'io.modelcontextprotocol/clientCapabilities' = @{} } }
    Add-Result '知らない版を断る' ($r.error.code -eq -32022 -and $r.error.data.requested -eq '1900-01-01') "$($r.error.code)"
    Add-Result '知らない要求を断る' ((Ask $s no/such).error.code -eq -32601)
    Add-Result '知らない道具を断る' ((Ask $s tools/call @{ name = 'nope' }).error.code -eq -32602)
    Send-Line $s '{broken'; $r = Read-Line $s
    Add-Result '壊れたJSONを断り、続けられる' ($r.error.code -eq -32700 -and (Ask $s ping).result)

    # 始める前
    $r = Use-Tool $s screenshot
    Add-Result '始める前の撮影を断る' ($r.Bad -and $r.Text -match '先にstart') $r.Text
    $r = Use-Tool $s start @{ path = 'C:\Windows\System32\notepad.exe' }
    Add-Result '許可のないアプリを断る' ($r.Bad -and $r.Text -match '許可した対象ではありません') $r.Text
    $r = Use-Tool $s start @{ path = $app; pid = 1 }
    Add-Result 'pidとpathの両方は断る' $r.Bad $r.Text

    # 起動から
    $id = Start-App $s 'main'; $ids += $id
    $l = Read-Layout; $e = $l.edit
    $r = Use-Tool $s screenshot; $p = Get-Picture $r
    $size = "$($p.Image.Width)x$($p.Image.Height)"
    Add-Result '画像が返る' (-not $r.Bad -and $p.Id -eq 's1' -and $r.Text -match "大きさ: $($p.Image.Width) x $($p.Image.Height)`n") $size
    Add-Result '説明に余計な改行文字がない' (-not $r.Text.Contains("`r"))
    Add-Result '画像のファイルを残さない' (-not (Test-Path "$env:TEMP\swanize-*.png"))
    # 画像の左上は、見えない枠を除いた窓の左上
    $left = [int](($l.main[0] + $l.main[2] - $p.Image.Width) / 2); $top = $l.main[1]
    $x = $e[0] - $left + 60; $y = $e[1] - $top + 20
    $r = Use-Tool $s operate @{ image_id = 's1'; actions = @(@{ type = 'click'; x = $x; y = $y }, @{ type = 'text'; text = '日本語 "引用" \ 😀' }) }
    Add-Result '画像の位置を押して、文字を入れる' (-not $r.Bad -and (Get-Edit).EndsWith('日本語 "引用" \ 😀')) "$(Get-Edit)"
    $r = Use-Tool $s operate @{ actions = @(@{ type = 'key'; keys = 'Ctrl+A' }, @{ type = 'text'; text = 'abc' }) }
    Add-Result '位置を使わない操作はimage_idなしでよい' (-not $r.Bad -and (Get-Edit).EndsWith('abc')) $r.Text
    $r = Use-Tool $s operate @{ actions = @(@{ type = 'text'; text = 'ZZZ' }, @{ type = 'click'; x = 1; y = 1 }) }
    Add-Result '途中の誤りでは何も送らない' ($r.Bad -and $r.Text -match '2番目.*image_id' -and (Get-Edit).EndsWith('abc')) $r.Text
    foreach ($bad in @{ type = 'click'; x = 99999; y = 1 }, @{ type = 'click'; x = 5000; y = 1 }, @{ type = 'text'; text = "a`nb" }, @{ type = 'wait'; ms = 20000 }, @{ type = 'key'; keys = 'nope' }, @{ type = 'zzz' }, @{ type = 'click'; x = 'a'; y = 1 }) {
        $r = Use-Tool $s operate @{ image_id = 's1'; actions = @($bad) }
        Add-Result "誤った操作を断る: $($bad | ConvertTo-Json -Compress)" $r.Bad $r.Text
    }
    $r = Use-Tool $s screenshot @{ region = @{ image_id = 's1'; x = $x - 60; y = $y - 20; width = 200; height = 40 } }; $q = Get-Picture $r
    Add-Result '範囲を絞って撮れる' ($q.Image.Width -eq 200 -and $q.Image.Height -eq 40) "$($q.Image.Size)"
    $r = Use-Tool $s operate @{ image_id = $q.Id; actions = @(@{ type = 'click'; x = 60; y = 20 }, @{ type = 'key'; keys = 'end' }, @{ type = 'text'; text = 'd' }) }
    Add-Result '絞った画像の位置で押せる' ((Get-Edit).EndsWith('abcd')) "$(Get-Edit)"

    # 使用中の取り違え
    $o = New-Server; $servers += $o
    $r = Use-Tool $o list_targets
    Add-Result '別のAIには使用中と伝わる' ($r.Text -match '別のAIかセッションが使用中') ($r.Text -split "`n")[0]
    $r = Use-Tool $o start @{ path = $app }
    Add-Result '別のAIは始められない' ($r.Bad -and $r.Text -match '使用して') $r.Text
    $r = Use-Tool $o operate @{ actions = @(@{ type = 'text'; text = 'ZZZ' }) }
    Add-Result '別のAIは操作できない' ($r.Bad -and (Get-Edit).EndsWith('abcd')) $r.Text
    $null = & $exe send text ZZZ 2>&1
    Add-Result 'コマンドからも操作できない' ($LASTEXITCODE -eq 1 -and (Get-Edit).EndsWith('abcd'))
    $r = Use-Tool $s start @{ path = $app }
    Add-Result '自分でも二重には始められない' ($r.Bad -and $r.Text -match 'すでに操作中') $r.Text

    # 取り消し
    $s.Id++; Send-Line $s (@{ jsonrpc = '2.0'; id = $s.Id; method = 'tools/call'; params = @{ name = 'operate'; arguments = @{ actions = @(@{ type = 'wait'; ms = 1500 }) } } } | ConvertTo-Json -Depth 9 -Compress)
    Start-Sleep -Milliseconds 300
    Send-Line $s "{`"jsonrpc`":`"2.0`",`"method`":`"notifications/cancelled`",`"params`":{`"requestId`":$($s.Id)}}"
    Add-Result '取り消した要求には返事をしない' ($null -ne (Ask $s ping).result)

    # 返す
    $r = Use-Tool $s operate @{ actions = @(@{ type = 'key_down'; keys = 'shift' }) }
    $r = Use-Tool $s finish
    Add-Result '押したままでは返さない' ($r.Bad -and $r.Text -match '押されたまま') $r.Text
    $null = Use-Tool $s operate @{ actions = @(@{ type = 'key_up'; keys = 'shift' }) }
    $r = Use-Tool $s finish
    Add-Result '返せて、アプリは残る' (-not $r.Bad -and (Get-Process -Id $id -ErrorAction Ignore)) $r.Text
    Close-App $id

    # 起動済みの、画像を縮める大きさの窓
    New-Log 'big'
    $big = Start-Process $app -PassThru -WindowStyle Hidden -ArgumentList "--no-activate --exit-after 60000 --log `"$log`""; $ids += $big.Id
    Wait-Layout; $big.Refresh()
    $r = Use-Tool $s list_targets
    Add-Result '起動中のアプリがPIDつきで分かる' ($r.Text -match "pid=$($big.Id) testapp$Bits") ($r.Text -split "`n" -match "pid=$($big.Id)")
    $null = [Swan.Move]::SetWindowPos($big.MainWindowHandle, [IntPtr]::Zero, 10, 10, 1880, 980, 0x14)   # 前面にせず、順番も変えない
    Start-Sleep -Milliseconds 500
    $r = Use-Tool $s start @{ pid = $big.Id }
    Add-Result '起動済みのアプリを始められる' (-not $r.Bad) $r.Text
    $r = Use-Tool $s screenshot; $p = Get-Picture $r
    $m = [regex]::Match($r.Text, '（(\d+) x (\d+)から縮小'); $w = $p.Image.Width; $h = $p.Image.Height
    $tiles = [math]::Ceiling($w / 28) * [math]::Ceiling($h / 28)
    Add-Result '大きな窓は縮めて返す' ($m.Success -and $tiles -le 1568 -and $tiles -gt 1450) "$($m.Value) → ${w}x$h 升目$tiles"
    $l = Read-Layout   # 窓を動かす前の記録なので、動かした分を足す
    $e = 0..3 | ForEach-Object { $l.edit[$_] - $l.main[$_ % 2] + 10 }; $k = $w / [int]$m.Groups[1].Value
    # 入力欄の左上の角のすぐ内側を押す。座標の変換がずれると外れる
    $left = 10 + (1880 - [int]$m.Groups[1].Value) / 2
    foreach ($c in @('左上', ($e[0] + 4), ($e[1] + 4)), @('右下', ($e[2] - 5), ($e[3] - 5))) {
        $null = Use-Tool $s operate @{ image_id = $p.Id; actions = @(@{ type = 'click'; x = [int][math]::Floor(($c[1] - $left) * $k); y = [int][math]::Floor(($c[2] - 10) * $k) }, @{ type = 'key'; keys = 'ctrl+a' }, @{ type = 'text'; text = $c[0] }) }
        $hit = [regex]::Match((Select-String $script:log -Pattern 'WM_LBUTTONDOWN to=edit' | Select-Object -Last 1).Line, ' pt=(-?\d+),(-?\d+)')
        $gap = ([int]$hit.Groups[1].Value - $c[1]), ([int]$hit.Groups[2].Value - $c[2])
        Add-Result "縮めた画像の位置で押せる: 入力欄の$($c[0])" ($hit.Success -and [math]::Abs($gap[0]) -le 1 -and [math]::Abs($gap[1]) -le 1 -and "$(Get-Edit)".EndsWith($c[0])) "狙いとの差 $($gap -join ',')"
    }

    # 人の緊急停止
    & $exe stop | Out-Null
    $r = Use-Tool $s operate @{ actions = @(@{ type = 'text'; text = 'ZZZ' }) }
    Add-Result '人の緊急停止が効き、理由が伝わる' ($r.Bad -and $r.Text -match '停止の指示') $r.Text
    Close-App $big.Id

    # 引き継ぎを待っている間にやめたら、後から注入しない。マウスを捕まえたままのアプリは、引き継げずに待つ
    New-Log 'busy'
    $held = Start-Process $app -PassThru -WindowStyle Hidden -ArgumentList "--no-activate --capture --exit-after 30000 --log `"$log`""; $ids += $held.Id
    Wait-Layout
    foreach ($way in '取り消す', 'サーバーが落ちる') {
        $s = New-Server; $servers += $s
        Send-Line $s (@{ jsonrpc = '2.0'; id = 1; method = 'tools/call'; params = @{ name = 'start'; arguments = @{ pid = $held.Id } } } | ConvertTo-Json -Depth 9 -Compress)
        Start-Sleep -Milliseconds 700
        $control = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($s.P.Id) AND Name='swanize.exe'"
        if ($way -eq '取り消す') { Send-Line $s '{"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}}' } else { Stop-Process -Id $s.P.Id }
        Start-Sleep -Milliseconds 700
        $held.Refresh()
        Add-Result "引き継ぎを待つ間に${way}と、注入せずにやめる" ($control -and -not (Get-Process -Id $control.ProcessId -ErrorAction Ignore) -and -not $held.HasExited -and -not ($held.Modules.ModuleName -match 'swanhook'))
    }
    Close-App $held.Id

    # サーバーの終わり方
    foreach ($way in '入力が閉じる', '強制終了') {
        $s = New-Server; $servers += $s
        $id = Start-App $s "end$($servers.Count)"; $ids += $id
        $control = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($s.P.Id) AND Name='swanize.exe'"
        if ($way -eq '強制終了') { Stop-Process -Id $s.P.Id } else { $s.P.StandardInput.Close() }
        $ended = $s.P.WaitForExit(5000)
        Start-Sleep -Milliseconds 1500
        Add-Result "${way}と、制御側も終わり、アプリは残る" ($ended -and $control -and -not (Get-Process -Id $control.ProcessId -ErrorAction Ignore) -and (Get-Process -Id $id -ErrorAction Ignore))
        Close-App $id
    }
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    foreach ($x in $servers) { if (-not $x.P.HasExited) { $x.P.StandardInput.Close(); if (-not $x.P.WaitForExit(5000)) { Stop-Process -Id $x.P.Id } } }
    foreach ($x in $ids) { Close-App $x }
}
$after = Read-Real
Stop-Process -Id $monitor.Id
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match "testapp$Bits\.exe|swanize\.exe" })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
if ($before.Time -eq $after.Time) { Add-Result '本物のカーソルが動かない' ($before.X -eq $after.X -and $before.Y -eq $after.Y) }
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
$results | Export-Csv -Encoding utf8 -NoTypeInformation "$logs\$Bits.csv"
Save-Failure
