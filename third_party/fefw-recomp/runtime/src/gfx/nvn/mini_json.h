// SPDX-License-Identifier: GPL-3.0-or-later
// A small JSON reader and string escaper for the debug tools' parameters (nvn_debug_tools.cpp). Parses a whole document into
// a tree; anything malformed gives a null root and `error`. Numbers are doubles (addresses go as "0x..." strings).
#pragma once
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace nxrt::minijson {

struct Value {
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Value> a;
    std::map<std::string, Value> o;

    const Value* get(const std::string& key) const {
        if (kind != Object) return nullptr;
        auto it = o.find(key);
        return it == o.end() ? nullptr : &it->second;
    }
    double num(const std::string& key, double def) const {
        const Value* v = get(key);
        return v && v->kind == Number ? v->n : def;
    }
    std::string str(const std::string& key, const std::string& def = {}) const {
        const Value* v = get(key);
        return v && v->kind == String ? v->s : def;
    }
    bool flag(const std::string& key, bool def) const {
        const Value* v = get(key);
        return v && v->kind == Bool ? v->b : def;
    }
};

class Parser {
public:
    explicit Parser(const std::string& t) : t_(t) {}
    bool parse(Value& out, std::string* error) {
        ws();
        if (!value(out, 0)) { if (error) *error = "bad JSON at offset " + std::to_string(i_); return false; }
        ws();
        if (i_ != t_.size()) { if (error) *error = "trailing characters in JSON"; return false; }
        return true;
    }

private:
    const std::string& t_;
    size_t i_ = 0;
    void ws() { while (i_ < t_.size() && std::isspace(static_cast<unsigned char>(t_[i_]))) ++i_; }
    bool lit(const char* w) {
        size_t n = std::char_traits<char>::length(w);
        if (t_.compare(i_, n, w) != 0) return false;
        i_ += n;
        return true;
    }
    bool string(std::string& out) {
        if (i_ >= t_.size() || t_[i_] != '"') return false;
        ++i_;
        while (i_ < t_.size()) {
            char c = t_[i_++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i_ >= t_.size()) return false;
            char e = t_[i_++];
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                if (i_ + 4 > t_.size()) return false;
                unsigned cp = static_cast<unsigned>(std::strtoul(t_.substr(i_, 4).c_str(), nullptr, 16));
                i_ += 4;
                if (cp < 0x80) out += static_cast<char>(cp);
                else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
                else { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
                break;
            }
            default: out += e; break;
            }
        }
        return false;
    }
    bool value(Value& v, int depth) {
        if (depth > 64 || i_ >= t_.size()) return false;
        char c = t_[i_];
        if (c == '{') {
            v.kind = Value::Object;
            ++i_; ws();
            if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
            for (;;) {
                std::string k;
                ws();
                if (!string(k)) return false;
                ws();
                if (i_ >= t_.size() || t_[i_++] != ':') return false;
                ws();
                if (!value(v.o[k], depth + 1)) return false;
                ws();
                if (i_ >= t_.size()) return false;
                if (t_[i_] == ',') { ++i_; continue; }
                if (t_[i_] == '}') { ++i_; return true; }
                return false;
            }
        }
        if (c == '[') {
            v.kind = Value::Array;
            ++i_; ws();
            if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
            for (;;) {
                v.a.emplace_back();
                ws();
                if (!value(v.a.back(), depth + 1)) return false;
                ws();
                if (i_ >= t_.size()) return false;
                if (t_[i_] == ',') { ++i_; continue; }
                if (t_[i_] == ']') { ++i_; return true; }
                return false;
            }
        }
        if (c == '"') { v.kind = Value::String; return string(v.s); }
        if (lit("true")) { v.kind = Value::Bool; v.b = true; return true; }
        if (lit("false")) { v.kind = Value::Bool; v.b = false; return true; }
        if (lit("null")) { v.kind = Value::Null; return true; }
        const char* start = t_.c_str() + i_;
        char* end = nullptr;
        v.n = std::strtod(start, &end);
        if (end == start) return false;
        v.kind = Value::Number;
        i_ += static_cast<size_t>(end - start);
        return true;
    }
};

inline bool parse(const std::string& text, Value& out, std::string* error = nullptr) {
    return Parser(text).parse(out, error);
}

/// `s` as a quoted JSON string. Bytes that are not valid UTF-8 (game strings in log lines) become '?', so the result always parses.
inline std::string quote(const std::string& s) {
    std::string r = "\"";
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x80) {
            const size_t len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
            bool ok = len != 0 && i + len <= s.size();
            for (size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
            if (ok) { r.append(s, i, len); i += len - 1; }
            else r += '?';
            continue;
        }
        switch (c) {
        case '"': r += "\\\""; break;
        case '\\': r += "\\\\"; break;
        case '\n': r += "\\n"; break;
        case '\r': r += "\\r"; break;
        case '\t': r += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); r += b; }
            else r += static_cast<char>(c);
        }
    }
    return r + "\"";
}

}  // namespace nxrt::minijson
