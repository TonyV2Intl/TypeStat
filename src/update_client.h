// update_client.h —— 自动更新的网络侧（只给 UI 用）
//
// 设计要点（对应 v0.5 方案）：
//   * 清单永远先走 jsDelivr，其次 raw.githubusercontent，最后镜像前缀；
//     不碰 api.github.com，避免被墙时把更新检查拖死。
//   * 下载先直连；5 秒内没响应 / 中途断流，就换 ghproxy 一类的前缀重试。
//   * 下载落盘后先比 size，再比 SHA-256；清单没给哈希时由 updater 的
//     解压过程兜底（zip CRC 会暴露损坏）。
//   * 代理只支持 HTTP（WinHTTP 不支持 SOCKS），格式 host:port。
#pragma once

#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "json_min.h"
#include "update_common.h"

#define TS_GH_OWNER L"TonyV2Intl"
#define TS_GH_REPO  L"TypeStat"
#define TS_RELEASE_PAGE L"https://github.com/TonyV2Intl/TypeStat/releases"
#define TS_UPDATE_MAX_BYTES (512ull * 1024 * 1024)

struct TsUpdateInfo {
    std::wstring version;
    std::wstring url;
    std::wstring changelog;
    std::wstring sha256;
    std::wstring page;
    unsigned long long size = 0;
};

struct TsHttpResult {
    int status = 0;          // 0 = 没拿到 HTTP 响应（DNS/连接/TLS/超时）
    std::wstring err;
};

// ---------- 小工具 ----------
inline std::wstring TsTrimW(std::wstring s) {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n'))
        s.erase(0, 1);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n'))
        s.pop_back();
    return s;
}

inline std::wstring TsLower(std::wstring s) {
    for (auto& c : s) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    return s;
}

// WinHttpOpen 的代理参数只认 host:port（或 http=host:port;https=...），
// 这里统一去掉 scheme 和尾部斜杠。
inline std::wstring TsNormalizeProxy(const std::wstring& p) {
    std::wstring t = TsTrimW(p);
    if (t.empty()) return t;
    if (t.rfind(L"http://", 0) == 0) t = t.substr(7);
    else if (t.rfind(L"https://", 0) == 0) t = t.substr(8);
    while (!t.empty() && (t.back() == L'/' || t.back() == L' ' || t.back() == L'\t')) t.pop_back();
    return t;
}

// 读取 IE / 系统代理（Clash、v2ray 等开启"系统代理"后写的就是这里）。
// WinHTTP 的 DEFAULT_PROXY 读的是机器级 WinHttpSettings，不是用户级 IE 设置，
// 所以必须显式取一次，否则用户明明开着代理，更新请求仍然直连被墙。
inline std::wstring TsSystemProxy() {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg;
    ZeroMemory(&cfg, sizeof(cfg));
    std::wstring out;
    if (WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
        if (cfg.lpszProxy) {
            std::wstring s = TsTrimW(cfg.lpszProxy);
            // 可能是 "host:port"，也可能是 "http=host:port;https=host:port"
            if (s.find(L'=') != std::wstring::npos) {
                std::wstring pick;
                size_t i = 0;
                while (i < s.size()) {
                    size_t j = s.find(L';', i);
                    std::wstring item = s.substr(i, j == std::wstring::npos ? std::wstring::npos : j - i);
                    size_t eq = item.find(L'=');
                    if (eq != std::wstring::npos) {
                        std::wstring key = TsLower(TsTrimW(item.substr(0, eq)));
                        std::wstring val = TsTrimW(item.substr(eq + 1));
                        if (!val.empty() && (key == L"http" || key == L"https")) { pick = val; break; }
                    }
                    if (j == std::wstring::npos) break;
                    i = j + 1;
                }
                if (!pick.empty()) out = pick;
            } else if (!s.empty() && s.find(L' ') == std::wstring::npos) {
                out = s;
            }
        }
        if (cfg.lpszProxy) GlobalFree(cfg.lpszProxy);
        if (cfg.lpszProxyBypass) GlobalFree(cfg.lpszProxyBypass);
        if (cfg.lpszAutoConfigUrl) GlobalFree(cfg.lpszAutoConfigUrl);
    }
    return TsNormalizeProxy(out);
}

inline bool TsIsHex64(const std::wstring& s) {
    if (s.size() != 64) return false;
    for (wchar_t c : s) {
        bool ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
        if (!ok) return false;
    }
    return true;
}

inline std::wstring TsHttpErrText(const wchar_t* what) {
    DWORD e = GetLastError();
    const wchar_t* hint = L"网络错误";
    switch (e) {
    case ERROR_WINHTTP_TIMEOUT:             hint = L"超时"; break;
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:   hint = L"域名解析失败"; break;
    case ERROR_WINHTTP_CANNOT_CONNECT:      hint = L"无法连接"; break;
    case ERROR_WINHTTP_CONNECTION_ERROR:    hint = L"连接被重置或中断"; break;
    case ERROR_WINHTTP_SECURE_FAILURE:      hint = L"TLS 校验失败"; break;
    case ERROR_WINHTTP_INVALID_URL:         hint = L"URL 不合法"; break;
    case ERROR_WINHTTP_OPERATION_CANCELLED: hint = L"请求已取消"; break;
    default: break;
    }
    wchar_t b[192];
    swprintf_s(b, L"%s：%s (%lu)", what, hint, e);
    return b;
}

// ---------- URL ----------
struct TsUrl {
    bool https = false;
    std::wstring host;
    std::wstring path;      // 含 query
    INTERNET_PORT port = 0;
};

inline bool TsCrackUrl(const std::wstring& url, TsUrl& out) {
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0}, path[4096] = {0}, extra[2048] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4096;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return false;
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP) return false;
    out.https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    out.host = host;
    out.path = path;
    out.path += extra;
    out.port = uc.nPort;
    return !out.host.empty();
}

inline bool TsIsLoopbackUrl(const std::wstring& url) {
    return url.rfind(L"http://127.0.0.1:", 0) == 0 ||
           url.rfind(L"http://localhost:", 0) == 0 ||
           url.rfind(L"http://[::1]:", 0) == 0;
}

// 清单地址：只允许 https；本地测试口子只接受回环 http
inline bool TsIsTrustedManifestUrl(const std::wstring& url) {
    return url.rfind(L"https://", 0) == 0 || TsIsLoopbackUrl(url);
}

// 安装包地址：必须是 GitHub Release 的下载地址（会 302 到 objects.githubusercontent.com）
inline bool TsIsTrustedDownloadUrl(const std::wstring& url) {
    if (url.rfind(L"https://github.com/", 0) == 0 &&
        url.find(L"/releases/download/") != std::wstring::npos) return true;
    return TsIsLoopbackUrl(url);
}

// ---------- HTTP ----------
inline HINTERNET TsHttpOpen(const wchar_t* ua, const std::wstring& proxy,
                            DWORD connectMs, DWORD recvMs, DWORD sendMs) {
    std::wstring px = TsNormalizeProxy(proxy);
    if (px.empty()) {
        px = TsSystemProxy();
        if (!px.empty()) {
            static bool logged = false;      // 每次运行只记一次，别刷日志
            if (!logged) { logged = true; TsUpdateLog("using system proxy: %s", TsNarrow(px).c_str()); }
        }
    }
    HINTERNET ses = WinHttpOpen(
        ua,
        px.empty() ? WINHTTP_ACCESS_TYPE_DEFAULT_PROXY : WINHTTP_ACCESS_TYPE_NAMED_PROXY,
        px.empty() ? WINHTTP_NO_PROXY_NAME : px.c_str(),
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return nullptr;

    // 默认连接重试 5 次会把"5 秒失败"拖成半分钟；更新这种场景宁快勿等。
    DWORD retries = 1;
    WinHttpSetOption(ses, WINHTTP_OPTION_CONNECT_RETRIES, &retries, sizeof(retries));
    WinHttpSetTimeouts(ses, 5000, connectMs, sendMs, recvMs);
    return ses;
}

inline bool TsHttpGet(const std::wstring& url, const std::wstring& proxy, const wchar_t* ua,
                      DWORD connectMs, DWORD recvMs, std::string& body, TsHttpResult& res) {
    body.clear();
    res = TsHttpResult();
    TsUrl u;
    if (!TsCrackUrl(url, u)) { res.err = L"URL 不合法"; return false; }

    HINTERNET ses = TsHttpOpen(ua, proxy, connectMs, recvMs, 8000);
    if (!ses) { res.err = TsHttpErrText(L"创建会话失败"); return false; }

    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
    if (!con) {
        res.err = TsHttpErrText(L"连接服务器失败");
    } else {
        DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!req) {
            res.err = TsHttpErrText(L"创建请求失败");
        } else {
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD code = 0, cb = sizeof(code);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cb, WINHTTP_NO_HEADER_INDEX);
                res.status = (int)code;
                if (code == 200) {
                    for (;;) {
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(req, &avail)) break;
                        if (!avail) { ok = true; break; }
                        if (body.size() + avail > 2u * 1024 * 1024) break;
                        std::string chunk(avail, '\0');
                        DWORD got = 0;
                        if (!WinHttpReadData(req, &chunk[0], avail, &got)) break;
                        if (!got) { ok = true; break; }
                        chunk.resize(got);
                        body += chunk;
                    }
                    if (!ok) res.err = TsHttpErrText(L"读取响应失败");
                } else if (code == 404) {
                    res.err = L"服务器返回 404（文件不存在）";
                } else {
                    wchar_t b[96];
                    swprintf_s(b, L"服务器返回 HTTP %lu", code);
                    res.err = b;
                }
            } else {
                res.err = TsHttpErrText(L"请求失败");
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

struct TsDlCb {
    void (*attempt)(void* ctx, int mirror) = nullptr;   // 0=直连 1..=镜像序号
    void (*progress)(void* ctx, unsigned long long got, unsigned long long total) = nullptr;
    void* ctx = nullptr;
};

inline bool TsHttpDownload(const std::wstring& url, const std::wstring& proxy, const wchar_t* ua,
                           DWORD connectMs, DWORD recvMs, const std::wstring& dest,
                           const TsDlCb& cb, unsigned long long& gotTotal, TsHttpResult& res) {
    gotTotal = 0;
    res = TsHttpResult();
    TsUrl u;
    if (!TsCrackUrl(url, u)) { res.err = L"URL 不合法"; return false; }

    HINTERNET ses = TsHttpOpen(ua, proxy, connectMs, recvMs, 10000);
    if (!ses) { res.err = TsHttpErrText(L"创建会话失败"); return false; }

    bool ok = false;
    HANDLE f = INVALID_HANDLE_VALUE;
    HINTERNET con = WinHttpConnect(ses, u.host.c_str(), u.port, 0);
    if (!con) {
        res.err = TsHttpErrText(L"连接服务器失败");
    } else {
        DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(con, L"GET", u.path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!req) {
            res.err = TsHttpErrText(L"创建请求失败");
        } else {
            if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(req, nullptr)) {
                res.err = TsHttpErrText(L"下载请求失败");
            } else {
                DWORD code = 0, cbSize = sizeof(code);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cbSize, WINHTTP_NO_HEADER_INDEX);
                res.status = (int)code;
                if (code != 200) {
                    wchar_t b[96];
                    swprintf_s(b, L"下载地址返回 HTTP %lu", code);
                    res.err = b;
                } else {
                    unsigned long long total = 0;
                    wchar_t len[64] = {0};
                    DWORD lcb = sizeof(len);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                                            WINHTTP_HEADER_NAME_BY_INDEX, len, &lcb,
                                            WINHTTP_NO_HEADER_INDEX)) {
                        total = _wcstoui64(len, nullptr, 10);
                    }
                    if (total > TS_UPDATE_MAX_BYTES) {
                        res.err = L"安装包体积异常";
                    } else {
                        f = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (f == INVALID_HANDLE_VALUE) {
                            res.err = L"无法写入临时文件";
                        } else {
                            ok = true;
                            for (;;) {
                                DWORD avail = 0;
                                if (!WinHttpQueryDataAvailable(req, &avail)) {
                                    res.err = TsHttpErrText(L"下载中断");
                                    ok = false;
                                    break;
                                }
                                if (!avail) break;
                                std::vector<char> buf(avail);
                                DWORD got = 0;
                                if (!WinHttpReadData(req, buf.data(), avail, &got) || !got) {
                                    res.err = TsHttpErrText(L"读取下载数据失败");
                                    ok = false;
                                    break;
                                }
                                DWORD wrote = 0;
                                if (!WriteFile(f, buf.data(), got, &wrote, nullptr) || wrote != got) {
                                    res.err = L"写入安装包失败";
                                    ok = false;
                                    break;
                                }
                                gotTotal += got;
                                if (gotTotal > TS_UPDATE_MAX_BYTES) {
                                    res.err = L"安装包体积异常";
                                    ok = false;
                                    break;
                                }
                                if (cb.progress) cb.progress(cb.ctx, gotTotal, total);
                            }
                            if (ok && total && gotTotal < total) {
                                res.err = L"下载不完整（连接提前结束）";
                                ok = false;
                            }
                            FlushFileBuffers(f);
                            CloseHandle(f);
                            f = INVALID_HANDLE_VALUE;
                        }
                    }
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    if (!ok) {
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        DeleteFileW(dest.c_str());
    }
    return ok;
}

// ---------- 清单 ----------
inline std::wstring TsManifestOverride() {
    wchar_t buf[1024] = {0};
    DWORD n = GetEnvironmentVariableW(L"TYPESTAT_UPDATE_URL", buf, 1024);
    if (!n || n >= 1024) return L"";
    std::wstring u = TsTrimW(buf);
    return TsIsTrustedManifestUrl(u) ? u : L"";
}

struct TsChannel {
    std::wstring name;
    std::wstring url;
    DWORD conn = 4000;
    DWORD recv = 6000;
};

// 清单通道：优先国内可用的 GitHub 代理，jsDelivr 放后面（国内经常被 RST）。
// 每个通道都只读几百字节，超时压短一点，整体不要拖太久。
// ---------- 镜像源 ----------
// id 会写进配置文件（[general] mirror），改名等于破坏兼容，只增不改。
// 数组顺序 = 「自动」的尝试顺序。gh-proxy 排第一：2026 年实测只有它稳定可用，
// 放在后面会让每次检查都白等前几个超时（用户实测 ghfast 必然超时）。
struct TsMirrorDef {
    const wchar_t* id;
    const wchar_t* name;       // 设置页显示名
    const wchar_t* host;       // 设置页副标题
    const wchar_t* dlPrefix;   // 下载前缀；nullptr = 不能下载（如 jsDelivr）
    bool direct;               // true = GitHub 直连，不加前缀
};

inline int TsMirrorCount() { return 7; }

inline const TsMirrorDef& TsMirrorAt(int i) {
    static const TsMirrorDef k[] = {
        {L"ghproxy",     L"gh-proxy",    L"gh-proxy.com",             L"https://gh-proxy.com/",      false},
        {L"ghfast",      L"ghfast",      L"ghfast.top",               L"https://ghfast.top/",        false},
        {L"ghproxy.net", L"ghproxy.net", L"ghproxy.net",              L"https://ghproxy.net/",       false},
        {L"gh.llkk",     L"gh.llkk",     L"gh.llkk.cc",               L"https://gh.llkk.cc/",        false},
        {L"gitmirror",   L"gitmirror",   L"raw.gitmirror.com",        L"https://hub.gitmirror.com/", false},
        {L"jsdelivr",    L"jsDelivr",    L"cdn.jsdelivr.net",         nullptr,                       false},
        {L"github",      L"GitHub 直连", L"raw.githubusercontent.com", nullptr,                      true},
    };
    if (i < 0 || i >= TsMirrorCount()) i = 0;
    return k[i];
}

// 配置里的值是否合法（空 = 未设置，按默认源处理）
inline bool TsMirrorValid(const wchar_t* id) {
    if (!id || !*id) return true;
    for (int i = 0; i < TsMirrorCount(); ++i)
        if (!_wcsicmp(id, TsMirrorAt(i).id)) return true;
    return false;
}

// 清单 URL。jsDelivr 对 @main 有长缓存，带时间戳强制回源；其余走前缀拼接。
inline std::wstring TsMirrorManifestUrl(const TsMirrorDef& m, const std::wstring& raw,
                                        const std::wstring& bust) {
    if (m.direct) return raw;
    if (!_wcsicmp(m.id, L"gitmirror"))
        return L"https://raw.gitmirror.com/" TS_GH_OWNER L"/" TS_GH_REPO L"/main/latest.json";
    if (!_wcsicmp(m.id, L"jsdelivr"))
        return L"https://cdn.jsdelivr.net/gh/" TS_GH_OWNER L"/" TS_GH_REPO L"@main/latest.json" + bust;
    return std::wstring(m.dlPrefix) + raw;
}

// 清单通道：优先国内可用的 GitHub 代理，jsDelivr 放后面（国内经常被 RST）。
// prefer 指定的源排第一，其余按默认顺序跟上——某个镜像临时挂掉时不至于无法更新。
inline void TsBuildChannels(std::vector<TsChannel>& out, const wchar_t* prefer = nullptr) {
    out.clear();
    std::wstring ov = TsManifestOverride();
    if (!ov.empty()) {
        out.push_back({L"自定义", ov, 5000, 6000});
        return;
    }
    std::wstring raw = L"https://raw.githubusercontent.com/" TS_GH_OWNER L"/" TS_GH_REPO L"/main/latest.json";
    wchar_t bust[40];
    swprintf_s(bust, L"?t=%llu", (unsigned long long)GetTickCount64());

    int first = -1;
    if (prefer && *prefer)
        for (int i = 0; i < TsMirrorCount(); ++i)
            if (!_wcsicmp(prefer, TsMirrorAt(i).id)) { first = i; break; }

    for (int step = 0; step <= TsMirrorCount(); ++step) {
        int i = (step == 0) ? first : (step - 1);
        if (i < 0) continue;
        if (step > 0 && i == first) continue;      // 首选已经发过
        if (i >= TsMirrorCount()) continue;
        const TsMirrorDef& m = TsMirrorAt(i);
        out.push_back({m.name, TsMirrorManifestUrl(m, raw, bust), 4000, 6000});
    }
}

inline bool TsParseManifest(const std::string& body, TsUpdateInfo& info, std::wstring& err) {
    JVal v;
    if (!ParseJson(body, v) || v.t != JVal::OBJ) { err = L"更新清单不是有效 JSON"; return false; }

    const JVal* ver = v.get("version");
    if (!ver || ver->t != JVal::STR) { err = L"更新清单缺少 version"; return false; }
    info.version = TsTrimW(ver->asW());
    int tmp[3];
    if (!TsParseVersion(info.version.c_str(), tmp)) { err = L"version 格式不正确"; return false; }

    const JVal* url = v.get("download_url");
    if (!url || url->t != JVal::STR) { err = L"更新清单缺少 download_url"; return false; }
    info.url = TsTrimW(url->asW());
    if (!TsIsTrustedDownloadUrl(info.url)) { err = L"download_url 不在允许的 GitHub Release 范围内"; return false; }

    info.changelog.clear();
    const JVal* log = v.get("changelog");
    if (log && log->t == JVal::STR) {
        std::wstring s = log->asW();
        std::wstring clean;
        clean.reserve(s.size());
        for (wchar_t c : s) clean += (c == L'\r') ? L' ' : c;
        if (clean.size() > 4000) clean.resize(4000);
        info.changelog = clean;
    }

    info.sha256.clear();
    const JVal* sha = v.get("sha256");
    if (sha && sha->t == JVal::STR) {
        std::wstring s = TsLower(TsTrimW(sha->asW()));
        if (!s.empty() && !TsIsHex64(s)) { err = L"sha256 格式不正确"; return false; }
        info.sha256 = s;
    }

    info.size = 0;
    const JVal* sz = v.get("size");
    if (sz && sz->t == JVal::NUM && sz->num > 0) info.size = (unsigned long long)sz->num;

    info.page = TS_RELEASE_PAGE;
    const JVal* page = v.get("page_url");
    if (page && page->t == JVal::STR) {
        std::wstring p = TsTrimW(page->asW());
        if (p.rfind(L"https://github.com/", 0) == 0 || TsIsLoopbackUrl(p)) info.page = p;
    }
    return true;
}

// 依次尝试各通道。netFail=true 表示所有通道连 HTTP 响应都没拿到（≈ 被墙/断网），
// 此时 UI 才弹"无法连接更新服务器"并提供手动下载入口。
inline bool TsFetchLatest(const std::wstring& proxy, const wchar_t* ua,
                          TsUpdateInfo& info, std::wstring& err, bool& netFail,
                          std::wstring& channelUsed, std::wstring& stage,
                          const wchar_t* curVer = L"", const wchar_t* prefer = nullptr) {
    std::vector<TsChannel> ch;
    TsBuildChannels(ch, prefer);

    std::wstring lastErr;
    bool anyHttp = false;
    TsUpdateInfo best;
    std::wstring bestCh;
    bool haveBest = false;

    for (const auto& c : ch) {
        stage = L"正在连接 " + c.name + L"…";
        std::string body;
        TsHttpResult r;
        if (TsHttpGet(c.url, proxy, ua, c.conn, c.recv, body, r)) {
            TsUpdateInfo cur;
            std::wstring perr;
            if (TsParseManifest(body, cur, perr)) {
                anyHttp = true;
                // 记录版本最高的清单：某个镜像可能返回缓存里的旧版本，
                // 不能因为“第一个成功”就停下，否则检查更新会一直显示已是最新。
                if (!haveBest || TsCompareVersion(cur.version.c_str(), best.version.c_str()) > 0) {
                    best = cur;
                    bestCh = c.name;
                    haveBest = true;
                }
                // 已经不比当前版本旧，直接用；否则继续找更新的一条
                if (!curVer || !*curVer || TsCompareVersion(cur.version.c_str(), curVer) >= 0) {
                    info = cur;
                    channelUsed = c.name;
                    netFail = false;
                    return true;
                }
                continue;
            }
            anyHttp = true;
            lastErr = c.name + L"：" + perr;
            continue;
        }
        if (r.status != 0) anyHttp = true;
        lastErr = c.name + L"：" + (r.err.empty() ? L"未知错误" : r.err);
        TsUpdateLog("manifest via %s failed: %s", TsNarrow(c.name).c_str(),
                    TsNarrow(r.err).c_str());
    }
    if (haveBest) {          // 所有通道都只给得出旧版本时，至少返回最高的一条
        info = best;
        channelUsed = bestCh;
        netFail = false;
        return true;
    }
    netFail = !anyHttp;
    // 只展示最后一个通道会让人误以为"只有它坏了"，改成汇总
    err = L"更新通道均不可用";
    if (!lastErr.empty()) err += L"（" + lastErr + L"）";
    return false;
}

// ---------- 下载 ----------
struct TsDownloadOut {
    std::wstring zipPath;
    int mirror = 0;              // 0=直连，1..=镜像序号
    std::wstring err;
    bool netFail = false;
};

inline std::wstring TsSafeVersion(const std::wstring& v) {
    std::wstring s;
    for (wchar_t c : v) {
        if ((c >= L'0' && c <= L'9') || c == L'.' || c == L'-') s += c;
        if (s.size() >= 32) break;
    }
    return s.empty() ? L"new" : s;
}

inline bool TsValidatePackageFile(const TsUpdateInfo& info, const std::wstring& part,
                                  unsigned long long got, std::wstring& err) {
    if (info.size && got != info.size) {
        wchar_t b[160];
        swprintf_s(b, L"安装包大小不符（期望 %llu 字节，实际 %llu 字节）", info.size, got);
        err = b;
        return false;
    }
    if (!info.sha256.empty()) {
        std::string hex, herr;
        if (!TsSha256File(part.c_str(), hex, herr)) {
            err = L"无法校验安装包：" + TsWiden(herr);
            return false;
        }
        if (_stricmp(hex.c_str(), TsNarrow(info.sha256).c_str()) != 0) {
            err = L"安装包校验失败（SHA-256 不一致），可能下载被中断或被篡改";
            TsUpdateLog("sha256 mismatch: got %s want %s", hex.c_str(),
                        TsNarrow(info.sha256).c_str());
            return false;
        }
    }
    return true;
}

// 直连一次 + 镜像三次。每次下载完立刻做 size/SHA 校验；校验不过等同于这次
// 失败，继续换下一个镜像——被劫持返回一页 HTML 的情况也能自动绕过。
inline bool TsDownloadPackage(const TsUpdateInfo& info, const std::wstring& proxy,
                              const wchar_t* ua, const std::wstring& dir,
                              const wchar_t* prefer, const TsDlCb& cb, TsDownloadOut& out) {
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring base = dir + L"\\TypeStat-" + TsSafeVersion(info.version) + L"-win64.zip";
    std::wstring part = base + L".part";
    DeleteFileW(part.c_str());
    DeleteFileW(base.c_str());

    // 尝试顺序：优选源 → 其余镜像 → GitHub 直连兜底。
    // 用户实测直连基本不通，所以不再让直连排在第一位白等 5 秒。
    std::vector<std::wstring> urls;
    {
        int first = -1;
        if (prefer && *prefer)
            for (int i = 0; i < TsMirrorCount(); ++i)
                if (!_wcsicmp(prefer, TsMirrorAt(i).id)) { first = i; break; }
        // 镜像会对 release 资产的 URL 做缓存：刚发布的包可能先返回上一版
        // （sha 校验会失败，然后白白丢掉这个镜像）。带一个时间戳参数强制回源，
        // GitHub 侧会忽略 query，实测 gh-proxy 也会原样透传。
        wchar_t bust[40];
        swprintf_s(bust, L"?t=%llu", (unsigned long long)GetTickCount64());
        auto add = [&](int i) {
            const TsMirrorDef& m = TsMirrorAt(i);
            if (m.direct) { urls.push_back(info.url); return; }
            if (!m.dlPrefix) return;              // jsDelivr 不代理 release 资产
            urls.push_back(std::wstring(m.dlPrefix) + info.url + bust);
        };
        if (first >= 0) add(first);
        for (int i = 0; i < TsMirrorCount(); ++i)
            if (i != first) add(i);
    }

    bool anyHttp = false;
    std::wstring lastErr = L"下载失败";
    std::wstring validationErr;   // 校验类错误更能说明问题，优先展示
    bool ok = false;

    for (size_t attempt = 0; attempt < urls.size() && !ok; ++attempt) {
        std::wstring url = urls[attempt];
        const bool direct = (url == info.url);
        DWORD conn = direct ? 8000 : 10000, recv = direct ? 12000 : 20000;
        if (cb.attempt) cb.attempt(cb.ctx, (int)attempt);

        unsigned long long got = 0;
        TsHttpResult r;
        bool dl = TsHttpDownload(url, proxy, ua, conn, recv, part, cb, got, r);
        if (r.status != 0) anyHttp = true;
        if (!dl) {
            lastErr = r.err.empty() ? L"下载失败" : r.err;
            TsUpdateLog("%s download failed: %s",
                        direct ? "direct" : "mirror", TsNarrow(lastErr).c_str());
            DeleteFileW(part.c_str());
            continue;
        }

        std::wstring verr;
        if (!TsValidatePackageFile(info, part, got, verr)) {
            lastErr = verr;
            validationErr = verr;
            TsUpdateLog("%s package rejected: %s",
                        direct ? "direct" : "mirror", TsNarrow(verr).c_str());
            DeleteFileW(part.c_str());
            continue;
        }

        ok = true;
        out.mirror = (int)attempt;
    }

    if (!ok) {
        out.netFail = !anyHttp;
        out.err = validationErr.empty() ? lastErr : validationErr;
        return false;
    }

    if (!MoveFileExW(part.c_str(), base.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(part.c_str());
        out.err = L"无法保存安装包";
        return false;
    }
    out.zipPath = base;
    return true;
}
