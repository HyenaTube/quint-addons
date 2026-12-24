// SPDX-License-Identifier: GPL-3.0-or-later
#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mb {

long utf8Length(std::string_view s) {
    long count = 0;
    for (std::size_t i = 0; i < s.size(); ++count) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        unsigned extra = 0, min = 0, cp = 0;
        if (c < 0x80) { ++i; continue; }
        if ((c & 0xe0) == 0xc0) { extra = 1; min = 0x80; cp = c & 0x1f; }
        else if ((c & 0xf0) == 0xe0) { extra = 2; min = 0x800; cp = c & 0x0f; }
        else if ((c & 0xf8) == 0xf0) { extra = 3; min = 0x10000; cp = c & 0x07; }
        else return -1;
        if (s.size() - i <= extra) return -1;
        for (unsigned k = 1; k <= extra; ++k) {
            const unsigned char n = static_cast<unsigned char>(s[i + k]);
            if ((n & 0xc0) != 0x80) return -1;
            cp = (cp << 6) | (n & 0x3f);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return -1;
        i += extra + 1;
    }
    return count;
}

bool Json::isInteger() const {
    return type_ == Type::Number && std::floor(num_) == num_ && std::fabs(num_) <= 9007199254740991.0;
}

const Json* Json::find(std::string_view key) const {
    for (const auto& m : obj_)
        if (m.first == key) return &m.second;
    return nullptr;
}

void Json::set(std::string key, Json value) {
    for (auto& m : obj_)
        if (m.first == key) { m.second = std::move(value); return; }
    obj_.emplace_back(std::move(key), std::move(value));
}

static void writeString(const std::string& s, std::string& out) {
    out += '"';
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20 || c == 0x7f) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                out += b;
            } else out += ch;
        }
    }
    out += '"';
}

void Json::write(std::string& out) const {
    switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += bool_ ? "true" : "false"; break;
    case Type::Number: {
        char b[40];
        if (isInteger()) std::snprintf(b, sizeof b, "%lld", static_cast<long long>(num_));
        else std::snprintf(b, sizeof b, "%.17g", num_);
        out += b;
        break;
    }
    case Type::String: writeString(str_, out); break;
    case Type::Array: {
        out += '[';
        bool first = true;
        for (const auto& v : arr_) { if (!first) out += ','; first = false; v.write(out); }
        out += ']';
        break;
    }
    case Type::Object: {
        out += '{';
        bool first = true;
        for (const auto& m : obj_) {
            if (!first) out += ',';
            first = false;
            writeString(m.first, out);
            out += ':';
            m.second.write(out);
        }
        out += '}';
        break;
    }
    }
}

std::string Json::dump() const { std::string s; write(s); return s; }

namespace {
struct Parser {
    std::string_view t;
    std::size_t i = 0;
    std::string error;
    static constexpr int maxDepth = 32;

    bool fail(const char* why) {
        if (error.empty()) error = std::string(why) + " at byte " + std::to_string(i);
        return false;
    }
    void space() { while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i; }
    bool word(std::string_view w) {
        if (t.substr(i, w.size()) != w) return fail("unexpected text");
        i += w.size();
        return true;
    }
    bool hex4(unsigned& v) {
        v = 0;
        if (t.size() - i < 4) return fail("short \\u escape");
        for (int k = 0; k < 4; ++k, ++i) {
            const char c = t[i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') v |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= unsigned(c - 'A' + 10);
            else return fail("bad \\u escape");
        }
        return true;
    }
    static void append(unsigned cp, std::string& s) {
        if (cp < 0x80) s += char(cp);
        else if (cp < 0x800) { s += char(0xc0 | cp >> 6); s += char(0x80 | (cp & 0x3f)); }
        else if (cp < 0x10000) { s += char(0xe0 | cp >> 12); s += char(0x80 | (cp >> 6 & 0x3f)); s += char(0x80 | (cp & 0x3f)); }
        else { s += char(0xf0 | cp >> 18); s += char(0x80 | (cp >> 12 & 0x3f)); s += char(0x80 | (cp >> 6 & 0x3f)); s += char(0x80 | (cp & 0x3f)); }
    }
    bool string(std::string& s) {
        ++i;
        while (i < t.size()) {
            const char c = t[i];
            if (c == '"') { ++i; return true; }
            if (static_cast<unsigned char>(c) < 0x20) return fail("control character in string");
            if (c != '\\') { s += c; ++i; continue; }
            if (++i >= t.size()) break;
            const char e = t[i++];
            switch (e) {
            case '"': case '\\': case '/': s += e; break;
            case 'b': s += '\b'; break;
            case 'f': s += '\f'; break;
            case 'n': s += '\n'; break;
            case 'r': s += '\r'; break;
            case 't': s += '\t'; break;
            case 'u': {
                unsigned cp = 0, low = 0;
                if (!hex4(cp)) return false;
                if (cp >= 0xdc00 && cp <= 0xdfff) return fail("lone surrogate");
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (t.substr(i, 2) != "\\u") return fail("lone surrogate");
                    i += 2;
                    if (!hex4(low)) return false;
                    if (low < 0xdc00 || low > 0xdfff) return fail("lone surrogate");
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                }
                append(cp, s);
                break;
            }
            default: return fail("bad escape");
            }
        }
        return fail("unfinished string");
    }
    bool digits() {
        const auto start = i;
        while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
        return i > start;
    }
    bool number(Json& out) {
        const auto start = i;
        if (t[i] == '-') ++i;
        if (i < t.size() && t[i] == '0') ++i;
        else if (!digits()) return fail("bad number");
        if (i < t.size() && t[i] == '.') { ++i; if (!digits()) return fail("bad number"); }
        if (i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
            ++i;
            if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
            if (!digits()) return fail("bad number");
        }
        const double v = std::strtod(std::string(t.substr(start, i - start)).c_str(), nullptr);
        if (!std::isfinite(v)) return fail("number out of range");
        out = Json(v);
        return true;
    }
    bool value(Json& out, int depth) {
        if (depth > maxDepth) return fail("nested too deeply");
        space();
        if (i >= t.size()) return fail("unexpected end");
        switch (t[i]) {
        case 'n': out = Json(); return word("null");
        case 't': out = Json(true); return word("true");
        case 'f': out = Json(false); return word("false");
        case '"': { std::string s; if (!string(s)) return false; out = Json(std::move(s)); return true; }
        case '[':
            out = Json::array();
            ++i; space();
            if (i < t.size() && t[i] == ']') { ++i; return true; }
            for (;;) {
                Json v;
                if (!value(v, depth + 1)) return false;
                out.push(std::move(v));
                space();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == ']') { ++i; return true; }
                return fail("expected , or ]");
            }
        case '{': {
            // Collected first: Json::set would make a large hostile object quadratic.
            std::vector<Json::Member> members;
            ++i; space();
            if (i < t.size() && t[i] == '}') { ++i; out = Json::object(); return true; }
            for (;;) {
                space();
                if (i >= t.size() || t[i] != '"') return fail("expected a name");
                if (members.size() >= 256) return fail("too many members");
                std::string k;
                if (!string(k)) return false;
                for (const auto& m : members) if (m.first == k) return fail("duplicate name");
                space();
                if (i >= t.size() || t[i] != ':') return fail("expected :");
                ++i;
                Json v;
                if (!value(v, depth + 1)) return false;
                members.emplace_back(std::move(k), std::move(v));
                space();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == '}') { ++i; out = Json::object(std::move(members)); return true; }
                return fail("expected , or }");
            }
        }
        default: return number(out);
        }
    }
};
}  // namespace

bool Json::parse(std::string_view text, Json& out, std::string& error) {
    if (utf8Length(text) < 0) { error = "not valid UTF-8"; return false; }
    Parser p{text, 0, {}};
    if (!p.value(out, 0)) { error = p.error; return false; }
    p.space();
    if (p.i != text.size()) { p.fail("text after the value"); error = p.error; return false; }
    return true;
}

}  // namespace mb
