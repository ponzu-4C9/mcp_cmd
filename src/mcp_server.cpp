#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"

using mini_json::Json;

namespace {

std::wstring get_env_wide(const wchar_t* name) {
    DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return L"";
    }
    std::wstring value(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    value.resize(written);
    return value;
}

std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty()) {
        return "";
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return "";
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring default_pipe_name() {
    std::wstring from_env = get_env_wide(L"MY_CMD_PIPE");
    if (!from_env.empty()) {
        return from_env;
    }
    return L"\\\\.\\pipe\\my_cmd_terminal";
}

// The MCP stdio transport is newline-delimited JSON: one JSON-RPC message
// per line terminated by '\n', with no embedded newlines and no headers.
// Older drafts / LSP-style clients use "Content-Length:" framing, so we
// auto-detect the inbound framing and reply using the same style.
enum class Framing { Ndjson, Lsp };

Framing g_framing = Framing::Ndjson;

bool read_stdin_byte(char& ch) {
    DWORD read = 0;
    HANDLE input = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin)));
    BOOL ok = ReadFile(input, &ch, 1, &read, nullptr);
    return ok && read == 1;
}

// Reads one line terminated by '\n'. Strips a trailing '\r'.
// Returns false only on EOF with no data read.
bool read_line(std::string& line) {
    line.clear();
    char ch = 0;
    bool any = false;
    while (read_stdin_byte(ch)) {
        any = true;
        if (ch == '\n') {
            break;
        }
        if (ch != '\r') {
            line.push_back(ch);
        }
    }
    return any;
}

bool read_exact(std::string& body, size_t length) {
    body.assign(length, '\0');
    size_t offset = 0;
    while (offset < length) {
        DWORD read = 0;
        DWORD to_read = static_cast<DWORD>(std::min<size_t>(length - offset, 4096));
        HANDLE input = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin)));
        BOOL ok = ReadFile(input, body.data() + offset, to_read, &read, nullptr);
        if (!ok || read == 0) {
            return false;
        }
        offset += read;
    }
    return true;
}

bool read_mcp_message(std::string& body) {
    std::string line;
    // Skip blank lines between messages.
    while (true) {
        if (!read_line(line)) {
            return false;
        }
        if (!line.empty()) {
            break;
        }
    }

    std::string lower = line;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    const std::string prefix = "content-length:";
    if (lower.rfind(prefix, 0) == 0) {
        // LSP-style framing: parse headers, then read an exact-length body.
        g_framing = Framing::Lsp;
        size_t content_length = static_cast<size_t>(std::stoul(line.substr(prefix.size())));
        while (read_line(line) && !line.empty()) {
            // Consume any additional headers up to the blank separator line.
        }
        if (content_length == 0) {
            return false;
        }
        return read_exact(body, content_length);
    }

    // Newline-delimited JSON: the line itself is the whole message.
    g_framing = Framing::Ndjson;
    body = line;
    return true;
}

void write_all(const char* data, size_t remaining) {
    HANDLE output = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdout)));
    while (remaining > 0) {
        DWORD written = 0;
        DWORD to_write = static_cast<DWORD>(std::min<size_t>(remaining, 4096));
        if (!WriteFile(output, data, to_write, &written, nullptr) || written == 0) {
            return;
        }
        data += written;
        remaining -= written;
    }
}

void send_mcp_message(const Json& message) {
    std::string body = mini_json::dump(message);
    std::string framed;
    if (g_framing == Framing::Lsp) {
        framed = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    } else {
        framed = body + "\n";
    }
    write_all(framed.data(), framed.size());
}

Json make_error(const Json& id, int code, const std::string& message) {
    return mini_json::object({
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error", mini_json::object({
            {"code", code},
            {"message", message},
        })},
    });
}

Json text_content(const std::string& text) {
    return mini_json::object({
        {"type", "text"},
        {"text", text},
    });
}

class BridgeClient {
public:
    explicit BridgeClient(std::wstring pipe_name) : pipe_name_(std::move(pipe_name)) {}

    ~BridgeClient() { drop_connection(); }

    // Holds a single pipe connection open for the lifetime of this MCP
    // server process and reuses it across every tool call. This removes the
    // per-call connect/teardown (and the sandbox ACCESS_DENIED retry/sleep)
    // and lets the terminal show a stable "connected" indicator. On any I/O
    // error the connection is dropped and re-established once.
    Json call(const std::string& method, const Json& params) {
        std::lock_guard<std::mutex> guard(call_mu_);
        Json req = mini_json::object({
            {"id", next_id_++},
            {"method", method},
            {"params", params},
        });
        std::string line = mini_json::dump(req) + "\n";

        std::string transport_error;
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::string response;
            try {
                // Transport region: any failure here means a broken/stale
                // connection -> drop and retry once.
                ensure_connected();
                DWORD written = 0;
                if (!WriteFile(pipe_, line.data(), static_cast<DWORD>(line.size()),
                               &written, nullptr)) {
                    throw std::runtime_error("failed to write to terminal bridge");
                }
                response = read_line(pipe_);
            } catch (const std::exception& ex) {
                transport_error = ex.what();
                drop_connection();
                continue;
            }
            // Got a response on a healthy connection. A parse failure means
            // the stream desynced -> reconnect; a bridge-level {ok:false}
            // is a valid answer -> surface it and keep the connection.
            Json parsed;
            try {
                parsed = mini_json::parse(response);
            } catch (const std::exception& ex) {
                transport_error = ex.what();
                drop_connection();
                continue;
            }
            if (!parsed.at("ok").as_bool(false)) {
                throw std::runtime_error(
                    parsed.at("error").as_string_or("terminal bridge error"));
            }
            return parsed.at("result");
        }
        throw std::runtime_error(transport_error.empty()
                                     ? "terminal bridge call failed"
                                     : transport_error);
    }

    Json status() {
        Json::object result{
            {"server", "my_cmd_mcp"},
            {"pipe", wide_to_utf8(pipe_name_)},
            {"terminal_running", false},
            {"message", "my_cmd_terminal.exe is not reachable. Start C:\\code\\my_cmd\\build\\my_cmd_terminal.exe first."},
        };
        try {
            std::lock_guard<std::mutex> guard(call_mu_);
            ensure_connected();  // opens and keeps the persistent connection
            result["terminal_running"] = true;
            result["message"] = "my_cmd_terminal.exe is reachable through the named pipe.";
        } catch (const std::exception& ex) {
            result["last_error"] = ex.what();
            result["win32_error"] = static_cast<int>(last_open_error_);
            if (last_open_error_ == ERROR_ACCESS_DENIED) {
                result["hint"] =
                    "Access denied opening the pipe. The terminal and this MCP server are "
                    "likely running under different Windows accounts or integrity levels. "
                    "Rebuild with the explicit pipe security descriptor (already applied in "
                    "src/terminal_app.cpp) and restart my_cmd_terminal.exe.";
            }
        }
        return Json(std::move(result));
    }

private:
    void ensure_connected() {
        if (pipe_ == INVALID_HANDLE_VALUE) {
            pipe_ = open_pipe(40, 250);
        }
    }

    void drop_connection() {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
    }

    HANDLE open_pipe(int attempts, DWORD wait_ms) {
        DWORD last_error = 0;
        for (int attempt = 0; attempt < attempts; ++attempt) {
            HANDLE pipe = CreateFileW(pipe_name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                return pipe;
            }
            last_error = GetLastError();
            // ERROR_PIPE_BUSY: a server instance exists but is serving another
            //   client; wait for a free instance.
            // ERROR_FILE_NOT_FOUND: the listening instance was momentarily
            //   recycled between clients; retry shortly.
            // ERROR_ACCESS_DENIED: most often a transient race while the
            //   server recreates an instance; retry a few times before
            //   surfacing it (a persistent value here means a real ACL /
            //   integrity-level mismatch).
            if (last_error != ERROR_PIPE_BUSY &&
                last_error != ERROR_FILE_NOT_FOUND &&
                last_error != ERROR_ACCESS_DENIED) {
                break;
            }
            if (!WaitNamedPipeW(pipe_name_.c_str(), wait_ms) &&
                last_error == ERROR_ACCESS_DENIED) {
                std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
            }
        }
        last_open_error_ = last_error;
        throw std::runtime_error(
            "terminal bridge is not running or named pipe is unavailable (win32 error " +
            std::to_string(last_error) + ")");
    }

    std::string read_line(HANDLE pipe) {
        std::string out;
        char ch = 0;
        while (true) {
            DWORD read = 0;
            BOOL ok = ReadFile(pipe, &ch, 1, &read, nullptr);
            if (!ok || read == 0) {
                break;
            }
            if (ch == '\n') {
                break;
            }
            if (ch != '\r') {
                out.push_back(ch);
            }
        }
        if (out.empty()) {
            throw std::runtime_error("empty response from terminal bridge");
        }
        return out;
    }

    std::wstring pipe_name_;
    std::atomic<int> next_id_{1};
    DWORD last_open_error_ = 0;
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::mutex call_mu_;
};

Json schema_string(const std::string& description) {
    return mini_json::object({
        {"type", "string"},
        {"description", description},
    });
}

Json schema_integer(const std::string& description, int default_value) {
    return mini_json::object({
        {"type", "integer"},
        {"description", description},
        {"default", default_value},
    });
}

Json schema_boolean(const std::string& description) {
    return mini_json::object({
        {"type", "boolean"},
        {"description", description},
    });
}

Json input_schema(Json::object properties, Json::array required = {}) {
    return mini_json::object({
        {"type", "object"},
        {"properties", Json(std::move(properties))},
        {"required", Json(std::move(required))},
    });
}

Json tool_def(const std::string& name, const std::string& description, const Json& schema) {
    return mini_json::object({
        {"name", name},
        {"description", description},
        {"inputSchema", schema},
    });
}

Json tools_list_result() {
    Json::array tools;
    tools.push_back(tool_def(
        "my_cmd_status",
        "Check whether the my_cmd MCP server can reach the my_cmd ConPTY terminal bridge. Use this first for my_cmd requests.",
        input_schema({})));
    tools.push_back(tool_def(
        "my_cmd_read_screen",
        "Read the visible screen of the my_cmd ConPTY terminal bridge. This is not the Codex Desktop app terminal.",
        input_schema({})));
    tools.push_back(tool_def(
        "my_cmd_run_command",
        "Run one shell command in the my_cmd ConPTY terminal and return only that "
        "command's output and exit code in a single call. Prefer this over "
        "send_text+wait_for_text+read_screen for running commands: it is one round "
        "trip and returns just the new output. The command runs in the existing "
        "shared PowerShell session (state persists between calls). exit_code is the "
        "process exit code for native executables; it is -1 for PowerShell cmdlets "
        "(which do not set one) -- judge cmdlet success from the output text. Use "
        "send_text/send_key instead for interactive prompts or TUI programs.",
        input_schema({
            {"command", schema_string("The command line to run in the shared shell.")},
            {"timeout_ms", schema_integer("Max time to wait for the command to finish.", 30000)},
        }, Json::array{Json("command")})));
    tools.push_back(tool_def(
        "my_cmd_read_scrollback",
        "Read recent plain-text scrollback from the my_cmd ConPTY terminal bridge.",
        input_schema({
            {"max_chars", schema_integer("Maximum characters to return.", 4000)},
        })));
    tools.push_back(tool_def(
        "my_cmd_send_text",
        "Send literal text to the my_cmd ConPTY terminal bridge.",
        input_schema({
            {"text", schema_string("Text to send exactly as typed.")},
        }, Json::array{Json("text")})));
    tools.push_back(tool_def(
        "my_cmd_send_key",
        "Send a named key to the my_cmd ConPTY terminal bridge.",
        input_schema({
            {"key", schema_string("Key name: ENTER, TAB, BACKSPACE, ESC, UP, DOWN, LEFT, RIGHT, HOME, END, PAGEUP, PAGEDOWN, DELETE, CTRL_C, CTRL_D, CTRL_L.")},
        }, Json::array{Json("key")})));
    tools.push_back(tool_def(
        "my_cmd_wait_for_text",
        "Wait until text appears on the my_cmd ConPTY terminal screen or in its scrollback.",
        input_schema({
            {"text", schema_string("Text to wait for.")},
            {"timeout_ms", schema_integer("Timeout in milliseconds.", 30000)},
        }, Json::array{Json("text")})));
    tools.push_back(tool_def(
        "my_cmd_set_ai_lock",
        "Block or allow AI-originated input to the my_cmd terminal. Human keyboard input still works.",
        input_schema({
            {"locked", schema_boolean("Whether AI input should be blocked.")},
        }, Json::array{Json("locked")})));
    tools.push_back(tool_def(
        "my_cmd_wait_for_new_text",
        "Wait until NEW text appears on the my_cmd terminal after this call is made. "
        "Unlike wait_for_text, this ignores text already on screen and only matches "
        "output that arrives after invocation. Use this to reliably wait for a fresh "
        "prompt after sending a command.",
        input_schema({
            {"text", schema_string("Text to wait for in new output.")},
            {"timeout_ms", schema_integer("Timeout in milliseconds.", 30000)},
        }, Json::array{Json("text")})));
    tools.push_back(tool_def(
        "my_cmd_send_text_and_wait",
        "Send text to the terminal and wait for a response pattern in one round trip. "
        "Combines send_text + wait_for_new_text: sends the text, then waits for "
        "wait_for to appear in NEW output only (ignores pre-existing matches).",
        input_schema({
            {"text", schema_string("Text to send to the terminal.")},
            {"wait_for", schema_string("Text pattern to wait for in new output (e.g. \"$ \" for a shell prompt).")},
            {"timeout_ms", schema_integer("Timeout in milliseconds.", 30000)},
        }, Json::array{Json("text"), Json("wait_for")})));
    tools.push_back(tool_def(
        "my_cmd_run_command_raw",
        "Run a command in a non-PowerShell shell (bash, zsh, etc.) via the terminal "
        "and return its output and exit code. Works like run_command but uses echo "
        "and $? instead of Write-Output and $LASTEXITCODE, making it compatible with "
        "SSH sessions into Linux/macOS. The command is sent with a trailing newline.",
        input_schema({
            {"command", schema_string("The command to run in the remote shell.")},
            {"timeout_ms", schema_integer("Max time to wait for the command to finish.", 30000)},
        }, Json::array{Json("command")})));
    tools.push_back(tool_def(
        "my_cmd_write_file_via_shell",
        "Write a file on the remote system by piping base64-encoded content through "
        "the shell. Works over SSH sessions without needing heredocs or escaping. "
        "Requires base64 command on the remote system (available on Linux/macOS). "
        "The content is sent as-is (binary safe).",
        input_schema({
            {"path", schema_string("File path on the remote system.")},
            {"content", schema_string("File content to write.")},
            {"timeout_ms", schema_integer("Timeout in milliseconds.", 30000)},
        }, Json::array{Json("path"), Json("content")})));
    return mini_json::object({{"tools", Json(std::move(tools))}});
}

std::string bridge_result_to_text(const Json& result) {
    if (result.contains("screen")) {
        std::ostringstream out;
        out << "my_cmd screen";
        if (result.contains("cols") && result.contains("rows")) {
            out << " (" << result.at("cols").as_int() << "x" << result.at("rows").as_int() << ")";
        }
        if (result.contains("ai_locked")) {
            out << ", ai_locked=" << (result.at("ai_locked").as_bool(false) ? "true" : "false");
        }
        out << "\n\n" << result.at("screen").as_string_or("");
        return out.str();
    }
    if (result.contains("scrollback")) {
        return result.at("scrollback").as_string_or("");
    }
    if (result.contains("output") && result.contains("exit_code")) {
        std::ostringstream out;
        bool found = result.at("found").as_bool(false);
        int code = result.at("exit_code").as_int(-1);
        if (!found) {
            out << "[timed out before the command finished; partial output below]\n";
        }
        out << "exit_code=" << code << "\n";
        out << result.at("output").as_string_or("");
        return out.str();
    }
    if (result.contains("path") && result.contains("bytes_written")) {
        std::ostringstream out;
        bool found = result.at("found").as_bool(false);
        int code = result.at("exit_code").as_int(-1);
        if (!found) {
            out << "[timed out waiting for write confirmation]\n";
        }
        out << "wrote " << result.at("bytes_written").as_int() << " bytes to "
            << result.at("path").as_string_or("") << " (exit_code=" << code << ")";
        return out.str();
    }
    return mini_json::dump(result);
}

Json call_tool(BridgeClient& bridge, const std::string& name, const Json& args) {
    std::string method;
    if (name == "my_cmd_status") {
        Json result = bridge.status();
        return mini_json::object({
            {"content", mini_json::array({text_content(mini_json::dump(result))})},
            {"isError", false},
        });
    }
    if (name == "my_cmd_run_command" || name == "terminal_run_command") method = "run_command";
    else if (name == "my_cmd_read_screen" || name == "terminal_read_screen") method = "read_screen";
    else if (name == "my_cmd_read_scrollback" || name == "terminal_read_scrollback") method = "read_scrollback";
    else if (name == "my_cmd_send_text" || name == "terminal_send_text") method = "send_text";
    else if (name == "my_cmd_send_key" || name == "terminal_send_key") method = "send_key";
    else if (name == "my_cmd_wait_for_text" || name == "terminal_wait_for_text") method = "wait_for_text";
    else if (name == "my_cmd_set_ai_lock" || name == "terminal_set_ai_lock") method = "set_ai_lock";
    else if (name == "my_cmd_wait_for_new_text") method = "wait_for_new_text";
    else if (name == "my_cmd_send_text_and_wait") method = "send_text_and_wait";
    else if (name == "my_cmd_run_command_raw") method = "run_command_raw";
    else if (name == "my_cmd_write_file_via_shell") method = "write_file_via_shell";
    else throw std::runtime_error("unknown tool");

    Json result = bridge.call(method, args);
    return mini_json::object({
        {"content", mini_json::array({text_content(bridge_result_to_text(result))})},
        {"isError", false},
    });
}

Json handle_request(BridgeClient& bridge, const Json& request) {
    Json id = request.at("id");
    std::string method = request.at("method").as_string_or("");

    if (method.empty()) {
        return Json();
    }

    if (method == "initialize") {
        std::string version = request.at("params").at("protocolVersion").as_string_or("2024-11-05");
        return mini_json::object({
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", mini_json::object({
                {"protocolVersion", version},
                {"capabilities", mini_json::object({{"tools", mini_json::object({})}})},
                {"serverInfo", mini_json::object({
                    {"name", "my_cmd_mcp"},
                    {"version", "0.1.0"},
                })},
            })},
        });
    }

    if (method == "notifications/initialized" || method.rfind("notifications/", 0) == 0) {
        return Json();
    }

    if (method == "ping") {
        return mini_json::object({
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", mini_json::object({})},
        });
    }

    if (method == "tools/list") {
        return mini_json::object({
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", tools_list_result()},
        });
    }

    if (method == "tools/call") {
        Json params = request.at("params");
        std::string name = params.at("name").as_string_or("");
        Json args = params.at("arguments");
        try {
            Json result = call_tool(bridge, name, args);
            return mini_json::object({
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", result},
            });
        } catch (const std::exception& ex) {
            return mini_json::object({
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", mini_json::object({
                    {"content", mini_json::array({text_content(ex.what())})},
                    {"isError", true},
                })},
            });
        }
    }

    return make_error(id, -32601, "method not found");
}

} // namespace

int main() {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    BridgeClient bridge(default_pipe_name());

    try {
        std::string body;
        while (read_mcp_message(body)) {
            Json request = mini_json::parse(body);
            Json response = handle_request(bridge, request);
            if (!response.is_null()) {
                send_mcp_message(response);
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        Json response = make_error(Json(), -32603, ex.what());
        send_mcp_message(response);
        return 1;
    }
}
