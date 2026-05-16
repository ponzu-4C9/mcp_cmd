# my_cmd

`my_cmd` is a shared Windows terminal bridge for humans and AI agents.

The terminal executable owns a ConPTY-backed PowerShell session that a human can
see and type into. The MCP executable exposes a small tool surface so Claude
Code, Cursor, Codex, or another MCP client can read the visible terminal state
and send input through the same terminal.

## Architecture

```text
MCP client
   |
   | stdio MCP
   v
my_cmd_mcp.exe
   |
   | local named pipe
   v
my_cmd_terminal.exe
   |
   | Windows ConPTY
   v
powershell.exe
```

## Build

Run from PowerShell:

```powershell
.\scripts\build.ps1
```

This creates:

- `build\my_cmd_terminal.exe`
- `build\my_cmd_mcp.exe`

## Run

Start the shared terminal first:

```powershell
.\build\my_cmd_terminal.exe
```

Then configure your MCP client to launch:

```powershell
C:\code\my_cmd\build\my_cmd_mcp.exe
```

The default named pipe is:

```text
\\.\pipe\my_cmd_terminal
```

Override it for both processes with `MY_CMD_PIPE`.

## MCP Tools

- `terminal_read_screen`: Return the current terminal screen approximation.
- `terminal_read_scrollback`: Return recent plain text scrollback.
- `terminal_send_text`: Send literal text to the terminal.
- `terminal_send_key`: Send a named key such as `ENTER`, `CTRL_C`, `UP`, or
  `BACKSPACE`.
- `terminal_wait_for_text`: Wait until text appears on screen or in scrollback.
- `terminal_set_ai_lock`: Temporarily block or allow AI-originated input.

## Current Scope

This is an MVP terminal bridge. It uses ConPTY, supports shared human and AI
input, and keeps a plain-text screen/scrollback model. The VT parser is
deliberately small and should be improved before relying on full-screen TUIs
such as Vim, less, or complex SSH sessions.
