// json_min.h —— 极简 JSON 解析（UI 与本机接口共用的老实现）
//
// 只支持对象/数组/字符串/数字/布尔/null；错误一律置 fail，不做异常。
// 之所以自己写：整个程序不引第三方 JSON 库，接口格式也完全由自己控制。
#pragma once

#include <windows.h>   // MultiByteToWideChar
#include <stdlib.h>    // strtod / _strtoi64
#include <string>
#include <vector>

// ---------- 极简 JSON ----------
struct JVal {
    enum Type { NUL, NUM, STR, BOOL, ARR, OBJ } t = NUL;
    double num = 0;
    bool   b = false;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* get(const char* k) const {
        if (t != OBJ) return nullptr;
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    long long asInt() const {
        if (t == NUM) return (long long)(num < 0 ? num - 0.5 : num + 0.5);
        if (t == STR) return _strtoi64(str.c_str(), nullptr, 10);
        return 0;
    }
    std::wstring asW() const {
        if (t != STR || str.empty()) return L"";
        int n = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.size(), nullptr, 0);
        std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.size(), &w[0], n);
        return w;
    }
};

struct JParser {
    const char* p;
    const char* e;
    bool fail = false;

    void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p; }

    static void Utf8(std::string& o, unsigned cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) {
            o += (char)(0xC0 | (cp >> 6));
            o += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            o += (char)(0xE0 | (cp >> 12));
            o += (char)(0x80 | ((cp >> 6) & 0x3F));
            o += (char)(0x80 | (cp & 0x3F));
        } else {
            o += (char)(0xF0 | (cp >> 18));
            o += (char)(0x80 | ((cp >> 12) & 0x3F));
            o += (char)(0x80 | ((cp >> 6) & 0x3F));
            o += (char)(0x80 | (cp & 0x3F));
        }
    }

    std::string str() {
        std::string o;
        if (p >= e || *p != '"') { fail = true; return o; }
        ++p;
        while (p < e && *p != '"') {
            if (*p != '\\') { o += *p++; continue; }
            ++p;
            if (p >= e) break;
            switch (*p) {
            case 'n': o += '\n'; ++p; break;
            case 'r': o += '\r'; ++p; break;
            case 't': o += '\t'; ++p; break;
            case 'b': o += '\b'; ++p; break;
            case 'f': o += '\f'; ++p; break;
            case '/': o += '/';  ++p; break;
            case '"': o += '"';  ++p; break;
            case '\\': o += '\\'; ++p; break;
            case 'u': {
                unsigned cp = 0;
                ++p;
                for (int i = 0; i < 4 && p < e; ++i, ++p) {
                    char c = *p;
                    cp <<= 4;
                    if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
                    else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
                    else { fail = true; return o; }
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && p + 5 < e && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo = 0;
                    const char* q = p + 2;
                    for (int i = 0; i < 4 && q < e; ++i, ++q) {
                        char c = *q;
                        lo <<= 4;
                        if (c >= '0' && c <= '9') lo |= (unsigned)(c - '0');
                        else if (c >= 'a' && c <= 'f') lo |= (unsigned)(c - 'a' + 10);
                        else if (c >= 'A' && c <= 'F') lo |= (unsigned)(c - 'A' + 10);
                    }
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p = q;
                    }
                }
                Utf8(o, cp);
                break;
            }
            default: fail = true; return o;
            }
        }
        if (p < e && *p == '"') ++p; else fail = true;
        return o;
    }

    JVal val() {
        ws();
        JVal v;
        if (p >= e) { fail = true; return v; }
        if (*p == '{') {
            v.t = JVal::OBJ; ++p; ws();
            if (p < e && *p == '}') { ++p; return v; }
            for (;;) {
                ws();
                std::string k = str();
                ws();
                if (p >= e || *p != ':') { fail = true; return v; }
                ++p;
                v.obj.emplace_back(std::move(k), val());
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; break; }
                fail = true; return v;
            }
        } else if (*p == '[') {
            v.t = JVal::ARR; ++p; ws();
            if (p < e && *p == ']') { ++p; return v; }
            for (;;) {
                v.arr.push_back(val());
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; break; }
                fail = true; return v;
            }
        } else if (*p == '"') {
            v.t = JVal::STR; v.str = str();
        } else if (!strncmp(p, "true", 4)) {
            v.t = JVal::BOOL; v.b = true; p += 4;
        } else if (!strncmp(p, "false", 5)) {
            v.t = JVal::BOOL; v.b = false; p += 5;
        } else if (!strncmp(p, "null", 4)) {
            v.t = JVal::NUL; p += 4;
        } else {
            char* end = nullptr;
            v.t = JVal::NUM;
            v.num = strtod(p, &end);
            if (!end || end == p) { fail = true; return v; }
            p = end;
        }
        return v;
    }
};

inline bool ParseJson(const std::string& s, JVal& out) {
    JParser jp{s.c_str(), s.c_str() + s.size()};
    out = jp.val();
    return !jp.fail;
}
