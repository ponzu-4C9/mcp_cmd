#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#ifndef ProcThreadAttributeValue
#define ProcThreadAttributeValue(Number, Thread, Input, Additive) \
    (((Number) & 0x0000FFFF) | ((Thread) ? 0x00010000 : 0) | \
     ((Input) ? 0x00020000 : 0) | ((Additive) ? 0x00040000 : 0))
#endif
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE ProcThreadAttributeValue(22, FALSE, TRUE, FALSE)
using HPCON = HANDLE;
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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

using CreatePseudoConsolePtr = HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD, HPCON*);
using ResizePseudoConsolePtr = HRESULT(WINAPI*)(HPCON, COORD);
using ClosePseudoConsolePtr = void(WINAPI*)(HPCON);

struct ConPtyApi {
    CreatePseudoConsolePtr create = nullptr;
    ResizePseudoConsolePtr resize = nullptr;
    ClosePseudoConsolePtr close = nullptr;
};

template <typename T>
T load_kernel_proc(HMODULE module, const char* name) {
    FARPROC proc = GetProcAddress(module, name);
    T typed = nullptr;
    static_assert(sizeof(typed) == sizeof(proc), "unexpected function pointer size");
    std::memcpy(&typed, &proc, sizeof(typed));
    return typed;
}

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return L"";
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) {
        return L"";
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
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

std::string trim_right(std::string value) {
    while (!value.empty() && (value.back() == ' ' || value.back() == '\0')) {
        value.pop_back();
    }
    return value;
}

class ScreenModel {
public:
    ScreenModel(int cols, int rows) : cols_(cols), rows_(rows), lines_(static_cast<size_t>(rows), "") {}

    void resize(int cols, int rows) {
        cols_ = std::max(20, cols);
        rows_ = std::max(5, rows);
        lines_.resize(static_cast<size_t>(rows_));
        if (cursor_y_ >= rows_) {
            cursor_y_ = rows_ - 1;
        }
        if (cursor_x_ >= cols_) {
            cursor_x_ = cols_ - 1;
        }
    }

    void feed(const char* data, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            unsigned char ch = static_cast<unsigned char>(data[i]);
            switch (state_) {
            case State::Normal:
                handle_normal(ch);
                break;
            case State::Esc:
                handle_esc(ch);
                break;
            case State::Csi:
                handle_csi(ch);
                break;
            case State::Osc:
                handle_osc(ch);
                break;
            case State::OscEsc:
                handle_osc_esc(ch);
                break;
            }
        }
    }

    std::string screen_text() const {
        std::ostringstream out;
        for (int i = 0; i < rows_; ++i) {
            out << trim_right(lines_[static_cast<size_t>(i)]);
            if (i + 1 < rows_) {
                out << '\n';
            }
        }
        return out.str();
    }

    std::string scrollback_text(size_t max_chars) const {
        std::string combined;
        for (const auto& line : history_) {
            combined += line;
            combined += '\n';
        }
        combined += plain_tail_;
        if (combined.size() > max_chars) {
            return combined.substr(combined.size() - max_chars);
        }
        return combined;
    }

private:
    enum class State { Normal, Esc, Csi, Osc, OscEsc };

    void handle_normal(unsigned char ch) {
        if (ch == 0x1b) {
            state_ = State::Esc;
            return;
        }
        if (ch == '\r') {
            cursor_x_ = 0;
            return;
        }
        if (ch == '\n') {
            newline();
            append_plain('\n');
            return;
        }
        if (ch == '\b') {
            if (cursor_x_ > 0) {
                --cursor_x_;
            }
            return;
        }
        if (ch == '\t') {
            int spaces = 4 - (cursor_x_ % 4);
            for (int i = 0; i < spaces; ++i) {
                put_char(' ');
            }
            return;
        }
        if (ch < 0x20) {
            return;
        }
        put_char(static_cast<char>(ch));
        append_plain(static_cast<char>(ch));
    }

    void handle_esc(unsigned char ch) {
        if (ch == '[') {
            csi_.clear();
            state_ = State::Csi;
            return;
        }
        if (ch == ']') {
            state_ = State::Osc;
            return;
        }
        state_ = State::Normal;
    }

    void handle_csi(unsigned char ch) {
        if (ch >= 0x40 && ch <= 0x7e) {
            apply_csi(static_cast<char>(ch), csi_);
            csi_.clear();
            state_ = State::Normal;
            return;
        }
        csi_.push_back(static_cast<char>(ch));
        if (csi_.size() > 64) {
            csi_.clear();
            state_ = State::Normal;
        }
    }

    void handle_osc(unsigned char ch) {
        if (ch == 0x07) {
            state_ = State::Normal;
        } else if (ch == 0x1b) {
            state_ = State::OscEsc;
        }
    }

    void handle_osc_esc(unsigned char ch) {
        state_ = State::Normal;
        if (ch != '\\') {
            handle_normal(ch);
        }
    }

    std::vector<int> parse_csi_numbers(const std::string& body) const {
        std::vector<int> values;
        std::string current;
        for (char ch : body) {
            if ((ch >= '0' && ch <= '9') || ch == '-') {
                current.push_back(ch);
            } else if (ch == ';') {
                values.push_back(current.empty() ? 0 : std::atoi(current.c_str()));
                current.clear();
            }
        }
        if (!current.empty() || (!body.empty() && body.back() == ';')) {
            values.push_back(current.empty() ? 0 : std::atoi(current.c_str()));
        }
        return values;
    }

    void apply_csi(char final, const std::string& body) {
        std::vector<int> nums = parse_csi_numbers(body);
        int n = nums.empty() || nums[0] == 0 ? 1 : nums[0];
        switch (final) {
        case 'A':
            cursor_y_ = std::max(0, cursor_y_ - n);
            break;
        case 'B':
            cursor_y_ = std::min(rows_ - 1, cursor_y_ + n);
            break;
        case 'C':
            cursor_x_ = std::min(cols_ - 1, cursor_x_ + n);
            break;
        case 'D':
            cursor_x_ = std::max(0, cursor_x_ - n);
            break;
        case 'G':
            cursor_x_ = std::max(0, std::min(cols_ - 1, n - 1));
            break;
        case 'H':
        case 'f': {
            int row = nums.size() >= 1 && nums[0] > 0 ? nums[0] - 1 : 0;
            int col = nums.size() >= 2 && nums[1] > 0 ? nums[1] - 1 : 0;
            cursor_y_ = std::max(0, std::min(rows_ - 1, row));
            cursor_x_ = std::max(0, std::min(cols_ - 1, col));
            break;
        }
        case 'J':
            if (nums.empty() || nums[0] == 0 || nums[0] == 2 || nums[0] == 3) {
                for (auto& line : lines_) {
                    line.clear();
                }
                cursor_x_ = 0;
                cursor_y_ = 0;
            }
            break;
        case 'K':
            if (cursor_y_ >= 0 && cursor_y_ < rows_) {
                auto& line = lines_[static_cast<size_t>(cursor_y_)];
                if (cursor_x_ < static_cast<int>(line.size())) {
                    line.resize(static_cast<size_t>(cursor_x_));
                }
            }
            break;
        default:
            break;
        }
    }

    void put_char(char ch) {
        if (cursor_y_ >= rows_) {
            scroll();
        }
        if (cursor_x_ >= cols_) {
            newline();
        }
        auto& line = lines_[static_cast<size_t>(cursor_y_)];
        if (cursor_x_ >= static_cast<int>(line.size())) {
            line.resize(static_cast<size_t>(cursor_x_), ' ');
            line.push_back(ch);
        } else {
            line[static_cast<size_t>(cursor_x_)] = ch;
        }
        ++cursor_x_;
        if (cursor_x_ >= cols_) {
            newline();
        }
    }

    void newline() {
        cursor_x_ = 0;
        ++cursor_y_;
        if (cursor_y_ >= rows_) {
            scroll();
            cursor_y_ = rows_ - 1;
        }
    }

    void scroll() {
        if (!lines_.empty()) {
            history_.push_back(trim_right(lines_.front()));
            if (history_.size() > 2000) {
                history_.pop_front();
            }
            lines_.pop_front();
            lines_.push_back("");
        }
    }

    void append_plain(char ch) {
        plain_tail_.push_back(ch);
        if (plain_tail_.size() > 200000) {
            plain_tail_.erase(0, plain_tail_.size() - 150000);
        }
    }

    int cols_;
    int rows_;
    int cursor_x_ = 0;
    int cursor_y_ = 0;
    std::deque<std::string> lines_;
    std::deque<std::string> history_;
    std::string plain_tail_;
    State state_ = State::Normal;
    std::string csi_;
};

class TerminalBridge {
public:
    TerminalBridge(std::wstring pipe_name, std::wstring command)
        : pipe_name_(std::move(pipe_name)), command_(std::move(command)), screen_(80, 30) {}

    ~TerminalBridge() {
        stop();
    }

    void start() {
        load_conpty_api();
        configure_console();
        create_pty();
        create_child_process();

        CloseHandle(pty_input_read_);
        pty_input_read_ = nullptr;
        CloseHandle(pty_output_write_);
        pty_output_write_ = nullptr;

        output_thread_ = std::thread([this] { output_loop(); });
        input_thread_ = std::thread([this] { input_loop(); });
        pipe_thread_ = std::thread([this] { pipe_server_loop(); });
    }

    int wait() {
        WaitForSingleObject(process_info_.hProcess, INFINITE);
        stopping_ = true;
        state_cv_.notify_all();
        DWORD code = 0;
        GetExitCodeProcess(process_info_.hProcess, &code);
        return static_cast<int>(code);
    }

private:
    void load_conpty_api() {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        api_.create = load_kernel_proc<CreatePseudoConsolePtr>(kernel32, "CreatePseudoConsole");
        api_.resize = load_kernel_proc<ResizePseudoConsolePtr>(kernel32, "ResizePseudoConsole");
        api_.close = load_kernel_proc<ClosePseudoConsolePtr>(kernel32, "ClosePseudoConsole");
        if (!api_.create || !api_.resize || !api_.close) {
            throw std::runtime_error("ConPTY is not available on this Windows version");
        }
    }

    void configure_console() {
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);

        stdout_ = GetStdHandle(STD_OUTPUT_HANDLE);
        stdin_ = GetStdHandle(STD_INPUT_HANDLE);

        DWORD out_mode = 0;
        if (GetConsoleMode(stdout_, &out_mode)) {
            stdout_is_console_ = true;
            out_mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
            SetConsoleMode(stdout_, out_mode);
        }

        if (GetConsoleMode(stdin_, &original_input_mode_)) {
            DWORD in_mode = ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT;
            SetConsoleMode(stdin_, in_mode);
            raw_input_enabled_ = true;
        }

        CONSOLE_SCREEN_BUFFER_INFO info;
        if (GetConsoleScreenBufferInfo(stdout_, &info)) {
            int cols = info.srWindow.Right - info.srWindow.Left + 1;
            int rows = info.srWindow.Bottom - info.srWindow.Top + 1;
            resize(cols, rows);
        }
    }

    void create_pty() {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        if (!CreatePipe(&pty_input_read_, &pty_input_write_, &sa, 0)) {
            throw std::runtime_error("CreatePipe for pty input failed");
        }
        if (!CreatePipe(&pty_output_read_, &pty_output_write_, &sa, 0)) {
            throw std::runtime_error("CreatePipe for pty output failed");
        }
        SetHandleInformation(pty_input_write_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(pty_output_read_, HANDLE_FLAG_INHERIT, 0);

        COORD size{static_cast<SHORT>(cols_), static_cast<SHORT>(rows_)};
        HRESULT hr = api_.create(size, pty_input_read_, pty_output_write_, 0, &hpc_);
        if (FAILED(hr)) {
            throw std::runtime_error("CreatePseudoConsole failed");
        }
    }

    void create_child_process() {
        SIZE_T attr_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<char> attr_buffer(attr_size);
        auto* attrs = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
        if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)) {
            throw std::runtime_error("InitializeProcThreadAttributeList failed");
        }
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                       hpc_, sizeof(hpc_), nullptr, nullptr)) {
            DeleteProcThreadAttributeList(attrs);
            throw std::runtime_error("UpdateProcThreadAttribute failed");
        }

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = nullptr;
        startup.StartupInfo.hStdOutput = nullptr;
        startup.StartupInfo.hStdError = nullptr;
        startup.lpAttributeList = attrs;

        std::wstring mutable_command = command_;
        BOOL ok = CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                                 EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                 &startup.StartupInfo, &process_info_);

        DeleteProcThreadAttributeList(attrs);
        if (!ok) {
            throw std::runtime_error("CreateProcess for shell failed");
        }
    }

    void output_loop() {
        char buffer[4096];
        while (!stopping_) {
            DWORD read = 0;
            BOOL ok = ReadFile(pty_output_read_, buffer, sizeof(buffer), &read, nullptr);
            if (!ok || read == 0) {
                break;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                screen_.feed(buffer, read);
            }
            state_cv_.notify_all();
            if (stdout_is_console_) {
                DWORD written = 0;
                WriteFile(stdout_, buffer, read, &written, nullptr);
            }
        }
        stopping_ = true;
        state_cv_.notify_all();
    }

    void input_loop() {
        if (!raw_input_enabled_) {
            fallback_input_loop();
            return;
        }
        INPUT_RECORD records[32];
        while (!stopping_) {
            DWORD read = 0;
            if (!ReadConsoleInputW(stdin_, records, 32, &read)) {
                break;
            }
            for (DWORD i = 0; i < read; ++i) {
                const INPUT_RECORD& rec = records[i];
                if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
                    handle_key_event(rec.Event.KeyEvent);
                } else if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
                    auto size = rec.Event.WindowBufferSizeEvent.dwSize;
                    resize(size.X, size.Y);
                }
            }
        }
    }

    void fallback_input_loop() {
        char buffer[512];
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        while (!stopping_) {
            DWORD read = 0;
            if (!ReadFile(input, buffer, sizeof(buffer), &read, nullptr) || read == 0) {
                break;
            }
            send_bytes(std::string(buffer, buffer + read));
        }
    }

    void handle_key_event(const KEY_EVENT_RECORD& key) {
        std::string bytes;
        switch (key.wVirtualKeyCode) {
        case VK_RETURN: bytes = "\r"; break;
        case VK_BACK: bytes = "\x7f"; break;
        case VK_TAB: bytes = "\t"; break;
        case VK_ESCAPE: bytes = "\x1b"; break;
        case VK_UP: bytes = "\x1b[A"; break;
        case VK_DOWN: bytes = "\x1b[B"; break;
        case VK_RIGHT: bytes = "\x1b[C"; break;
        case VK_LEFT: bytes = "\x1b[D"; break;
        case VK_HOME: bytes = "\x1b[H"; break;
        case VK_END: bytes = "\x1b[F"; break;
        case VK_PRIOR: bytes = "\x1b[5~"; break;
        case VK_NEXT: bytes = "\x1b[6~"; break;
        case VK_DELETE: bytes = "\x1b[3~"; break;
        default:
            if (key.uChar.UnicodeChar != 0) {
                wchar_t chars[2] = {key.uChar.UnicodeChar, 0};
                bytes = wide_to_utf8(chars);
            }
            break;
        }
        if (!bytes.empty()) {
            send_bytes(bytes);
        }
    }

    void send_bytes(const std::string& bytes) {
        std::lock_guard<std::mutex> lock(write_mutex_);
        DWORD written = 0;
        BOOL ok = WriteFile(pty_input_write_, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
        if (!ok) {
            throw std::runtime_error("WriteFile to PTY input failed: " + std::to_string(GetLastError()));
        }
        if (written != bytes.size()) {
            throw std::runtime_error("short write to PTY input");
        }
    }

    void resize(int cols, int rows) {
        cols_ = std::max(20, cols);
        rows_ = std::max(5, rows);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            screen_.resize(cols_, rows_);
        }
        if (hpc_) {
            COORD size{static_cast<SHORT>(cols_), static_cast<SHORT>(rows_)};
            api_.resize(hpc_, size);
        }
    }

    std::string key_to_bytes(const std::string& key) {
        std::string upper = key;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char ch) {
            return static_cast<char>(std::toupper(ch));
        });
        if (upper == "ENTER") return "\r";
        if (upper == "TAB") return "\t";
        if (upper == "BACKSPACE") return "\x7f";
        if (upper == "ESC" || upper == "ESCAPE") return "\x1b";
        if (upper == "UP") return "\x1b[A";
        if (upper == "DOWN") return "\x1b[B";
        if (upper == "RIGHT") return "\x1b[C";
        if (upper == "LEFT") return "\x1b[D";
        if (upper == "HOME") return "\x1b[H";
        if (upper == "END") return "\x1b[F";
        if (upper == "PAGEUP") return "\x1b[5~";
        if (upper == "PAGEDOWN") return "\x1b[6~";
        if (upper == "DELETE") return "\x1b[3~";
        if (upper == "CTRL_C") return "\x03";
        if (upper == "CTRL_D") return "\x04";
        if (upper == "CTRL_L") return "\x0c";
        return "";
    }

    void pipe_server_loop() {
        while (!stopping_) {
            HANDLE pipe = CreateNamedPipeW(pipe_name_.c_str(), PIPE_ACCESS_DUPLEX,
                                           PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                           PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, nullptr);
            if (pipe == INVALID_HANDLE_VALUE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            BOOL connected = ConnectNamedPipe(pipe, nullptr)
                ? TRUE
                : (GetLastError() == ERROR_PIPE_CONNECTED);
            if (!connected) {
                CloseHandle(pipe);
                continue;
            }
            std::thread([this, pipe] { handle_pipe_client(pipe); }).detach();
        }
    }

    void handle_pipe_client(HANDLE pipe) {
        std::string pending;
        char buffer[4096];
        while (!stopping_) {
            DWORD read = 0;
            BOOL ok = ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr);
            if (!ok || read == 0) {
                break;
            }
            pending.append(buffer, buffer + read);
            size_t pos = std::string::npos;
            while ((pos = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, pos);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                pending.erase(0, pos + 1);
                std::string response = handle_request_line(line);
                response.push_back('\n');
                DWORD written = 0;
                WriteFile(pipe, response.data(), static_cast<DWORD>(response.size()), &written, nullptr);
            }
        }
        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }

    std::string handle_request_line(const std::string& line) {
        Json id;
        try {
            Json req = mini_json::parse(line);
            id = req.at("id");
            std::string method = req.at("method").as_string_or("");
            Json params = req.at("params");
            Json result = handle_bridge_method(method, params);
            return mini_json::dump(mini_json::object({
                {"id", id},
                {"ok", true},
                {"result", result},
            }));
        } catch (const std::exception& ex) {
            return mini_json::dump(mini_json::object({
                {"id", id},
                {"ok", false},
                {"error", ex.what()},
            }));
        }
    }

    Json handle_bridge_method(const std::string& method, const Json& params) {
        if (method == "read_screen") {
            std::lock_guard<std::mutex> lock(state_mutex_);
            return mini_json::object({
                {"screen", screen_.screen_text()},
                {"cols", cols_},
                {"rows", rows_},
                {"ai_locked", ai_locked_.load()},
            });
        }
        if (method == "read_scrollback") {
            int max_chars = params.at("max_chars").as_int(12000);
            std::lock_guard<std::mutex> lock(state_mutex_);
            return mini_json::object({
                {"scrollback", screen_.scrollback_text(static_cast<size_t>(std::max(1, max_chars)))},
            });
        }
        if (method == "send_text") {
            ensure_ai_unlocked();
            std::string text = params.at("text").as_string_or("");
            send_bytes(text);
            return mini_json::object({{"sent", static_cast<int>(text.size())}});
        }
        if (method == "send_key") {
            ensure_ai_unlocked();
            std::string key = params.at("key").as_string_or("");
            std::string bytes = key_to_bytes(key);
            if (bytes.empty()) {
                throw std::runtime_error("unknown key");
            }
            send_bytes(bytes);
            return mini_json::object({{"sent", key}});
        }
        if (method == "wait_for_text") {
            std::string text = params.at("text").as_string_or("");
            int timeout_ms = params.at("timeout_ms").as_int(30000);
            return wait_for_text(text, timeout_ms);
        }
        if (method == "set_ai_lock") {
            bool locked = params.at("locked").as_bool(false);
            ai_locked_ = locked;
            return mini_json::object({{"ai_locked", ai_locked_.load()}});
        }
        if (method == "resize") {
            int cols = params.at("cols").as_int(cols_);
            int rows = params.at("rows").as_int(rows_);
            resize(cols, rows);
            return mini_json::object({{"cols", cols_}, {"rows", rows_}});
        }
        throw std::runtime_error("unknown bridge method");
    }

    Json wait_for_text(const std::string& needle, int timeout_ms) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::unique_lock<std::mutex> lock(state_mutex_);
        bool found = false;
        while (!stopping_) {
            std::string screen = screen_.screen_text();
            std::string scrollback = screen_.scrollback_text(50000);
            if (screen.find(needle) != std::string::npos || scrollback.find(needle) != std::string::npos) {
                found = true;
                break;
            }
            if (state_cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                break;
            }
        }
        return mini_json::object({
            {"found", found},
            {"screen", screen_.screen_text()},
        });
    }

    void ensure_ai_unlocked() {
        if (ai_locked_.load()) {
            throw std::runtime_error("AI input is locked by the terminal owner");
        }
    }

    void stop() {
        stopping_ = true;
        state_cv_.notify_all();
        if (raw_input_enabled_) {
            SetConsoleMode(stdin_, original_input_mode_);
        }
        if (process_info_.hProcess) {
            CloseHandle(process_info_.hProcess);
            process_info_.hProcess = nullptr;
        }
        if (process_info_.hThread) {
            CloseHandle(process_info_.hThread);
            process_info_.hThread = nullptr;
        }
        close_handle(pty_input_read_);
        close_handle(pty_input_write_);
        close_handle(pty_output_read_);
        close_handle(pty_output_write_);
        if (hpc_) {
            api_.close(hpc_);
            hpc_ = nullptr;
        }
        if (output_thread_.joinable()) {
            output_thread_.join();
        }
        if (input_thread_.joinable()) {
            input_thread_.detach();
        }
        if (pipe_thread_.joinable()) {
            pipe_thread_.detach();
        }
    }

    static void close_handle(HANDLE& handle) {
        if (handle && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = nullptr;
        }
    }

    std::wstring pipe_name_;
    std::wstring command_;
    ConPtyApi api_;
    HPCON hpc_ = nullptr;
    HANDLE pty_input_read_ = nullptr;
    HANDLE pty_input_write_ = nullptr;
    HANDLE pty_output_read_ = nullptr;
    HANDLE pty_output_write_ = nullptr;
    HANDLE stdout_ = nullptr;
    HANDLE stdin_ = nullptr;
    DWORD original_input_mode_ = 0;
    bool stdout_is_console_ = false;
    bool raw_input_enabled_ = false;
    PROCESS_INFORMATION process_info_{};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> ai_locked_{false};
    std::mutex write_mutex_;
    std::mutex state_mutex_;
    std::condition_variable state_cv_;
    ScreenModel screen_;
    int cols_ = 80;
    int rows_ = 30;
    std::thread output_thread_;
    std::thread input_thread_;
    std::thread pipe_thread_;
};

std::wstring default_pipe_name() {
    std::wstring from_env = get_env_wide(L"MY_CMD_PIPE");
    if (!from_env.empty()) {
        return from_env;
    }
    return L"\\\\.\\pipe\\my_cmd_terminal";
}

std::wstring default_command() {
    return L"powershell.exe -NoLogo";
}

} // namespace

int main(int argc, char** argv) {
    try {
        std::wstring pipe_name = default_pipe_name();
        std::wstring command = default_command();

        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--pipe" && i + 1 < argc) {
                pipe_name = utf8_to_wide(argv[++i]);
            } else if (arg == "--command" && i + 1 < argc) {
                command = utf8_to_wide(argv[++i]);
            } else if (arg == "--help") {
                std::cout << "Usage: my_cmd_terminal.exe [--pipe PIPE] [--command COMMAND]\n";
                return 0;
            }
        }

        TerminalBridge bridge(pipe_name, command);
        bridge.start();
        return bridge.wait();
    } catch (const std::exception& ex) {
        std::cerr << "my_cmd_terminal: " << ex.what() << "\n";
        return 1;
    }
}
