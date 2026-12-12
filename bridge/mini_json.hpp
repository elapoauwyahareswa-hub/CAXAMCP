#pragma once
#include <string>
#include <vector>
#include <map>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <stdexcept>
#include <cstdint>

namespace mjson {

struct Value {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj; // preserve insertion order

    Value() = default;
    Value(std::nullptr_t) : type(Null) {}
    Value(bool v) : type(Bool), b(v) {}
    Value(int v) : type(Number), num(static_cast<double>(v)) {}
    Value(long v) : type(Number), num(static_cast<double>(v)) {}
    Value(long long v) : type(Number), num(static_cast<double>(v)) {}
    Value(unsigned long long v) : type(Number), num(static_cast<double>(v)) {}
    Value(double v) : type(Number), num(std::isfinite(v) ? v : 0.0) {}
    Value(const char* s) : type(String), str(s ? s : "") {}
    Value(std::string s) : type(String), str(std::move(s)) {}

    static Value array() { Value v; v.type = Array; return v; }
    static Value object() { Value v; v.type = Object; return v; }

    void push_back(Value v) {
        if (type != Array) type = Array;
        arr.push_back(std::move(v));
    }

    Value& operator[](const std::string& key) {
        if (type != Object) type = Object;
        for (auto& kv : obj) {
            if (kv.first == key) return kv.second;
        }
        obj.emplace_back(key, Value());
        return obj.back().second;
    }

    bool has(const std::string& key) const {
        if (type != Object) return false;
        for (const auto& kv : obj) if (kv.first == key) return true;
        return false;
    }

    const Value* get(const std::string& key) const {
        if (type != Object) return nullptr;
        for (const auto& kv : obj) if (kv.first == key) return &kv.second;
        return nullptr;
    }

    std::string as_string(const std::string& def = "") const {
        return type == String ? str : def;
    }
    double as_double(double def = 0.0) const {
        return type == Number ? num : def;
    }
    int as_int(int def = 0) const {
        return type == Number ? static_cast<int>(num) : def;
    }
    long long as_int64(long long def = 0) const {
        return type == Number ? static_cast<long long>(num) : def;
    }
    bool as_bool(bool def = false) const {
        return type == Bool ? b : def;
    }

    static std::string escape_str(const std::string& s) {
        std::string out;
        out.reserve(s.size() + 8);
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
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
        return out;
    }

    std::string dump() const {
        switch (type) {
            case Null: return "null";
            case Bool: return b ? "true" : "false";
            case Number: {
                if (std::floor(num) == num && std::fabs(num) < 9e15) {
                    return std::to_string(static_cast<long long>(num));
                }
                std::ostringstream oss;
                oss << std::setprecision(12) << num;
                return oss.str();
            }
            case String: return escape_str(str);
            case Array: {
                std::string out = "[";
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (i) out += ",";
                    out += arr[i].dump();
                }
                out += "]";
                return out;
            }
            case Object: {
                std::string out = "{";
                for (size_t i = 0; i < obj.size(); ++i) {
                    if (i) out += ",";
                    out += escape_str(obj[i].first) + ":" + obj[i].second.dump();
                }
                out += "}";
                return out;
            }
        }
        return "null";
    }
};

class Parser {
    const std::string& s_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) ++pos_;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) out.push_back(static_cast<char>(cp));
        else if (cp <= 0x7FF) {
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

    uint32_t parse_hex4() {
        if (pos_ + 4 > s_.size()) throw std::runtime_error("truncated unicode escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (c - '0');
            else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
            else throw std::runtime_error("invalid hex digit");
        }
        return v;
    }

    std::string parse_string() {
        if (s_[pos_] != '"') throw std::runtime_error("expected '\"'");
        ++pos_;
        std::string out;
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= s_.size()) throw std::runtime_error("unterminated escape");
                char e = s_[pos_++];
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
                        uint32_t cp = parse_hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = parse_hex4();
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        throw std::runtime_error("unterminated string");
    }

    Value parse_val() {
        skip_ws();
        if (pos_ >= s_.size()) throw std::runtime_error("unexpected end of JSON");
        char c = s_[pos_];
        if (c == '"') return Value(parse_string());
        if (c == '{') {
            ++pos_;
            Value obj = Value::object();
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return obj; }
            while (true) {
                skip_ws();
                std::string k = parse_string();
                skip_ws();
                if (pos_ >= s_.size() || s_[pos_] != ':') throw std::runtime_error("expected ':'");
                ++pos_;
                obj[k] = parse_val();
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
                if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return obj; }
                throw std::runtime_error("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++pos_;
            Value arr = Value::array();
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return arr; }
            while (true) {
                arr.push_back(parse_val());
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
                if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return arr; }
                throw std::runtime_error("expected ',' or ']'");
            }
        }
        if (s_.compare(pos_, 4, "true") == 0) { pos_ += 4; return Value(true); }
        if (s_.compare(pos_, 5, "false") == 0) { pos_ += 5; return Value(false); }
        if (s_.compare(pos_, 4, "null") == 0) { pos_ += 4; return Value(nullptr); }
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        while (pos_ < s_.size() && ((s_[pos_] >= '0' && s_[pos_] <= '9') || s_[pos_] == '.' || s_[pos_] == 'e' || s_[pos_] == 'E' || s_[pos_] == '+' || s_[pos_] == '-')) {
            ++pos_;
        }
        if (pos_ == start) throw std::runtime_error("invalid token");
        return Value(std::stod(s_.substr(start, pos_ - start)));
    }

public:
    explicit Parser(const std::string& s) : s_(s) {}
    Value parse() { return parse_val(); }
};

inline Value parse(const std::string& s) {
    return Parser(s).parse();
}

} // namespace mjson
