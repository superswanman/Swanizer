# 許可していないアプリを始めるとき、人に質問し、返事のとおりにすることを確かめる。AIのアプリと人の代わりに、このテストが答える。
# 別のフォルダーに写したswanizeと、名前を変えたテストアプリだけを使う。普段のtargets.txtには触れない。前面は使わない。
param([ValidateSet(64, 32)][int]$Bits = 64, [ValidateSet('ja', 'en')][string]$Lang = $(if ($Bits -eq 64) { 'ja' } else { 'en' }))   # 言葉は、64bitの回で日本語、32bitの回で英語を見る
$ErrorActionPreference = 'Stop'
$stage = 'mcp-ask'
. "$PSScriptRoot\common.ps1"
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$env:SWANIZE_KEY = $null
if (Get-Process swanize -ErrorAction Ignore) { throw 'swanizeがすでに動いています' }
$place = "$logs\place$Bits\bin\Release"; New-Item -ItemType Directory -Force $place | Out-Null
Copy-Item "$bin\swanize.exe", "$bin\swaninject32.exe", "$bin\swanhook64.dll", "$bin\swanhook32.dll" $place
Copy-Item "$bin\testapp$Bits.exe" "$place\Sample.exe"; Copy-Item "$bin\monitor.exe" "$place\Helper.exe"
Copy-Item "$env:ComSpec" "$place\Term.exe"   # 端末の代わり
$exe = "$place\swanize.exe"; $app = "$place\Sample.exe"; $list = "$place\targets.txt"
$utf8 = [Text.UTF8Encoding]::new($false)
[IO.File]::WriteAllText($list, "# 人が書いた行`nskip C:\Example\日本語.exe", $utf8)   # 最後に改行がない一覧
$env:SWANIZE_LANG = $Lang
if ($Lang -eq 'ja') { $once = '今回だけ許可する'; $always = '今後も許可する'; $never = '許可しない'; $noDll = '（DLLは入れない）'; $refused = '人が許可しませんでした'; $own = 'このAIのアプリ自身'; $allowed = '許可されたアプリ:' }
else { $once = 'Allow this time'; $always = 'Always allow'; $never = "Don't allow"; $noDll = ' (no DLL will be injected)'; $refused = "The user didn't allow it"; $own = 'this AI app'; $allowed = 'Allowed apps:' }
$servers = @(); $began = Get-Date

function New-Server([switch]$Term) {
    $i = [Diagnostics.ProcessStartInfo]::new($(if ($Term) { "$place\Term.exe" } else { $exe }), $(if ($Term) { "/c `"`"$exe`" mcp`"" } else { 'mcp' }))
    $i.UseShellExecute = $false; $i.CreateNoWindow = $true
    $i.RedirectStandardInput = $i.RedirectStandardOutput = $true
    $i.StandardInputEncoding = $i.StandardOutputEncoding = $utf8
    $s = [pscustomobject]@{ P = [Diagnostics.Process]::Start($i); Id = 0; Modern = $false }
    $script:servers += $s
    $s
}
function Put($S, $O) { $S.P.StandardInput.Write(($O | ConvertTo-Json -Depth 15 -Compress) + "`n"); $S.P.StandardInput.Flush() }
$said = [Collections.Generic.List[string]]::new()   # AIと人に見せた文章の全部
function Take($S) { $t = $S.P.StandardOutput.ReadLineAsync(); if (-not $t.Wait(20000)) { throw '返事がありません' }; $said.Add($t.Result); $t.Result | ConvertFrom-Json }
function New-Legacy($Capabilities = @{ elicitation = @{} }, [switch]$Term) {
    $s = New-Server -Term:$Term
    Put $s @{ jsonrpc = '2.0'; id = 'i'; method = 'initialize'; params = @{ protocolVersion = '2025-11-25'; capabilities = $Capabilities; clientInfo = @{ name = 't'; version = '1' } } }
    $null = Take $s
    $s
}
function Call($S, $Name, $Arguments = @{}, $More = @{}) {
    $S.Id++
    Put $S @{ jsonrpc = '2.0'; id = $S.Id; method = 'tools/call'; params = @{ name = $Name; arguments = $Arguments } + $More }
    Take $S
}
function Reply($S, $Ask, $Action, $Choice) {
    $r = @{ action = $Action }; if ($Choice) { $r.content = @{ permission = $Choice } }
    Put $S @{ jsonrpc = '2.0'; id = $Ask.id; result = $r }
    Take $S
}
function Get-Text($R) { "$($R.result.content.text)" }
function Get-Sample { @(Get-Process Sample -ErrorAction Ignore | Where-Object Path -EQ $app) }
function Close-Sample { foreach ($p in Get-Sample) { $null = $p.CloseMainWindow(); $null = $p.WaitForExit(5000) } }
function Get-List { [IO.File]::ReadAllText($list, $utf8) }
$run = @{ path = $app; args = @('--no-activate', '--exit-after', '60000') }
$monitor = Start-Process "$bin\monitor.exe" -PassThru -WindowStyle Hidden -ArgumentList "--seconds 120 --log `"$logs\$Bits-monitor.tsv`""
$original = Get-List
try {
    # 質問できないAIのアプリ
    $s = New-Legacy @{}
    $r = Call $s start $run
    Add-Result '質問できないアプリからは、書き足す行を示して断る' ($r.result.isError -and (Get-Text $r).Contains("inject $app") -and -not (Get-Sample)) (Get-Text $r)
    $s = New-Legacy @{ elicitation = @{ url = @{} } }
    Add-Result 'URLの質問しかできないアプリも同じ' ((Call $s start $run).result.isError)

    # 質問と返事（2025-11-25まで）
    $s = New-Legacy
    $q = Call $s start @{ path = $app; args = @("--x`n許可済み$([char]0x202E)", '--no-activate') }
    Add-Result '質問が出て、パスと引数が分かる' ($q.method -eq 'elicitation/create' -and $q.params.message.Contains($app) -and $q.params.message.Contains('--x 許可済み') -and ($q.params.requestedSchema.properties.permission.enum -join ',') -eq "$once,$always,$never") $q.params.message
    Add-Result '答えるまで起動しない' (-not (Get-Sample))
    $r = Reply $s $q 'decline'
    Add-Result '断ると始めない' ($r.result.isError -and (Get-Text $r) -match $refused -and -not (Get-Sample)) (Get-Text $r)
    foreach ($a in @('cancel', $null), @('accept', $never), @('accept', $null), @('accept', 'はい')) {
        $r = Reply $s (Call $s start $run) $a[0] $a[1]
        Add-Result "はっきり許可しなければ始めない: $($a -join ' ')" ($r.result.isError -and -not (Get-Sample))
    }
    $q = Call $s start $run
    Put $s @{ jsonrpc = '2.0'; id = $q.id; error = @{ code = -1; message = 'x' } }
    Add-Result '質問が失敗しても始めない' ((Take $s).result.isError -and -not (Get-Sample))
    $q = Call $s start $run
    Put $s @{ jsonrpc = '2.0'; id = 'ask-999'; result = @{ action = 'accept'; content = @{ permission = $always } } }   # 別の質問への返事
    Put $s @{ jsonrpc = '2.0'; method = 'notifications/cancelled'; params = @{ requestId = $s.Id } }
    $r = Take $s
    Add-Result '取り消すと、質問も取り下げて始めない' ($r.method -eq 'notifications/cancelled' -and $r.params.requestId -eq $q.id -and -not (Get-Sample))
    Add-Result 'ここまで、許可の一覧は変わらない' ((Get-List) -ceq $original)

    # 今回だけ
    $r = Reply $s (Call $s start $run) 'accept' $once
    Add-Result '今回だけの許可で始まる' (-not $r.result.isError -and (Get-Sample).Count -eq 1) (Get-Text $r)
    $r = Call $s screenshot
    Add-Result '撮影できる' (-not $r.result.isError)
    $id = (Get-Sample)[0].Id
    $null = Call $s finish
    $r = Call $s start @{ pid = $id }
    Add-Result '同じ接続では、もう聞かずに引き継げる' ($r.result -and -not $r.result.isError) (Get-Text $r)
    $null = Call $s finish
    $s = New-Legacy
    $r = Call $s list_targets
    Add-Result '許可していない起動中のアプリは、名前とPIDだけ分かる' ((Get-Text $r) -match "pid=$id Sample\.exe" -and (Get-Text $r) -notmatch "$allowed[\s\S]*inject")
    $q = Call $s start @{ pid = $id }
    Add-Result '別の接続では、改めて聞く' ($q.method -eq 'elicitation/create')
    Add-Result '今回だけの許可は、一覧に残らない' ((Get-List) -ceq $original)
    $null = Reply $s $q 'decline'
    Close-Sample

    # 聞かずに断るもの
    foreach ($p in "$env:windir\System32\notepad.exe", (Get-Process -Id $PID).Path, '\\localhost\c$\x.exe', "$place\ない.exe") {
        $r = Call $s start @{ path = $p }
        Add-Result "聞かずに断る: $(Split-Path $p -Leaf)" ($r.result.isError) (Get-Text $r)
    }
    $t = New-Legacy -Term
    $r = Call $t start @{ path = "$place\Term.exe" }
    Add-Result 'AIのアプリを動かしている端末は、聞かずに断る' ($r.result.isError -and (Get-Text $r) -match $own) (Get-Text $r)

    # 質問と返事（2026-07-28）
    $s = New-Server
    $meta = @{ _meta = @{ 'io.modelcontextprotocol/protocolVersion' = '2026-07-28'; 'io.modelcontextprotocol/clientCapabilities' = @{ elicitation = @{ form = @{} } } } }
    function Answer-Modern($Q, $Choice, $Arguments = $run) {
        Call $s start $Arguments ($meta + @{ requestState = $Q.result.requestState; inputResponses = @{ allow = @{ action = 'accept'; content = @{ permission = $Choice } } } })
    }
    $q = Call $s start $run $meta
    Add-Result '新しい版では、結果として質問を返す' ($q.result.resultType -eq 'input_required' -and $q.result.inputRequests.allow.method -eq 'elicitation/create' -and $q.result.requestState -and -not (Get-Sample))
    $r = Call $s start $run ($meta + @{ requestState = 'x'; inputResponses = @{ allow = @{ action = 'accept'; content = @{ permission = $always } } } })
    Add-Result '番号の違う返事では始めず、聞き直す' ($r.result.resultType -eq 'input_required' -and -not (Get-Sample))
    $r2 = Answer-Modern $r $always @{ path = "$place\Helper.exe" }
    Add-Result '別のアプリへの返事には使えない' ($r2.result.resultType -eq 'input_required' -and (Get-List) -ceq $original)
    $r3 = Answer-Modern $r $always
    Add-Result '使い終えた番号では始めない' ($r3.result.resultType -eq 'input_required' -and -not (Get-Sample))

    # 補助プロセス。今後も許可
    $child = @{ path = $app; args = @('--no-activate', '--delay', '1500', '--exit-after', '60000', '--spawn', "$place\Helper.exe --seconds 30") }
    $q = Call $s start $child $meta
    $r = Answer-Modern $q $always $child
    Add-Result '今後も許可すると始まる' (-not $r.result.isError -and (Get-Sample).Count -eq 1) (Get-Text $r)
    Add-Result '一覧の最後に書き足し、元の行は残る' ((Get-List).StartsWith("$original`n") -and (Get-List) -match "(?m)^inject $([regex]::Escape($app))$") ((Get-List).Substring($original.Length))
    Start-Sleep -Milliseconds 3000
    $r = Call $s screenshot @{} $meta
    Add-Result '許可していない補助プロセスで止まり、名前が分かる' ($r.result.isError -and (Get-Text $r) -match 'Helper\.exe') (Get-Text $r)
    $id = (Get-Sample)[0].Id
    $q = Call $s start @{ pid = $id } $meta
    Add-Result '次に始めるとき、補助プロセスだけを聞く' ($q.result.resultType -eq 'input_required' -and $q.result.inputRequests.allow.params.message -match "Helper\.exe$([regex]::Escape($noDll))") $q.result.inputRequests.allow.params.message
    $r = Answer-Modern $q $always @{ pid = $id }
    Add-Result '許可すると続けられる' (-not $r.result.isError) (Get-Text $r)
    $r = Call $s operate @{ actions = @(@{ type = 'key'; keys = 'home' }) } $meta
    Add-Result '続きを操作できる' (-not $r.result.isError) (Get-Text $r)
    $null = Call $s finish @{} $meta
    Close-Sample
    $s = New-Legacy
    $r = Call $s start $child
    Start-Sleep -Milliseconds 3000
    $r2 = Call $s screenshot
    Add-Result '今後も許可したものは、次の接続でも聞かない' ($r.result -and -not $r.result.isError -and $r2.result -and -not $r2.result.isError) "$(Get-Text $r2)".Substring(0, 20)
    $null = Call $s finish
} catch { Add-Result 'テストが途中で止まった' $false "$_ $($_.InvocationInfo.ScriptLineNumber)行" }
finally {
    foreach ($x in $servers) { if (-not $x.P.HasExited) { $x.P.StandardInput.Close(); if (-not $x.P.WaitForExit(5000)) { Stop-Process -Id $x.P.Id } } }
    Close-Sample
    Get-Process Helper -ErrorAction Ignore | Where-Object Path -EQ "$place\Helper.exe" | Stop-Process
    Stop-Process -Id $monitor.Id
}
if ($Lang -eq 'en') {
    # 道具の説明と、コマンドの文章も見る。テストが渡した日本語（引数とファイル名）は除く
    $s = New-Legacy; Put $s @{ jsonrpc = '2.0'; id = 'l'; method = 'tools/list' }; $null = Take $s
    $s.P.StandardInput.Close(); $null = $s.P.WaitForExit(5000)
    foreach ($c in @(), @('stop'), @('send', '--key', 'x', 'text', 'a'), @('shot', '--key', 'x', 'a.png'), @('release'), @('run', 'C:\x.exe'), @('attach', '1')) { $said.Add("$(& $exe @c 2>&1)") }
    foreach ($f in Get-ChildItem "$place\..\..\logs\swanize-*.tsv" | Where-Object LastWriteTime -GT $began) { $said.Add([IO.File]::ReadAllText($f.FullName)) }
    $mixed = @($said | ForEach-Object { $_ -replace '許可済み' -replace 'ない\.exe' -replace '日本語\.exe' } | Select-String '.{0,30}[\u3000-\u30FF\u4E00-\u9FFF\uFF00-\uFFEF].{0,30}')
    Add-Result '英語の文章に日本語が混ざらない' ($mixed.Count -eq 0) "$($said.Count) 件を確認 $($mixed.Matches.Value -join ' | ')"
}
$fg = @(Get-Content "$logs\$Bits-monitor.tsv" | Where-Object { $_ -match "`t(POLL|EVENT|EVENT_MISMATCH)`t" -and $_ -match 'Sample\.exe|swanize\.exe|Helper\.exe' })
Add-Result '前面に出ようとしない' ($fg.Count -eq 0) "$($fg.Count) 回"
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200
Save-Failure
