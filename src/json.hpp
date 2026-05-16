#pragma once

#include <cctype>
#include <cstdint>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mini_json {

class Json {
public:
    using array = std::vector<Json>;
    using object = std::map<std::string, Json>;

    Json() : value_(nullptr) {}
    Json(std::nullptr_t) : value_(nullptr) {}
    Json(bool value) : value_(value) {}
    Json(double value) : value_(value) {}
    Json(int value) : value_(static_cast<double>(value)) {}
    Json(long long value) : value_(static_cast<double>(value)) {}
    Json(const char* value) : value_(std::string(value)) {}
    Json(std::string value) : value_(std::move(value)) {}
    Json(array value) : value_(std::move(value)) {}
    Json(object value) : value_(std::move(value)) {}

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(value_); }
    bool is_bool() const { return std::holds_alternative<bool>(value_); }
    bool is_number() const { return std::holds_alternative<double>(value_); }
    bool is_string() const { return std::holds_alternative<std::string>(value_); }
    bool is_array() const { return std::holds_alternative<array>(value_); }
    bool is_object() const { return std::holds_alternative<object>(value_); }

    bool as_bool(bool fallback = false) const {
        return is_bool() ? std::get<bool>(value_) : fallback;
    }

    double as_number(double fallback = 0.0) const {
        return is_number() ? std::get<double>(value_) : fallback;
    }

    int as_int(int fallback = 0) const {
        return is_number() ? static_cast<int>(std::get<double>(value_)) : fallback;
    }

    const std::string& as_string() const {
        if (!is_string()) {
            throw std::runtime_error("json value is not a string");
        }
        return std::get<std::string>(value_);
    }

    std::string as_string_or(const std::string& fallback) const {
        return is_string() ? std::get<std::string>(value_) : fallback;
    }

    const array& as_array() const {
        if (!is_array()) {
            throw std::runtime_error("json value is not an array");
        }
        return std::get<array>(value_);
    }

    const object& as_object() const {
        if (!is_object()) {
            throw std::runtime_error("json value is not an object");
        }
        return std::get<object>(value_);
    }

    array& as_array() {
        if (!is_array()) {
            value_ = array{};
        }
        return std::get<array>(value_);
    }

    object& as_object() {
        if (!is_object()) {
            value_ = object{};
        }
        return std::get<object>(value_);
    }

    bool contains(const std::string& key) const {
        if (!is_object()) {
            return false;
        }
        const auto& obj = std::get<object>(value_);
        return obj.find(key) != obj.end();
    }

    const Json& at(const std::string& key) const {
        static const Json null_json;
        if (!is_object()) {
            return null_json;
        }
        const auto& obj = std::get<object>(value_);
        auto it = obj.find(key);
        return it == obj.end() ? null_json : it->second;
    }

    Json& operator[](const std::string& key) {
        return as_object()[key];
    }

    const std::variant<std::nullptr_t, bool, double, std::string, array, object>& raw() const {
        return value_;
    }

private:
    std::variant<std::nullptr_t, bool, double, std::string, array, object> value_;
};

class Parser {
public:
    explicit Parser(const std::string& source) : source_(source) {}

    Json parse() {
        skip_ws();
        Json value = parse_value();
        skip_ws();
        if (pos_ != source_.size()) {
            throw std::runtime_error("unexpected trailing json data");
        }
        return value;
    }

private:
    Json parse_value() {
        skip_ws();
        if (pos_ >= source_.size()) {
            throw std::runtime_error("unexpected end of json");
        }
        char ch = source_[pos_];
        if (ch == 'n') {
            expect("null");
            return Json();
        }
        if (ch == 't') {
            expect("true");
            return Json(true);
        }
        if (ch == 'f') {
            expect("false");
            return Json(false);
        }
        if (ch == '"') {
            return Json(parse_string());
        }
        if (ch == '[') {
            return parse_array();
        }
        if (ch == '{') {
            return parse_object();
        }
        if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) {
            return Json(parse_number());
        }
        throw std::runtime_error("invalid json value");
    }

    Json parse_array() {
        Json::array arr;
        ++pos_;
        skip_ws();
        if (consume(']')) {
            return arr;
        }
        while (true) {
            arr.push_back(parse_value());
            skip_ws();
            if (consume(']')) {
                break;
            }
            if (!consume(',')) {
                throw std::runtime_error("expected comma in array");
            }
        }
        return arr;
    }

    Json parse_object() {
        Json::object obj;
        ++pos_;
        skip_ws();
        if (consume('}')) {
            return obj;
        }
        while (true) {
            skip_ws();
            if (pos_ >= source_.size() || source_[pos_] != '"') {
                throw std::runtime_error("expected object key");
            }
            std::string key = parse_string();
            skip_ws();
            if (!consume(':')) {
                throw std::runtime_error("expected colon after object key");
            }
            obj.emplace(std::move(key), parse_value());
            skip_ws();
            if (consume('}')) {
                break;
            }
            if (!consume(',')) {
                throw std::runtime_error("expected comma in object");
            }
        }
        return obj;
    }

    std::string parse_string() {
        if (!consume('"')) {
            throw std::runtime_error("expected string");
        }
        std::string out;
        while (pos_ < source_.size()) {
            char ch = source_[pos_++];
            if (ch == '"') {
                return out;
            }
            if (ch != '\\') {
                out.push_back(ch);
                continue;
            }
            if (pos_ >= source_.size()) {
                throw std::runtime_error("unterminated escape sequence");
            }
            char esc = source_[pos_++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': append_unicode_escape(out); break;
            default:
                throw std::runtime_error("invalid string escape");
            }
        }
        throw std::runtime_error("unterminated string");
    }

    double parse_number() {
        size_t start = pos_;
        if (source_[pos_] == '-') {
            ++pos_;
        }
        while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_]))) {
            ++pos_;
        }
        if (pos_ < source_.size() && source_[pos_] == '.') {
            ++pos_;
            while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_]))) {
                ++pos_;
            }
        }
        if (pos_ < source_.size() && (source_[pos_] == 'e' || source_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < source_.size() && (source_[pos_] == '+' || source_[pos_] == '-')) {
                ++pos_;
            }
            while (pos_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[pos_]))) {
                ++pos_;
            }
        }
        return std::stod(source_.substr(start, pos_ - start));
    }

    void append_unicode_escape(std::string& out) {
        uint32_t codepoint = read_hex4();
        if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
            if (pos_ + 2 <= source_.size() && source_[pos_] == '\\' && source_[pos_ + 1] == 'u') {
                pos_ += 2;
                uint32_t low = read_hex4();
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low - 0xDC00);
                }
            }
        }
        append_utf8(out, codepoint);
    }

    uint32_t read_hex4() {
        if (pos_ + 4 > source_.size()) {
            throw std::runtime_error("short unicode escape");
        }
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            char ch = source_[pos_++];
            value <<= 4;
            if (ch >= '0' && ch <= '9') {
                value += static_cast<uint32_t>(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                value += static_cast<uint32_t>(ch - 'a' + 10);
            } else if (ch >= 'A' && ch <= 'F') {
                value += static_cast<uint32_t>(ch - 'A' + 10);
            } else {
                throw std::runtime_error("invalid unicode escape");
            }
        }
        return value;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    void skip_ws() {
        while (pos_ < source_.size() && std::isspace(static_cast<unsigned char>(source_[pos_]))) {
            ++pos_;
        }
    }

    bool consume(char expected) {
        if (pos_ < source_.size() && source_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    void expect(const char* literal) {
        while (*literal) {
            if (pos_ >= source_.size() || source_[pos_] != *literal) {
                throw std::runtime_error("unexpected json literal");
            }
            ++pos_;
            ++literal;
        }
    }

    const std::string& source_;
    size_t pos_ = 0;
};

inline Json parse(const std::string& source) {
    return Parser(source).parse();
}

inline void dump_string(std::ostringstream& out, const std::string& value) {
    out << '"';
    for (unsigned char ch : value) {
        switch (ch) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (ch < 0x20) {
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<int>(ch) << std::dec << std::setfill(' ');
            } else {
                out << static_cast<char>(ch);
            }
        }
    }
    out << '"';
}

inline void dump_into(std::ostringstream& out, const Json& value) {
    if (value.is_null()) {
        out << "null";
    } else if (value.is_bool()) {
        out << (std::get<bool>(value.raw()) ? "true" : "false");
    } else if (value.is_number()) {
        double number = std::get<double>(value.raw());
        if (number == static_cast<long long>(number)) {
            out << static_cast<long long>(number);
        } else {
            out << std::setprecision(15) << number;
        }
    } else if (value.is_string()) {
        dump_string(out, std::get<std::string>(value.raw()));
    } else if (value.is_array()) {
        out << '[';
        const auto& arr = std::get<Json::array>(value.raw());
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i != 0) {
                out << ',';
            }
            dump_into(out, arr[i]);
        }
        out << ']';
    } else {
        out << '{';
        const auto& obj = std::get<Json::object>(value.raw());
        bool first = true;
        for (const auto& entry : obj) {
            if (!first) {
                out << ',';
            }
            first = false;
            dump_string(out, entry.first);
            out << ':';
            dump_into(out, entry.second);
        }
        out << '}';
    }
}

inline std::string dump(const Json& value) {
    std::ostringstream out;
    dump_into(out, value);
    return out.str();
}

inline Json object(std::initializer_list<std::pair<const std::string, Json>> items) {
    Json::object obj;
    for (const auto& item : items) {
        obj[item.first] = item.second;
    }
    return Json(std::move(obj));
}

inline Json array(std::initializer_list<Json> items) {
    Json::array arr;
    for (const auto& item : items) {
        arr.push_back(item);
    }
    return Json(std::move(arr));
}

} // namespace mini_json
