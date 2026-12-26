// WPFの対象として試す、最小限のアプリ。受け取った操作を記録する。
// 引数: --log <パス> --exit-after <ミリ秒> --no-activate --clip
using System;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace WpfApp;

public static class Program
{
    private static StreamWriter? s_log;

    private static void Record(string kind, string detail)
    {
        var time = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.ffffff", CultureInfo.InvariantCulture);
        s_log?.WriteLine($"{time}\t{kind}\t{detail.Replace('\n', ' ').Replace('\r', ' ')}");
    }

    private static string Bounds(FrameworkElement e)
    {
        var a = e.PointToScreen(new Point(0, 0));
        var b = e.PointToScreen(new Point(e.ActualWidth, e.ActualHeight));
        return $"{(int)a.X},{(int)a.Y},{(int)b.X},{(int)b.Y}";
    }

    [DllImport("user32.dll")]
    private static extern uint GetClipboardSequenceNumber();

    // クリップボードの確認。人のものを書き換えないよう、Swanizerの専用のものに替わっているときだけ試す。
    private static void TryClipboard()
    {
        var mine = GetClipboardSequenceNumber() >> 16 == 0x5357;
        Record("CLIP", $"private={mine}");
        if (!mine) return;
        void Try(string name, Func<bool> test)
        {
            try { Record("CLIP", $"{name}={test()}"); }
            catch (Exception e) { Record("CLIP", $"{name}={e.GetType().Name} 0x{e.HResult:X8} {e.Message}"); }
        }
        Try("empty", () => Clipboard.GetDataObject()?.GetFormats().Length is null or 0);
        foreach (var keep in new[] { true, false })  // コピーした側が終わっても残す指定と、残さない指定
        {
            Try($"data keep={keep}", () =>
            {
                var data = new DataObject();
                data.SetData("Swanizer.Test", "独自の形式");
                data.SetText("文字");
                Clipboard.SetDataObject(data, keep);
                var back = Clipboard.GetDataObject()!;
                return (string)back.GetData("Swanizer.Test") == "独自の形式" && Clipboard.GetText() == "文字";
            });
        }
        Try("image", () =>
        {
            var source = BitmapSource.Create(2, 1, 96, 96, PixelFormats.Bgr32, null, new byte[] { 1, 2, 3, 0, 250, 251, 252, 0 }, 8);
            Clipboard.SetImage(source);
            if (!Clipboard.ContainsImage() || Clipboard.GetImage() is not { PixelWidth: 2 } image) return false;
            var pixels = new byte[8];
            new FormatConvertedBitmap(image, PixelFormats.Bgr32, null, 0).CopyPixels(pixels, 8, 0);
            return pixels[0] == 1 && pixels[4] == 250;
        });
        Try("clear", () => { Clipboard.Clear(); return !Clipboard.ContainsText(); });
        Record("CLIP", "done");
    }

    [STAThread]
    public static void Main(string[] args)
    {
        string? log = null;
        var exitAfter = 0;
        var activate = true;
        var clip = false;
        for (var i = 0; i < args.Length; i++)
        {
            if (args[i] == "--log" && i + 1 < args.Length) log = args[++i];
            else if (args[i] == "--exit-after" && i + 1 < args.Length) exitAfter = int.Parse(args[++i], CultureInfo.InvariantCulture);
            else if (args[i] == "--no-activate") activate = false;
            else if (args[i] == "--clip") clip = true;
        }
        if (log != null)
        {
            var stream = new FileStream(log, FileMode.Create, FileAccess.Write, FileShare.ReadWrite);
            s_log = new StreamWriter(stream, new UTF8Encoding(false)) { AutoFlush = true };
        }
        Record("START", $"pid={Environment.ProcessId}");

        var edit = new TextBox { Height = 60, AcceptsReturn = true, FontSize = 18 };
        edit.TextChanged += (_, _) => Record("EDIT", edit.Text);

        var button = new Button { Content = "ダイアログを開く", Height = 32 };
        var command = new MenuItem { Header = "項目A(_A)" };
        command.Click += (_, _) => Record("MENU", "A");
        var file = new MenuItem { Header = "ファイル(_F)" };
        file.Items.Add(command);
        var menu = new Menu();
        menu.Items.Add(file);

        var box = new Border { Width = 60, Height = 60, Background = Brushes.SteelBlue };
        Canvas.SetLeft(box, 40);
        Canvas.SetTop(box, 40);
        var canvas = new Canvas { Background = Brushes.WhiteSmoke, Height = 200, ClipToBounds = true };
        canvas.Children.Add(box);
        Point? grab = null;
        box.MouseLeftButtonDown += (_, e) => { grab = e.GetPosition(box); box.CaptureMouse(); };
        box.MouseMove += (_, e) =>
        {
            if (grab is not { } g) return;
            var p = e.GetPosition(canvas);
            Canvas.SetLeft(box, p.X - g.X);
            Canvas.SetTop(box, p.Y - g.Y);
        };
        box.MouseLeftButtonUp += (_, _) =>
        {
            grab = null;
            box.ReleaseMouseCapture();
            Record("DRAG", $"{Canvas.GetLeft(box):0},{Canvas.GetTop(box):0}");
        };

        var list = new ListBox { Height = 120 };
        for (var i = 0; i < 100; i++) list.Items.Add($"行 {i}");
        list.AddHandler(ScrollViewer.ScrollChangedEvent, new ScrollChangedEventHandler((_, e) =>
        {
            if (e.VerticalChange != 0) Record("SCROLL", $"{e.VerticalOffset:0}");
        }));

        var panel = new StackPanel();
        foreach (var c in new UIElement[] { menu, edit, button, canvas, list }) panel.Children.Add(c);
        var window = new Window
        {
            Title = "Swanizer WPFテスト", Width = 640, Height = 560, Content = panel, ShowActivated = activate,
        };
        button.Click += (_, _) =>
        {
            Record("DIALOG", "open");
            var dialog = new Window { Title = "ダイアログ", Width = 260, Height = 140, Owner = window };
            var close = new Button { Content = "閉じる", IsDefault = true, Height = 32 };
            close.Click += (_, _) => dialog.Close();
            dialog.Content = close;
            dialog.ShowDialog();
            Record("DIALOG", "closed");
        };
        window.Activated += (_, _) => Record("ACTIVE", "1");
        window.Deactivated += (_, _) => Record("ACTIVE", "0");
        window.PreviewKeyDown += (_, e) => Record("KEY", $"{e.Key} {Keyboard.Modifiers}");
        window.PreviewMouseDown += (_, e) => Record("DOWN", $"{e.ChangedButton}");
        window.PreviewMouseWheel += (_, e) => Record("WHEEL", $"{e.Delta}");
        if (clip) window.ContentRendered += (_, _) => TryClipboard();
        window.ContentRendered += (_, _) => Record("LAYOUT",
            $"menu={Bounds(file)} edit={Bounds(edit)} button={Bounds(button)} box={Bounds(box)} list={Bounds(list)}");
        // 0x100〜0x109: キーと文字のメッセージ。取り出した直後と、窓に届いたときを分けて記録する
        ComponentDispatcher.ThreadFilterMessage += (ref MSG m, ref bool handled) =>
        {
            if (m.message is >= 0x100 and <= 0x109) Record("PUMP", $"{m.message:X} w={m.wParam:X} l={m.lParam:X} handled={handled}");
        };
        window.PreviewTextInput += (_, e) => Record("TEXT", e.Text);
        window.SourceInitialized += (_, _) => ((HwndSource)PresentationSource.FromVisual(window)).AddHook(
            (IntPtr h, int m, IntPtr w, IntPtr l, ref bool handled) =>
            {
                if (m is >= 0x100 and <= 0x109) Record("WINDOW", $"{m:X} w={w:X} l={l:X}");
                return IntPtr.Zero;
            });
        if (exitAfter > 0)
        {
            var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(exitAfter) };
            timer.Tick += (_, _) => Application.Current.Shutdown();
            timer.Start();
        }
        new Application().Run(window);
        Record("EXIT", "0");
    }
}
