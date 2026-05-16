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
#include <cstdlib>
#include <iostream>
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

std::wstring default_pipe_name() {
    std::wstring from_env = get_env_wide(L"MY_CMD_PIPE");
    if (!from_env.empty()) {
        return from_env;
    }
    return L"\\\\.\\pipe\\my_cmd_terminal";
}

bool read_stdin_byte(char& ch) {
    DWORD read = 0;
    HANDLE input = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin)));
    BOOL ok = ReadFile(input, &ch, 1, &read, nullptr);
    return ok && read == 1;
}

std::string read_header_line() {
    std::string line;
    char ch = 0;
    while (read_stdin_byte(ch)) {
        if (ch == '\n') {
            break;
        }
        if (ch != '\r') {
            line.push_back(ch);
        }
    }
    return line;
}

bool read_mcp_message(std::string& body) {
    size_t content_length = 0;
    bool saw_header = false;
    while (true) {
        std::string line = read_header_line();
        if (line.empty() && !saw_header) {
            return false;
        }
        if (line.empty()) {
            break;
        }
        saw_header = true;
        std::string lower = line;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        const std::string prefix = "content-length:";
        if (lower.rfind(prefix, 0) == 0) {
            std::string value = line.substr(prefix.size());
            content_length = static_cast<size_t>(std::stoul(value));
        }
    }
    if (content_length == 0) {
        return false;
    }
    body.assign(content_length, '\0');
    size_t offset = 0;
    while (offset < content_length) {
        DWORD read = 0;
        DWORD to_read = static_cast<DWORD>(std::min<size_t>(content_length - offset, 4096));
        HANDLE input = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin)));
        BOOL ok = ReadFile(input, body.data() + offset, to_read, &read, nullptr);
        if (!ok || read == 0) {
            return false;
        }
        offset += read;
    }
    return true;
}

void send_mcp_message(const Json& message) {
    std::string body = mini_json::dump(message);
    std::string framed = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    const char* data = framed.data();
    size_t remaining = framed.size();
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

    Json call(const std::string& method, const Json& params) {
        HANDLE pipe = open_pipe();
        Json req = mini_json::object({
            {"id", next_id_++},
            {"method", method},
            {"params", params},
        });
        std::string line = mini_json::dump(req) + "\n";
        DWORD written = 0;
        if (!WriteFile(pipe, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)) {
            CloseHandle(pipe);
            throw std::runtime_error("failed to write to terminal bridge");
        }
        std::string response = read_line(pipe);
        CloseHandle(pipe);
        Json parsed = mini_json::parse(response);
        if (!parsed.at("ok").as_bool(false)) {
            throw std::runtime_error(parsed.at("error").as_string_or("terminal bridge error"));
        }
        return parsed.at("result");
    }

private:
    HANDLE open_pipe() {
        for (int attempt = 0; attempt < 40; ++attempt) {
            HANDLE pipe = CreateFileW(pipe_name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                return pipe;
            }
            DWORD error = GetLastError();
            if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND) {
                break;
            }
            WaitNamedPipeW(pipe_name_.c_str(), 250);
        }
        throw std::runtime_error("terminal bridge is not running or named pipe is unavailable");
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
        "terminal_read_screen",
        "Read the currently visible shared terminal screen.",
        input_schema({})));
    tools.push_back(tool_def(
        "terminal_read_scrollback",
        "Read recent plain-text scrollback from the shared terminal.",
        input_schema({
            {"max_chars", schema_integer("Maximum characters to return.", 12000)},
        })));
    tools.push_back(tool_def(
        "terminal_send_text",
        "Send literal text to the shared terminal.",
        input_schema({
            {"text", schema_string("Text to send exactly as typed.")},
        }, Json::array{Json("text")})));
    tools.push_back(tool_def(
        "terminal_send_key",
        "Send a named key to the shared terminal.",
        input_schema({
            {"key", schema_string("Key name: ENTER, TAB, BACKSPACE, ESC, UP, DOWN, LEFT, RIGHT, HOME, END, PAGEUP, PAGEDOWN, DELETE, CTRL_C, CTRL_D, CTRL_L.")},
        }, Json::array{Json("key")})));
    tools.push_back(tool_def(
        "terminal_wait_for_text",
        "Wait until text appears on screen or in scrollback.",
        input_schema({
            {"text", schema_string("Text to wait for.")},
            {"timeout_ms", schema_integer("Timeout in milliseconds.", 30000)},
        }, Json::array{Json("text")})));
    tools.push_back(tool_def(
        "terminal_set_ai_lock",
        "Block or allow AI-originated terminal input. Human keyboard input still works.",
        input_schema({
            {"locked", schema_boolean("Whether AI input should be blocked.")},
        }, Json::array{Json("locked")})));
    return mini_json::object({{"tools", Json(std::move(tools))}});
}

std::string bridge_result_to_text(const Json& result) {
    if (result.contains("screen")) {
        return result.at("screen").as_string_or("");
    }
    if (result.contains("scrollback")) {
        return result.at("scrollback").as_string_or("");
    }
    return mini_json::dump(result);
}

Json call_tool(BridgeClient& bridge, const std::string& name, const Json& args) {
    std::string method;
    if (name == "terminal_read_screen") method = "read_screen";
    else if (name == "terminal_read_scrollback") method = "read_scrollback";
    else if (name == "terminal_send_text") method = "send_text";
    else if (name == "terminal_send_key") method = "send_key";
    else if (name == "terminal_wait_for_text") method = "wait_for_text";
    else if (name == "terminal_set_ai_lock") method = "set_ai_lock";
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
