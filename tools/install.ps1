# ビルドした版を、開発用のbin/Releaseとは別の場所に置く。AIのアプリは、こちらのswanize.exe mcpを使う。
# ファイルを写すだけで、自動起動やWindowsの設定には触れない。やめるときは、AIのアプリの登録を外し、このフォルダーを消す。
param([string]$To = "$env:LOCALAPPDATA\Swanizer")
$ErrorActionPreference = 'Stop'
$from = (Resolve-Path "$PSScriptRoot\..\bin\Release").Path
$exe = "$To\bin\Release"   # ログはexeの2つ上のlogsに書かれる
New-Item -ItemType Directory -Force $exe | Out-Null
foreach ($f in 'swanize.exe', 'swaninject32.exe', 'swanhook64.dll', 'swanhook32.dll', 'testapp64.exe', 'testapp32.exe') {
    Copy-Item "$from\$f" $exe   # 使用中なら失敗する。AIのアプリを閉じてからやり直す
}
# 許可の一覧は、すでにあれば上書きしない
if (-not (Test-Path "$exe\targets.txt")) { Copy-Item "$PSScriptRoot\..\targets.txt" $exe }
Copy-Item "$PSScriptRoot\..\LICENSE" $To
Copy-Item "$PSScriptRoot\..\third_party\minhook\LICENSE.txt" "$To\LICENSE-MinHook.txt"
$command = "claude mcp add --scope user swanizer -- `"$exe\swanize.exe`" mcp"
if ($PSUICulture -like 'ja*') { "置きました: $exe"; "許可の一覧: $exe\targets.txt"; 'Claude Codeに登録するには:' }
else { "Installed to: $exe"; "Allowed apps: $exe\targets.txt"; 'To add it to Claude Code:' }
"  $command"
