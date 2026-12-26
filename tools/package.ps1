# Releaseに載せるzipを作る。先にx64とx86の両方をビルドしておく。%LOCALAPPDATA%\Swanizerに展開すると、install.ps1と同じ配置になる。
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..").Path
$work = "$root\out\package"; $zip = "$root\out\Swanizer.zip"
if (Test-Path $work) { Remove-Item -Recurse $work }
New-Item -ItemType Directory -Force "$work\bin\Release" | Out-Null
foreach ($f in 'swanize.exe', 'swaninject32.exe', 'swanhook64.dll', 'swanhook32.dll', 'testapp64.exe', 'testapp32.exe') {
    Copy-Item "$root\bin\Release\$f" "$work\bin\Release"
}
# targets.txtは入れない。上書きで更新しても、許可したアプリが残るようにするため。なければ、許可したときに作られる
Copy-Item "$root\LICENSE", "$root\README.md", "$root\README.ja.md" $work
Copy-Item "$root\third_party\minhook\LICENSE.txt" "$work\LICENSE-MinHook.txt"
# Windows標準のPowerShellのCompress-Archiveは、区切りが\の、規格に合わないzipを作るので使わない
if (Test-Path $zip) { Remove-Item $zip }
& "$env:SystemRoot\System32\tar.exe" -a -cf $zip -C $work (Get-ChildItem $work).Name
if ($LASTEXITCODE) { throw 'zipを作れません' }
Get-FileHash $zip | Format-List Path, Hash
