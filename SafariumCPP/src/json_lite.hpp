#pragma once
#include "utf8.hpp"
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace safarium {

struct Json {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool bval = false;
    double nval = 0.0;
    std::string sval;
    std::vector<Json> aval;
    std::map<std::string, Json> oval;

    Json() = default;
    Json(std::nullptr_t) : type(Type::Null) {}
    Json(bool b) : type(Type::Bool), bval(b) {}
    Json(int n) : type(Type::Number), nval((double)n) {}
    Json(int64_t n) : type(Type::Number), nval((double)n) {}
    Json(double d) : type(Type::Number), nval(d) {}
    Json(const char* s) : type(Type::String), sval(s ? s : "") {}
    Json(std::string s) : type(Type::String), sval(std::move(s)) {}

    static Json array() { Json j; j.type = Type::Array; return j; }
    static Json object() { Json j; j.type = Type::Object; return j; }

    bool isNull()   const { return type == Type::Null; }
    bool isBool()   const { return type == Type::Bool; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }
    bool isArray()  const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }

    bool asBool(bool def = false) const { return isBool() ? bval : def; }
    double asDouble(double def = 0.0) const { return isNumber() ? nval : def; }
    int asInt(int def = 0) const { return isNumber() ? (int)nval : def; }
    int64_t asInt64(int64_t def = 0) const { return isNumber() ? (int64_t)nval : def; }
    std::string asString(const std::string& def = "") const { return isString() ? sval : def; }

    bool has(const std::string& k) const { return isObject() && oval.find(k) != oval.end(); }
    const Json& get(const std::string& k) const {
        static const Json kNull;
        if (!isObject()) return kNull;
        auto it = oval.find(k);
        return it == oval.end() ? kNull : it->second;
    }
    Json& operator[](const std::string& k) {
        if (!isObject()) { type = Type::Object; oval.clear(); }
        return oval[k];
    }
    void push(Json v) {
        if (!isArray()) { type = Type::Array; aval.clear(); }
        aval.push_back(std::move(v));
    }

    static std::string escape(const std::string& s, bool forJavaScript = false) {
        std::string out;
        out.reserve(s.size() + 2);
        out.push_back('"');
        for (size_t i = 0; i < s.size(); ++i) {
            unsigned char c = s[i];
            if (forJavaScript && c == 0xe2 && i + 2 < s.size() && uint8_t(s[i + 1]) == 0x80 &&
                (uint8_t(s[i + 2]) == 0xa8 || uint8_t(s[i + 2]) == 0xa9)) {
                out += uint8_t(s[i + 2]) == 0xa8 ? "\\u2028" : "\\u2029";
                i += 2;
                continue;
            }
            switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || (forJavaScript && (c == '<' || c == 0x7f))) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04X", unsigned(c));
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
            }
        }
        out.push_back('"');
        return out;
    }

    void dumpTo(std::string& out, int indent = -1, int depth = 0) const {
        auto nl = [&]() {
            if (indent >= 0) { out.push_back('\n'); out.append((size_t)(depth * indent), ' '); }
        };
        switch (type) {
        case Type::Null:   out += "null"; break;
        case Type::Bool:   out += bval ? "true" : "false"; break;
        case Type::Number: {
            if (!std::isfinite(nval)) { out += "0"; break; }
            double ip;
            if (std::modf(nval, &ip) == 0.0 && std::abs(nval) < 9e15) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lld", (long long)ip);
                out += buf;
            } else {
                char buf[48];
                // Preserve fractional timestamps across a save and reload.
                const auto result = std::to_chars(buf, buf + sizeof(buf), nval);
                out.append(buf, result.ptr);
            }
            break;
        }
        case Type::String: out += escape(sval); break;
        case Type::Array: {
            out.push_back('[');
            for (size_t i = 0; i < aval.size(); ++i) {
                if (i > 0) out.push_back(',');
                if (indent >= 0) { out.push_back('\n'); out.append((size_t)((depth + 1) * indent), ' '); }
                aval[i].dumpTo(out, indent, depth + 1);
            }
            if (!aval.empty()) nl();
            out.push_back(']');
            break;
        }
        case Type::Object: {
            out.push_back('{');
            bool first = true;
            for (const auto& [k, v] : oval) {
                if (!first) out.push_back(',');
                first = false;
                if (indent >= 0) { out.push_back('\n'); out.append((size_t)((depth + 1) * indent), ' '); }
                out += escape(k);
                out += (indent >= 0) ? ": " : ":";
                v.dumpTo(out, indent, depth + 1);
            }
            if (!oval.empty()) nl();
            out.push_back('}');
            break;
        }
        }
    }

    std::string dump(int indent = 2) const {
        std::string out;
        dumpTo(out, indent, 0);
        return out;
    }

    struct Parser {
        const std::string& s;
        size_t i = 0;
        void skipWs() {
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
        }
        bool hexQuad(uint32_t& value) {
            if (i + 4 > s.size()) return false;
            value = 0;
            for (int k = 0; k < 4; ++k) {
                char c = s[i++];
                value <<= 4;
                if (c >= '0' && c <= '9') value |= c - '0';
                else if (c >= 'a' && c <= 'f') value |= c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') value |= c - 'A' + 10;
                else return false;
            }
            return true;
        }
        bool parseString(std::string& out) {
            if (i >= s.size() || s[i] != '"') return false;
            ++i;
            out.clear();
            while (i < s.size()) {
                char c = s[i++];
                if (c == '"') return true;
                if (c == '\\' && i < s.size()) {
                    char e = s[i++];
                    switch (e) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp;
                        if (!hexQuad(cp)) return false;
                        if (cp >= 0xd800 && cp <= 0xdbff) {
                            uint32_t low;
                            if (s.compare(i, 2, "\\u") != 0) return false;
                            i += 2;
                            if (!hexQuad(low) || low < 0xdc00 || low > 0xdfff) return false;
                            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                        }
                        if (!appendScalar(out, cp)) return false;
                        break;
                    }
                    default: return false;
                    }
                } else {
                    if (static_cast<unsigned char>(c) < 32) return false;
                    out.push_back(c);
                }
            }
            return false;
        }
        bool parseValue(Json& out, int depth = 0) {
            if (depth > 64) return false;
            skipWs();
            if (i >= s.size()) return false;
            char c = s[i];
            if (c == 'n' && s.compare(i, 4, "null") == 0) { i += 4; out = Json(nullptr); return true; }
            if (c == 't' && s.compare(i, 4, "true") == 0) { i += 4; out = Json(true); return true; }
            if (c == 'f' && s.compare(i, 5, "false") == 0) { i += 5; out = Json(false); return true; }
            if (c == '"') {
                std::string str;
                if (!parseString(str)) return false;
                out = Json(std::move(str));
                return true;
            }
            if (c == '[') {
                ++i;
                out = Json::array();
                skipWs();
                if (i < s.size() && s[i] == ']') { ++i; return true; }
                while (i < s.size()) {
                    Json el;
                    if (!parseValue(el, depth + 1)) return false;
                    out.aval.push_back(std::move(el));
                    skipWs();
                    if (i < s.size() && s[i] == ',') { ++i; continue; }
                    if (i < s.size() && s[i] == ']') { ++i; return true; }
                    return false;
                }
                return false;
            }
            if (c == '{') {
                ++i;
                out = Json::object();
                skipWs();
                if (i < s.size() && s[i] == '}') { ++i; return true; }
                while (i < s.size()) {
                    skipWs();
                    std::string k;
                    if (!parseString(k)) return false;
                    skipWs();
                    if (i >= s.size() || s[i] != ':') return false;
                    ++i;
                    Json v;
                    if (!parseValue(v, depth + 1)) return false;
                    out.oval[std::move(k)] = std::move(v);
                    skipWs();
                    if (i < s.size() && s[i] == ',') { ++i; continue; }
                    if (i < s.size() && s[i] == '}') { ++i; return true; }
                    return false;
                }
                return false;
            }
            if (c == '-' || (c >= '0' && c <= '9')) {
                size_t start = i;
                if (s[i] == '-') ++i;
                while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
                if (i < s.size() && s[i] == '.') {
                    ++i;
                    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
                }
                if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                    ++i;
                    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
                    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
                }
                out = Json(std::strtod(s.c_str() + start, nullptr));
                return true;
            }
            return false;
        }
    };

    static bool parse(const std::string& text, Json& out) {
        Parser p{text, 0};
        return p.parseValue(out, 0);
    }

    static bool readFile(const std::string& path, std::string& txt) {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        // Reading the raw stream buffer can throw on an unreadable store
        // even with stream exceptions disabled. Check the stream's error bits.
        txt.clear();
        char buffer[8192];
        do {
            ifs.read(buffer, sizeof(buffer));
            txt.append(buffer, size_t(ifs.gcount()));
        } while (ifs);
        return ifs.eof() && !ifs.bad();
    }

    static bool loadFile(const std::string& path, Json& out) {
        std::string txt;
        return readFile(path, txt) && parse(txt, out);
    }

    static bool saveFile(const std::string& path, const Json& val, int indent = 2) {
        std::ofstream ofs(path, std::ios::trunc);
        if (!ofs) return false;
        ofs << val.dump(indent) << "\n";
        ofs.close();
        return ofs.good();
    }
};

} // namespace safarium
