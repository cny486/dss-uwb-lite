#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace simple_json {

class JsonError : public std::runtime_error {
public:
    explicit JsonError(const std::string& msg) : std::runtime_error(msg) {}
};

class Value;
using Object = std::map<std::string, Value>;
using Array = std::vector<Value>;

class Value {
public:
    using Variant = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

    Value() : data_(nullptr) {}
    Value(std::nullptr_t) : data_(nullptr) {}
    Value(bool b) : data_(b) {}
    Value(double num) : data_(num) {}
    Value(int num) : data_(static_cast<double>(num)) {}
    Value(int64_t num) : data_(static_cast<double>(num)) {}
    Value(const char* str) : data_(std::string(str)) {}
    Value(std::string str) : data_(std::move(str)) {}
    Value(std::string_view str) : data_(std::string(str)) {}
    Value(Array arr) : data_(std::move(arr)) {}
    Value(Object obj) : data_(std::move(obj)) {}

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(data_); }
    bool is_bool() const { return std::holds_alternative<bool>(data_); }
    bool is_number() const { return std::holds_alternative<double>(data_); }
    bool is_string() const { return std::holds_alternative<std::string>(data_); }
    bool is_array() const { return std::holds_alternative<Array>(data_); }
    bool is_object() const { return std::holds_alternative<Object>(data_); }

    bool as_bool() const {
        if (!is_bool()) throw JsonError("value is not bool");
        return std::get<bool>(data_);
    }

    double as_number() const {
        if (!is_number()) throw JsonError("value is not number");
        return std::get<double>(data_);
    }

    const std::string& as_string() const {
        if (!is_string()) throw JsonError("value is not string");
        return std::get<std::string>(data_);
    }

    const Array& as_array() const {
        if (!is_array()) throw JsonError("value is not array");
        return std::get<Array>(data_);
    }

    const Object& as_object() const {
        if (!is_object()) throw JsonError("value is not object");
        return std::get<Object>(data_);
    }

    Array& as_array() {
        if (!is_array()) throw JsonError("value is not array");
        return std::get<Array>(data_);
    }

    Object& as_object() {
        if (!is_object()) throw JsonError("value is not object");
        return std::get<Object>(data_);
    }

    bool contains(const std::string& key) const {
        if (!is_object()) return false;
        const auto& obj = std::get<Object>(data_);
        return obj.find(key) != obj.end();
    }

    Value& operator[](const std::string& key) {
        if (!is_object()) data_ = Object{};
        return std::get<Object>(data_)[key];
    }

    const Value& operator[](const std::string& key) const {
        if (!is_object()) throw JsonError("value is not object");
        const auto& obj = std::get<Object>(data_);
        auto it = obj.find(key);
        if (it == obj.end()) throw JsonError("key not found: " + key);
        return it->second;
    }

    Value& operator[](size_t idx) {
        if (!is_array()) throw JsonError("value is not array");
        auto& arr = std::get<Array>(data_);
        if (idx >= arr.size()) throw JsonError("array index out of range");
        return arr[idx];
    }

    const Value& operator[](size_t idx) const {
        if (!is_array()) throw JsonError("value is not array");
        const auto& arr = std::get<Array>(data_);
        if (idx >= arr.size()) throw JsonError("array index out of range");
        return arr[idx];
    }

    const Variant& variant() const { return data_; }
    Variant& variant() { return data_; }

private:
    Variant data_;
};

namespace detail {

inline void skip_ws(const std::string& s, size_t& pos) {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
    }
}

inline void expect(const std::string& s, size_t& pos, std::string_view literal) {
    if (s.compare(pos, literal.size(), literal) != 0) {
        throw JsonError("expected '" + std::string(literal) + "'");
    }
    pos += literal.size();
}

inline char read_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

inline Value parse_value(const std::string& s, size_t& pos);

inline std::string parse_string(const std::string& s, size_t& pos) {
    if (s[pos] != '"') throw JsonError("expected string");
    ++pos;
    std::string result;
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') break;
        if (c == '\\') {
            if (pos >= s.size()) throw JsonError("invalid escape");
            char esc = s[pos++];
            switch (esc) {
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case '/': result.push_back('/'); break;
                case 'b': result.push_back('\b'); break;
                case 'f': result.push_back('\f'); break;
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                case 'u': {
                    if (pos + 4 > s.size()) throw JsonError("invalid unicode escape");
                    int code = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = read_hex(s[pos++]);
                        if (h < 0) throw JsonError("invalid unicode escape");
                        code = (code << 4) | h;
                    }
                    if (code <= 0x7F) {
                        result.push_back(static_cast<char>(code));
                    } else if (code <= 0x7FF) {
                        result.push_back(static_cast<char>(0xC0 | ((code >> 6) & 0x1F)));
                        result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    } else {
                        result.push_back(static_cast<char>(0xE0 | ((code >> 12) & 0x0F)));
                        result.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                        result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    }
                    break;
                }
                default:
                    throw JsonError("invalid escape sequence");
            }
        } else {
            result.push_back(c);
        }
    }
    return result;
}

inline Value parse_number(const std::string& s, size_t& pos) {
    size_t start = pos;
    if (s[pos] == '-') ++pos;
    if (pos >= s.size()) throw JsonError("invalid number");
    if (s[pos] == '0') {
        ++pos;
    } else {
        if (!std::isdigit(static_cast<unsigned char>(s[pos]))) throw JsonError("invalid number");
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    }
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) throw JsonError("invalid number");
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    }
    if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
        ++pos;
        if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) throw JsonError("invalid number");
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    }
    double val = std::stod(s.substr(start, pos - start));
    return Value(val);
}

inline Value parse_array(const std::string& s, size_t& pos) {
    if (s[pos] != '[') throw JsonError("expected array");
    ++pos;
    Array arr;
    skip_ws(s, pos);
    if (pos < s.size() && s[pos] == ']') {
        ++pos;
        return Value(std::move(arr));
    }
    while (pos < s.size()) {
        arr.push_back(parse_value(s, pos));
        skip_ws(s, pos);
        if (pos >= s.size()) throw JsonError("unterminated array");
        if (s[pos] == ',') {
            ++pos;
            skip_ws(s, pos);
            continue;
        }
        if (s[pos] == ']') {
            ++pos;
            break;
        }
        throw JsonError("expected ',' or ']' in array");
    }
    return Value(std::move(arr));
}

inline Value parse_object(const std::string& s, size_t& pos) {
    if (s[pos] != '{') throw JsonError("expected object");
    ++pos;
    Object obj;
    skip_ws(s, pos);
    if (pos < s.size() && s[pos] == '}') {
        ++pos;
        return Value(std::move(obj));
    }
    while (pos < s.size()) {
        skip_ws(s, pos);
        std::string key = parse_string(s, pos);
        skip_ws(s, pos);
        if (pos >= s.size() || s[pos] != ':') throw JsonError("expected ':' in object");
        ++pos;
        skip_ws(s, pos);
        obj.emplace(std::move(key), parse_value(s, pos));
        skip_ws(s, pos);
        if (pos >= s.size()) throw JsonError("unterminated object");
        if (s[pos] == ',') {
            ++pos;
            skip_ws(s, pos);
            continue;
        }
        if (s[pos] == '}') {
            ++pos;
            break;
        }
        throw JsonError("expected ',' or '}' in object");
    }
    return Value(std::move(obj));
}

inline Value parse_value(const std::string& s, size_t& pos) {
    skip_ws(s, pos);
    if (pos >= s.size()) throw JsonError("unexpected end of input");
    char c = s[pos];
    if (c == '"') return Value(parse_string(s, pos));
    if (c == '{') return parse_object(s, pos);
    if (c == '[') return parse_array(s, pos);
    if (c == 't') {
        expect(s, pos, "true");
        return Value(true);
    }
    if (c == 'f') {
        expect(s, pos, "false");
        return Value(false);
    }
    if (c == 'n') {
        expect(s, pos, "null");
        return Value(nullptr);
    }
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
        return parse_number(s, pos);
    }
    throw JsonError("invalid value");
}

inline void dump_internal(const Value& v, std::string& out, int indent, int depth);

inline void append_indent(std::string& out, int indent, int depth) {
    if (indent < 0) return;
    out.push_back('\n');
    out.append(static_cast<size_t>(indent * depth), ' ');
}

inline void dump_string(const std::string& s, std::string& out) {
    out.push_back('"');
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

inline void dump_internal(const Value& v, std::string& out, int indent, int depth) {
    const auto& var = v.variant();
    if (std::holds_alternative<std::nullptr_t>(var)) {
        out += "null";
    } else if (std::holds_alternative<bool>(var)) {
        out += std::get<bool>(var) ? "true" : "false";
    } else if (std::holds_alternative<double>(var)) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.15g", std::get<double>(var));
        out += buf;
    } else if (std::holds_alternative<std::string>(var)) {
        dump_string(std::get<std::string>(var), out);
    } else if (std::holds_alternative<Array>(var)) {
        const auto& arr = std::get<Array>(var);
        out.push_back('[');
        bool first = true;
        for (const auto& elem : arr) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            append_indent(out, indent, depth + 1);
            dump_internal(elem, out, indent, depth + 1);
        }
        if (!arr.empty() && indent >= 0) {
            append_indent(out, indent, depth);
        }
        out.push_back(']');
    } else if (std::holds_alternative<Object>(var)) {
        const auto& obj = std::get<Object>(var);
        out.push_back('{');
        bool first = true;
        for (const auto& [key, val] : obj) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            append_indent(out, indent, depth + 1);
            dump_string(key, out);
            out.push_back(':');
            if (indent >= 0) out.push_back(' ');
            dump_internal(val, out, indent, depth + 1);
        }
        if (!obj.empty() && indent >= 0) {
            append_indent(out, indent, depth);
        }
        out.push_back('}');
    }
}

} // namespace detail

inline Value parse(const std::string& input) {
    size_t pos = 0;
    Value v = detail::parse_value(input, pos);
    detail::skip_ws(input, pos);
    if (pos != input.size()) {
        throw JsonError("trailing characters after JSON document");
    }
    return v;
}

inline Value parse(std::string_view input) {
    return parse(std::string(input));
}

inline std::string dump(const Value& v, int indent = -1) {
    std::string out;
    detail::dump_internal(v, out, indent, 0);
    return out;
}

inline Value object() { return Value(Object{}); }
inline Value array() { return Value(Array{}); }

} // namespace simple_json
