# Swanizer

[日本語](README.ja.md)

## What's this?

An MCP server that lets AI operate Windows apps.

Ever been working on the same PC as an AI, only to have the window it's using suddenly pop up in your way?

With Swanizer, the app the AI is using doesn't come to the front, so you can keep using your mouse and keyboard as usual. It doesn't move your cursor or steal focus either.
And if you click or type on that app by mistake, the input doesn't reach it, so you won't disturb the AI.

## Requirements

- Windows 11 (64-bit)

Tested with Claude Code. Other apps that support stdio MCP servers should work too, but I haven't tried them.

## Installation

Run these in PowerShell.

```powershell
Invoke-WebRequest https://github.com/superswanman/Swanizer/releases/latest/download/Swanizer.zip -OutFile "$env:TEMP\Swanizer.zip"
Expand-Archive "$env:TEMP\Swanizer.zip" "$env:LOCALAPPDATA\Swanizer" -Force
claude mcp add --scope user swanizer -- "$env:LOCALAPPDATA\Swanizer\bin\Release\swanize.exe" mcp
```

For other AI apps, register `swanize.exe` by its full path as a stdio MCP server, with `mcp` as the argument.

To update, close your AI app and run the first two lines again. The apps you allowed are kept. To uninstall, run `claude mcp remove swanizer -s user` and delete `%LOCALAPPDATA%\Swanizer`.

### Building it yourself

You need Visual Studio 2022 (C++ and CMake). Run these in Developer PowerShell for VS 2022, then register it with the `claude mcp add` line above.

```powershell
cmake --preset x64
cmake --build --preset x64
cmake --preset x86
cmake --build --preset x86
powershell -ExecutionPolicy Bypass -File tools/install.ps1
```

## Usage

Just ask Claude Code something like "Use swanizer to start Example and ...". The first time you use an app, you'll be asked whether to allow it. Choose "Always allow" and you won't be asked again.

The bundled `testapp64.exe` works without permission, so try that first.

To stop the AI partway through, run this in PowerShell.

```powershell
& "$env:LOCALAPPDATA\Swanizer\bin\Release\swanize.exe" stop
```

Swanizer may stop when the app starts another program. Ask Claude Code again, and you'll be asked whether to allow that program too.

Allowed apps are saved in `%LOCALAPPDATA%\Swanizer\bin\Release\targets.txt`. To revoke permission, delete the line.

## Notes

- It injects a DLL into the target app and hooks its APIs, so the app may crash. Save your work first.
- Don't use it with games that have anti-cheat. You may get banned.
- Screenshots of the app are sent to the AI.
- Don't let the AI edit `targets.txt`. It could then control apps you didn't allow.
- Antivirus software may flag it because it uses DLL injection. The executables are not code-signed.
- It can't control apps running as administrator.

## What it can do

While the AI is using an app, the app sees a mouse and keyboard that belong only to the AI instead of the real ones. As far as the app can tell, it's in the foreground and being used normally.

- Mouse and keyboard: The cursor position and key states are separate from yours. Apps that use Raw Input work too.
- Foreground and focus: When the app tries to come to the front, it thinks it did, but it actually stays where it is.
- Clipboard: The AI can copy and paste without changing your clipboard.

It works even when the app is covered by other windows. You can also hand a running app over to the AI, and pick up where it left off when it's done.

That's all it isolates. The app still saves files and uses the network as usual, so this is not a security sandbox.

## What it can't do

- Control more than one app at a time
- Drag and drop files
- Drag scroll bars (the wheel works)
- Control minimized windows
- IME conversion (Japanese text itself can be entered)
- Control apps that aren't DPI-aware and are scaled by Windows

The app disappears from Alt+Tab and the taskbar while the AI is using it, and comes back when it's done.

Messages are in English or Japanese, depending on your Windows display language. Source comments and tests are in Japanese.

## License

MIT License

Uses [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause).
