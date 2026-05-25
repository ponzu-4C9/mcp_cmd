# my_cmd

`my_cmd` は、人間と AI エージェントが同じ Windows ターミナルを共有して操作するためのブリッジです。

ターミナル実行ファイルは、ConPTY によって動作する PowerShell セッションを保持します。人間はその画面を見ながら直接入力できます。MCP 実行ファイルは小さなツール群を公開し、Claude Code、Cursor、Codex、その他の MCP クライアントが、表示中のターミナル状態を読み取ったり、同じターミナルへ入力を送ったりできるようにします。

## アーキテクチャ

```text
MCP クライアント
   |
   | stdio MCP
   v
my_cmd_mcp.exe
   |
   | ローカル名前付きパイプ
   v
my_cmd_terminal.exe
   |
   | Windows ConPTY
   v
powershell.exe
```

## ビルド

PowerShell から実行します。

```powershell
.\scripts\build.ps1
```

次のファイルが作成されます。

- `build\my_cmd_terminal.exe`
- `build\my_cmd_mcp.exe`

## 実行

まず共有ターミナルを起動します。

```powershell
.\build\my_cmd_terminal.exe
```

このウィンドウのタイトルバーには、これが my_cmd 共有ターミナルであることと MCP の接続状態が常時表示されます（普通の PowerShell ウィンドウと区別できます）。

```text
my_cmd shared terminal | MCP: ● 接続中 (12 req, last 2s ago)
my_cmd shared terminal | MCP: ◐ 待機中 (12 req, last 4s ago)
my_cmd shared terminal | MCP: ○ 未接続 (12 req, last 30s ago)
```

- `● 接続中`: MCP クライアント（例: Codex）がパイプに接続中。MCP サーバーは接続を常駐させるため、要求していなくても接続している間は表示が安定します
- `◐ 待機中`: 接続は無いが直近 5 秒以内に AI 要求あり（接続/切断の過渡）
- `○ 未接続`: 接続なし・要求なし
- カッコ内は累計要求数と最後の要求からの経過時間

PowerShell がタイトルを上書きしないよう、OSC タイトル列はコンソール出力から除去しています（色などの表示には影響しません）。

次に、MCP クライアント側で以下を起動するように設定します。

```powershell
C:\code\my_cmd\build\my_cmd_mcp.exe
```

既定の名前付きパイプは次のとおりです。

```text
\\.\pipe\my_cmd_terminal
```

`MY_CMD_PIPE` を設定すると、両方のプロセスで使用する名前付きパイプを変更できます。

## MCP ツール

- `my_cmd_status`: MCP サーバーから `my_cmd_terminal.exe` へ接続できるか確認します。
- `my_cmd_run_command`: 1 つのコマンドを共有シェルで実行し、そのコマンドの出力と終了コードだけを **1 往復** で返します。コマンド実行はこれを優先してください（`send_text`＋`wait_for_text`＋`read_screen` の 3 往復を 1 往復に短縮）。セッション状態は呼び出し間で保持されます。
- `my_cmd_read_screen`: 現在表示されている my_cmd 共有ターミナル画面の近似テキストを返します。
- `my_cmd_read_scrollback`: 直近のプレーンテキストのスクロールバックを返します。
- `my_cmd_send_text`: 指定した文字列をそのまま my_cmd 共有ターミナルへ送信します。
- `my_cmd_send_key`: `ENTER`、`CTRL_C`、`UP`、`BACKSPACE` などの名前付きキーを送信します。
- `my_cmd_wait_for_text`: 指定した文字列が画面またはスクロールバックに現れるまで待機します。
- `my_cmd_set_ai_lock`: AI 由来の入力を一時的にブロック、または許可します。

Codex Desktop に内蔵されているスレッド端末と混同しないように、MCP ツール名は `my_cmd_` プレフィックス付きにしています。AI に依頼するときは、まず `my_cmd_status` を使って接続状態を確認させてください。

## 現在の範囲

これは MVP 段階のターミナルブリッジです。ConPTY を使用し、人間と AI の共有入力に対応し、プレーンテキストの画面モデルとスクロールバックモデルを保持します。

VT パーサーは意図的に小さく作っています。そのため、Vim、less、複雑な SSH セッションのような全画面 TUI に本格的に依存する前に、パーサーの改善が必要です。
