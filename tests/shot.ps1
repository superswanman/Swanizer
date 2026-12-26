# テストが共用する、撮影と、対象を覆う窓。common.ps1の後に読み込む。
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -ReferencedAssemblies System.Windows.Forms, System.Windows.Forms.Primitives, System.ComponentModel.Primitives, System.Drawing.Common, System.Drawing.Primitives @"
using System; using System.Drawing; using System.Drawing.Imaging; using System.Runtime.InteropServices;
public class CoverForm : System.Windows.Forms.Form { protected override bool ShowWithoutActivation { get { return true; } }
  // 最前面、アクティブにしない。ツール窓にすると、隠れたかの判定から外すアプリがありうるので、普通の窓にする
  protected override System.Windows.Forms.CreateParams CreateParams { get { var p = base.CreateParams; p.ExStyle |= 0x08000008; return p; } } }
public static class Px {
  [DllImport("user32.dll")] static extern IntPtr WindowFromPoint(Point p);
  [DllImport("user32.dll")] static extern bool SetProcessDpiAwarenessContext(IntPtr c);
  [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);
  public static bool Covers(IntPtr h, int l, int t, int r, int b) {
    for (int i = 0; i < 20; i++) for (int j = 0; j < 20; j++)
      if (WindowFromPoint(new Point(l + (r - l - 1) * i / 19, t + (b - t - 1) * j / 19)) != h) return false;
    return true; }
  static int[] Read(Bitmap m) { var d = m.LockBits(new Rectangle(0, 0, m.Width, m.Height), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
    var p = new int[m.Width * m.Height]; Marshal.Copy(d.Scan0, p, 0, p.Length); m.UnlockBits(d); return p; }
  // 範囲内で、条件に合う点の数。kind: 0=覆いの色、1=暗い点、2=明るい点
  public static int Count(Bitmap m, int l, int t, int r, int b, int kind) { int n = 0; var p = Read(m);
    for (int y = Math.Max(0, t); y < Math.Min(m.Height, b); y++) for (int x = Math.Max(0, l); x < Math.Min(m.Width, r); x++) {
      Color c = Color.FromArgb(p[y * m.Width + x]); int s = c.R + c.G + c.B;
      if (kind == 0 ? c.R > 240 && c.G < 20 && c.B > 240 : kind == 1 ? s < 150 : s > 700) n++; } return n; }
  // 範囲内で、色がはっきり違う点の割合（%）。大きさが違えば-1
  public static double Diff(Bitmap a, Bitmap b, int l, int t, int r, int bt) { if (a.Size != b.Size) return -1; int n = 0, all = 0; var p = Read(a); var q = Read(b);
    for (int y = Math.Max(0, t); y < Math.Min(a.Height, bt); y++) for (int x = Math.Max(0, l); x < Math.Min(a.Width, r); x++) { all++;
      Color c = Color.FromArgb(p[y * a.Width + x]), d = Color.FromArgb(q[y * a.Width + x]);
      if (Math.Abs(c.R - d.R) + Math.Abs(c.G - d.G) + Math.Abs(c.B - d.B) > 30) n++; } return all == 0 ? -1 : Math.Round(100.0 * n / all, 3); }
}
"@
$null = [Px]::SetThreadDpiAwarenessContext([IntPtr]-4)   # 座標は物理ピクセルで扱う

function Shot($Name, [string[]]$Area = @()) {
    $path = "$logs\$Bits-$Name.png"; Remove-Item $path -ErrorAction Ignore
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $text = @(& "$bin\swanize.exe" shot $path @Area 2>&1 | ForEach-Object { "$_" })
    $s = [pscustomobject]@{ Code = $LASTEXITCODE; Text = $text; Ms = $watch.ElapsedMilliseconds; X = 0; Y = 0; Image = $null; Windows = @($text -match '^window') }
    if (-not $s.Code) {
        $s.X, $s.Y = [int[]]((($text -match '^left_top')[0] -split "`t")[1] -split ' ')
        $file = [Drawing.Image]::FromFile($path); $s.Image = [Drawing.Bitmap]::new($file); $file.Dispose()
    }
    $s
}
function In-Shot($Shot, $R, $Kind) { [Px]::Count($Shot.Image, $R[0] - $Shot.X, $R[1] - $Shot.Y, $R[2] - $Shot.X, $R[3] - $Shot.Y, $Kind) }
function Pump([int]$Ms) { $w = [Diagnostics.Stopwatch]::StartNew(); while ($w.ElapsedMilliseconds -lt $Ms) { [Windows.Forms.Application]::DoEvents(); Start-Sleep -Milliseconds 10 } }
# 画像に写った窓の全体を覆う窓を出す。前面は取らない
function New-Cover($Shot) {
    $c = [CoverForm]@{ FormBorderStyle = 'None'; StartPosition = 'Manual'; ShowInTaskbar = $false; BackColor = 'Magenta'; AutoScaleMode = 'None' }
    $c.Bounds = [Drawing.Rectangle]::new($Shot.X - 10, $Shot.Y - 10, $Shot.Image.Width + 20, $Shot.Image.Height + 20)
    $c.Show(); $c
}
