#pragma once
// Lightweight self-contained JSON parser/serializer for C++20.

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace rc {

struct Json;
using JsonArray = std::vector<Json>;
using JsonObject = std::map<std::string, Json>;

struct Json {
    using Storage = std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject>;
    Storage data;

    Json() : data(nullptr) {}
    Json(std::nullptr_t) : data(nullptr) {}
    Json(bool b) : data(b) {}
    Json(int i) : data(static_cast<double>(i)) {}
    Json(int64_t i) : data(static_cast<double>(i)) {}
    Json(uint64_t i) : data(static_cast<double>(i)) {}
    Json(double d) : data(d) {}
    Json(const char* s) : data(s ? std::string(s) : std::string()) {}
    Json(std::string s) : data(std::move(s)) {}
    Json(JsonArray a) : data(std::move(a)) {}
    Json(JsonObject o) : data(std::move(o)) {}

    static Json array() { return Json(JsonArray{}); }
    static Json object() { return Json(JsonObject{}); }

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(data); }
    bool is_bool() const { return std::holds_alternative<bool>(data); }
    bool is_num() const { return std::holds_alternative<double>(data); }
    bool is_str() const { return std::holds_alternative<std::string>(data); }
    bool is_arr() const { return std::holds_alternative<JsonArray>(data); }
    bool is_obj() const { return std::holds_alternative<JsonObject>(data); }

    bool as_bool(bool def = false) const {
        if (auto* p = std::get_if<bool>(&data)) return *p;
        return def;
    }
    double as_num(double def = 0.0) const {
        if (auto* p = std::get_if<double>(&data)) return *p;
        return def;
    }
    int64_t as_int(int64_t def = 0) const {
        if (auto* p = std::get_if<double>(&data)) return static_cast<int64_t>(std::llround(*p));
        return def;
    }
    std::optional<double> opt_num() const {
        if (auto* p = std::get_if<double>(&data)) return *p;
        return std::nullopt;
    }
    std::optional<int64_t> opt_int() const {
        if (auto* p = std::get_if<double>(&data)) return static_cast<int64_t>(std::llround(*p));
        return std::nullopt;
    }
    std::optional<bool> opt_bool() const {
        if (auto* p = std::get_if<bool>(&data)) return *p;
        return std::nullopt;
    }
    std::string as_str(const std::string& def = "") const {
        if (auto* p = std::get_if<std::string>(&data)) return *p;
        return def;
    }
    const JsonArray& as_arr() const {
        static const JsonArray empty;
        if (auto* p = std::get_if<JsonArray>(&data)) return *p;
        return empty;
    }
    JsonArray& mut_arr() {
        if (!is_arr()) data = JsonArray{};
        return std::get<JsonArray>(data);
    }
    const JsonObject& as_obj() const {
        static const JsonObject empty;
        if (auto* p = std::get_if<JsonObject>(&data)) return *p;
        return empty;
    }
    JsonObject& mut_obj() {
        if (!is_obj()) data = JsonObject{};
        return std::get<JsonObject>(data);
    }

    const Json& get(const std::string& key) const {
        static const Json null_val;
        if (auto* p = std::get_if<JsonObject>(&data)) {
            auto it = p->find(key);
            if (it != p->end()) return it->second;
        }
        return null_val;
    }

    bool has(const std::string& key) const {
        if (auto* p = std::get_if<JsonObject>(&data)) {
            return p->find(key) != p->end();
        }
        return false;
    }

    Json& operator[](const std::string& key) {
        return mut_obj()[key];
    }
    const Json& operator[](const std::string& key) const {
        return get(key);
    }

    std::string dump() const {
        std::string out;
        dump_into(out);
        return out;
    }

    static Json parse(const std::string& text) {
        size_t pos = 0;
        return parse_value(text, pos);
    }

private:
    static void skip_ws(const std::string& s, size_t& i) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    }

    static std::string parse_string(const std::string& s, size_t& i) {
        if (i >= s.size() || s[i] != '"') throw std::runtime_error("Expected '\"'");
        ++i;
        std::string out;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return out;
            if (c == '\\') {
                if (i >= s.size()) throw std::runtime_error("Unterminated escape");
                char e = s[i++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (i + 4 > s.size()) throw std::runtime_error("Bad unicode");
                        auto parse_hex4 = [&](size_t pos) -> unsigned {
                            unsigned val = 0;
                            for (size_t k = 0; k < 4; ++k) {
                                unsigned char ch = static_cast<unsigned char>(s[pos + k]);
                                if (!std::isxdigit(ch)) throw std::runtime_error("Invalid unicode hex");
                                val = (val << 4) | (ch >= 'a' ? (ch - 'a' + 10) : ch >= 'A' ? (ch - 'A' + 10) : (ch - '0'));
                            }
                            return val;
                        };
                        unsigned cp = parse_hex4(i);
                        i += 4;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (i + 6 > s.size() || s[i] != '\\' || s[i + 1] != 'u') {
                                throw std::runtime_error("Lone high surrogate");
                            }
                            unsigned low = parse_hex4(i + 2);
                            if (low < 0xDC00 || low > 0xDFFF) {
                                throw std::runtime_error("Invalid low surrogate");
                            }
                            i += 6;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            throw std::runtime_error("Lone low surrogate");
                        }
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else if (cp < 0x10000) {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        throw std::runtime_error("Unterminated string");
    }

    static constexpr int MAX_DEPTH = 64;

    static Json parse_value(const std::string& s, size_t& i, int depth = 0) {
        if (depth >= MAX_DEPTH) throw std::runtime_error("JSON nesting too deep");
        skip_ws(s, i);
        if (i >= s.size()) throw std::runtime_error("Unexpected EOF");
        char c = s[i];
        if (c == '"') return Json(parse_string(s, i));
        if (c == '{') {
            ++i;
            JsonObject obj;
            skip_ws(s, i);
            if (i < s.size() && s[i] == '}') { ++i; return Json(std::move(obj)); }
            while (true) {
                skip_ws(s, i);
                std::string key = parse_string(s, i);
                skip_ws(s, i);
                if (i >= s.size() || s[i] != ':') throw std::runtime_error("Expected ':'");
                ++i;
                obj.emplace(std::move(key), parse_value(s, i, depth + 1));
                skip_ws(s, i);
                if (i >= s.size()) throw std::runtime_error("Expected '}'");
                if (s[i] == '}') { ++i; break; }
                if (s[i] != ',') throw std::runtime_error("Expected ','");
                ++i;
            }
            return Json(std::move(obj));
        }
        if (c == '[') {
            ++i;
            JsonArray arr;
            skip_ws(s, i);
            if (i < s.size() && s[i] == ']') { ++i; return Json(std::move(arr)); }
            while (true) {
                arr.push_back(parse_value(s, i, depth + 1));
                skip_ws(s, i);
                if (i >= s.size()) throw std::runtime_error("Expected ']'");
                if (s[i] == ']') { ++i; break; }
                if (s[i] != ',') throw std::runtime_error("Expected ','");
                ++i;
            }
            return Json(std::move(arr));
        }
        if (s.compare(i, 4, "true") == 0) { i += 4; return Json(true); }
        if (s.compare(i, 5, "false") == 0) { i += 5; return Json(false); }
        if (s.compare(i, 4, "null") == 0) { i += 4; return Json(nullptr); }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            const char* start = s.c_str() + i;
            char* end = nullptr;
            double v = std::strtod(start, &end);
            if (end == start) throw std::runtime_error("Bad number");
            i = static_cast<size_t>(end - s.c_str());
            return Json(v);
        }
        throw std::runtime_error("Unexpected token");
    }

    static void escape_str(const std::string& s, std::string& out) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[7];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }

    void dump_into(std::string& out) const {
        if (is_null()) {
            out += "null";
        } else if (is_bool()) {
            out += as_bool() ? "true" : "false";
        } else if (is_num()) {
            double v = as_num();
            if (!std::isfinite(v)) {
                out += "null";
            } else if (std::floor(v) == v && std::abs(v) < 9e15) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
                out += buf;
            } else {
                char buf[48];
                std::snprintf(buf, sizeof(buf), "%.17g", v);
                out += buf;
            }
        } else if (is_str()) {
            escape_str(as_str(), out);
        } else if (is_arr()) {
            out.push_back('[');
            const auto& arr = as_arr();
            for (size_t k = 0; k < arr.size(); ++k) {
                if (k) out.push_back(',');
                arr[k].dump_into(out);
            }
            out.push_back(']');
        } else if (is_obj()) {
            out.push_back('{');
            const auto& obj = as_obj();
            bool first = true;
            for (const auto& [k, v] : obj) {
                if (!first) out.push_back(',');
                first = false;
                escape_str(k, out);
                out.push_back(':');
                v.dump_into(out);
            }
            out.push_back('}');
        }
    }
};

} // namespace rc
