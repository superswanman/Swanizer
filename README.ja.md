# Swanizer

[English](README.md)

## これは何？

AIにWindowsアプリを操作させるMCPサーバーです。

「AIと同じPCで作業をしていると、突然AIが操作するウィンドウが出てきて邪魔…」みたいなこと、ありますよね。

Swanizerを使えば、AIが操作中のアプリは最前面に出ないようになるため、マウスやキーボードを普段どおり使えます。カーソルが勝手に動いたりフォーカスを取られたりもしません。
逆に、AIが操作中のアプリを間違ってクリックしたりキーを打ったりしても、アプリには届かないのでAIの邪魔をしないようになっています。

## 必要なもの

- Windows 11 (64bit)

Claude Codeで動作確認しています。stdioのMCPサーバーを使えるアプリなら他でも動くはずですが、試していません。

## インストール

PowerShellで以下を実行してください。

```powershell
Invoke-WebRequest https://github.com/superswanman/Swanizer/releases/latest/download/Swanizer.zip -OutFile "$env:TEMP\Swanizer.zip"
Expand-Archive "$env:TEMP\Swanizer.zip" "$env:LOCALAPPDATA\Swanizer" -Force
claude mcp add --scope user swanizer -- "$env:LOCALAPPDATA\Swanizer\bin\Release\swanize.exe" mcp
```

Claude Code以外のAIアプリでは、`swanize.exe`のフルパスと引数`mcp`を、stdioのMCPサーバーとして登録してください。

更新するときは、AIアプリを閉じてから最初の2行をもう一度実行してください。許可したアプリはそのまま残ります。アンインストールは`claude mcp remove swanizer -s user`を実行して、`%LOCALAPPDATA%\Swanizer`を消すだけです。

### 自分でビルドする場合

Visual Studio 2022 (C++とCMake)が必要です。Developer PowerShell for VS 2022で以下を実行してから、上の`claude mcp add`の行で登録してください。

```powershell
cmake --preset x64
cmake --build --preset x64
cmake --preset x86
cmake --build --preset x86
powershell -ExecutionPolicy Bypass -File tools/install.ps1
```

## 使い方

Claude Codeで「swanizerでExampleを起動して〜して」と頼むだけです。初めてのアプリは、操作を許可するか聞かれるので選んでください。「今後も許可する」を選ぶと、次からは聞かれません。

付属の`testapp64.exe`は許可なしで使えるので、最初はこれで試してみてください。

途中で止めたいときは、PowerShellで以下を実行してください。

```powershell
& "$env:LOCALAPPDATA\Swanizer\bin\Release\swanize.exe" stop
```

アプリが別のプログラムを起動すると、いったん止まることがあります。もう一度頼むと、そのプログラムも許可するか聞かれます。

許可したアプリは`%LOCALAPPDATA%\Swanizer\bin\Release\targets.txt`に保存されます。取り消すときは、その行を消してください。

## 注意点

- 対象アプリにDLLを注入してAPIをフックしているので、アプリが落ちることがあります。作業中のデータは保存してから使ってください。
- アンチチートのあるゲームには使わないでください。BANされる可能性があります。
- アプリの画面はスクリーンショットとしてAIに送信されます。
- `targets.txt`をAIに編集させないでください。許可していないアプリまで操作できてしまいます。
- DLLインジェクションを使うので、ウイルス対策ソフトに検知されるかもしれません。実行ファイルに署名はありません。
- 管理者権限で動いているアプリは操作できません。

## できること

AIが操作中のアプリには、本物の代わりにAI専用のマウスやキーボードを見せています。アプリからは、自分が最前面にいて普通に操作されているように見えます。

- マウスとキーボード: カーソルの位置もキーの状態も、自分が使っているものとは別です。RawInputを使うアプリも操作できます。
- 最前面とフォーカス: アプリが前に出ようとしても、出たつもりになるだけで、実際には出てきません。
- クリップボード: AIがコピーや貼り付けをしても、自分のクリップボードは変わりません。

他のウィンドウに隠れたままでも操作できます。起動中のアプリを途中からAIに任せて、終わったら続きを自分で操作することもできます。

切り離しているのはこれだけで、ファイルの保存や通信は普段どおり行われます。セキュリティ目的のサンドボックスではありません。

## できないこと

- 複数のアプリの同時操作
- ファイルのドラッグ&ドロップ
- スクロールバーのドラッグ (ホイールは使えます)
- 最小化したウィンドウの操作
- IMEでの変換 (日本語の入力自体はできます)
- 高DPI非対応で、Windowsに拡大表示されているアプリの操作

操作中のアプリは、Alt+Tabとタスクバーに出なくなります。終わると戻ります。

## ライセンス

MIT License

[MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause)を使用しています。
