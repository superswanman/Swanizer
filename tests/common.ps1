# テストが共用する関数。呼び出し側で$Bitsと$stageを決めてから読み込む。
[Console]::OutputEncoding = [Text.Encoding]::UTF8   # swanizeの出力を文字化けさせずに読む
Add-Type -Namespace Swan -Name Native -MemberDefinition @'
[StructLayout(LayoutKind.Sequential)] public struct P { public int X, Y; }
[StructLayout(LayoutKind.Sequential)] public struct L { public uint Size, Time; }
[DllImport("user32.dll")] public static extern bool GetCursorPos(out P p);
[DllImport("user32.dll")] public static extern bool GetLastInputInfo(ref L l);
[DllImport("user32.dll")] public static extern bool PrintWindow(System.IntPtr h, System.IntPtr dc, uint flags);
'@
. "$PSScriptRoot\key.ps1"
$bin = (Resolve-Path ($env:SWANIZER_TEST_BIN ?? (Join-Path $PSScriptRoot '..\bin\Release'))).Path   # 別の場所に置いた版も試せる
$env:SWANIZE_LOG = '1'   # 既定では残さないログを、テストの判定に使う
$env:SWANIZE_LANG = 'ja'   # 文面の照合は日本語で行う。英語はmcp-ask.ps1の32bitの回で見る
$logs = Join-Path $PSScriptRoot "..\logs\$stage"
New-Item -ItemType Directory -Force $logs | Out-Null
$logs = (Resolve-Path $logs).Path
$results = [Collections.Generic.List[object]]::new()

function Add-Result($Name, [bool]$Ok, $Detail = '') {
    $results.Add([pscustomobject]@{ Bits = $Bits; 項目 = $Name; 判定 = $(if ($Ok) { '合格' } else { '不合格' }); 詳細 = $Detail })
}
function Read-Real {
    $p = [Swan.Native+P]::new(); $l = [Swan.Native+L]::new(); $l.Size = 8
    [void][Swan.Native]::GetCursorPos([ref]$p); [void][Swan.Native]::GetLastInputInfo([ref]$l)
    [pscustomobject]@{ X = $p.X; Y = $p.Y; Time = $l.Time }
}
function Read-Log { Get-Content $script:log }
function Read-Layout {
    $line = (Select-String $script:log -Pattern "`tLAYOUT`t" | Select-Object -Last 1).Line
    $map = @{}
    foreach ($part in ($line -split "`t")[2] -split ' ') {
        $name, $value = $part -split '='
        $map[$name] = [int[]]($value -split ',')
    }
    $map
}
function Send {
    [CmdletBinding()] param([Parameter(Mandatory)][string[]]$Ops)  # 余った引数を黙って捨てない
    $out = & "$bin\swanize.exe" send @Ops 2>&1
    if ($LASTEXITCODE) { Add-Result "送信: $($Ops -join ' ')" $false "$out" }
    Start-Sleep -Milliseconds 60
}
# 不合格の回は、次の実行で上書きされないように記録を別に残し、終了コード1で知らせる。
function Save-Failure {
    if (-not ($results | Where-Object 判定 -EQ '不合格')) { return }
    $keep = Join-Path (Split-Path $logs) ("failed\$stage-$Bits-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
    New-Item -ItemType Directory -Force $keep | Out-Null
    Copy-Item "$logs\*" $keep -Recurse
    Write-Host "不合格の記録を残しました: $keep"
    exit 1
}
