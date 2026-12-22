// TypeStatCore.cpp —— 核心 DLL（产品代码 v0.1）
//
// 职责：被加载器用 WH_GETMESSAGE 线程钩子送进白名单进程后，在目标 UI 线程上
//       建立 TSF 会话，通过 ITfTextEditSink 观察编辑结束事件，按
//       GUID_PROP_COMPOSING 状态机把每次编辑归类成 上屏 / 直通 / 粘贴 / 取消，
//       只累加"字符数"，不保存任何字符内容。
//
// 与 PoC 的差别：
//   1. 多线程安全：每个 UI 线程一份 TSF 会话（TLS 槽位），不是全局单例。
//   2. 状态按 context 保存（最多 8 个），焦点来回切换不会串状态。
//   3. ranges=0 的空事件直接返回，绝不改动状态（Chrome 每键一个空事件）。
//   4. 密码框：GUID_COMPARTMENT_KEYBOARD_DISABLED / EMPTYCONTEXT 命中即不计数。
//   5. 停止信号：命名事件 Local\TypeStat.Stop，命中后在本次回调内注销 sink。
//   6. 事件落盘为 40 字节定长记录，加载器聚合。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <msctf.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "common.h"

#define TS_CORE_VER "0.6.0"

// ---------- mingw 缺失的 GUID 实体（值取自 Windows SDK msctf.idl） ----------
static const GUID kPropComposing   = {0xE12AC060,0xAF15,0x11D2,{0xAF,0xC5,0x00,0x10,0x5A,0x27,0x99,0xB5}};
static const GUID kCompKbdDisabled = {0x71A5B253,0x1951,0x466B,{0x9F,0xBC,0x9C,0x88,0x08,0xFA,0x84,0xF2}};
static const GUID kCompEmptyCtx    = {0xD7487DBF,0x804E,0x41C5,{0x89,0x4D,0xAD,0x96,0xFD,0x4E,0xEA,0x13}};

static HMODULE          g_hmod      = nullptr;
static DWORD            g_tls       = TLS_OUT_OF_INDEXES;
static CRITICAL_SECTION g_lock;
static bool             g_lockInit  = false;
static HANDLE           g_evtFile   = INVALID_HANDLE_VALUE;
static HANDLE           g_mtxLog    = nullptr;
static HANDLE           g_evtStop   = nullptr;
static char             g_app[64]   = {0};   // 完整 exe 名；事件记录仍按 12 字节截断
static bool             g_debug     = false;

static volatile LONG    g_sumCommit = 0, g_sumPassthru = 0, g_sumBulk = 0;
static volatile LONG    g_sumCancel = 0, g_sumPwd = 0, g_sumNoop = 0;

struct CtxState {
    ITfContext* ctx     = nullptr;   // 持有引用，避免地址复用导致的误判
    bool        wasComp  = false;
    uint64_t    lastTick = 0;
};

// 一个线程最多同时挂 4 个 context 的编辑 sink。
// Chrome / Windows Terminal 会不断推入新 context（新标签页、新面板），
// 只保留一个"当前 context"的话，切过去之后就再也收不到事件了。
struct CtxSink {
    ITfContext* ctx    = nullptr;
    DWORD       cookie = TF_INVALID_COOKIE;
    uint64_t    last   = 0;
};

struct ThreadState {
    DWORD          tid      = 0;
    volatile LONG  state    = 0;      // 0=新建 1=初始化中 2=就绪 3=失败
    DWORD          initQueued = 0;    // 排队初始化的时刻（GetTickCount）
    UINT_PTR       timerId    = 0;    // 线程定时器 id，0 表示未挂
    ITfThreadMgr*  tm       = nullptr;
    ITfDocumentMgr* dm      = nullptr;
    CtxSink        sinks[4];
    ITfContext*    pending     = nullptr;   // 待挂载的 context（已 AddRef）
    UINT_PTR       attachTimer = 0;
    int            attachTry   = 0;
    DWORD          cookieFocus = TF_INVALID_COOKIE;
    CtxState       ctxs[8];
    bool           stopDone = false;
    bool           focusLost = false;   // 组合期间焦点离开，等待 IME 就地落字
    bool           tsfCounted = false;  // TSF 是否真的读到过字符
    DWORD          lastTsfChar = 0;     // 最后一次 TSF 报出字符的时刻（看门狗用）
    uint32_t       pendingChars = 0;    // 消息通道待确认的字符数（200ms 后与 TSF 对账）
    uint32_t       tsfChars = 0;        // TSF 累计计到的字符数（用于差额对账）
    uint32_t       pendingTsfChars = 0; // 入队时的 tsfChars 快照
    UINT_PTR       flushTimer = 0;
    WPARAM         lastImeCh   = 0;     // 最近一条 WM_IME_CHAR（用于吞掉随后的同值 WM_CHAR）
    DWORD          lastImeTick = 0;
    DWORD          lastAttachTry = 0;    // 上一次「按键时就地挂载」的时刻（限频用）
    bool           activated   = false;  // 本线程的 TSF 会话是否已由我们激活
};

static ThreadState g_slots[8];

// ---------- 调试日志（仅 TYPESTAT_DEBUG=1 时写；纯 ASCII，不含用户内容） ----------
static void Dbg(const char* fmt, ...) {
    if (!g_debug) return;
    wchar_t dir[MAX_PATH] = {0}, path[MAX_PATH] = {0};
    if (!TsDataDir(dir, MAX_PATH)) return;
    swprintf_s(path, MAX_PATH, L"%s\\core.log", dir);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[512];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = sprintf_s(buf, "%02d:%02d:%02d.%03d [%lu] ", st.wHour, st.wMinute, st.wSecond,
                      st.wMilliseconds, (unsigned long)GetCurrentThreadId());
    va_list ap; va_start(ap, fmt);
    n += vsnprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0 && n < (int)sizeof(buf) - 1) { buf[n++] = '\n'; }
    DWORD w = 0; WriteFile(h, buf, (DWORD)n, &w, nullptr);
    CloseHandle(h);
}

// ---------- 诊断日志 ----------
// 只写「每类事件第一次」和最终汇总：不含任何用户输入内容，体积可忽略。
// 0.5.7 之前统计静默失效时，只能看到 init ok，无法区分"没挂上 context"
// 和"挂上了但收不到编辑"，这里把两者分开记，下一次排障不用猜。
static volatile LONG g_diagOk = 0, g_diagFail = 0, g_diagAttachOk = 0,
                    g_diagAttachFail = 0, g_diagAttachMiss = 0, g_diagEdit = 0,
                    g_diagFlush = 0,
                    g_diagCount = 0, g_diagSuppress = 0, g_diagFocusNull = 0;

// 当前线程的焦点窗口类名（纯诊断）。记事本这类应用要区分是经典窗口
// （Notepad / Edit）还是 WinUI 3（WinUIDesktopWin32WindowClass），
// 两者的输入通道完全不同，光看进程名分不出来。
static const char* FocusCls() {
    static thread_local char s[64];
    wchar_t w[64] = {0};
    HWND f = GetFocus();
    if (!f) f = GetForegroundWindow();
    if (!f || !GetClassNameW(f, w, 64)) { strcpy_s(s, "-"); return s; }
    if (!WideCharToMultiByte(CP_ACP, 0, w, -1, s, 64, nullptr, nullptr)) strcpy_s(s, "-");
    return s;
}

static void DiagWrite(const char* text, int n) {
    if (n <= 0) return;
    wchar_t dir[MAX_PATH] = {0}, path[MAX_PATH] = {0};
    if (!TsDataDir(dir, MAX_PATH)) return;
    swprintf_s(path, MAX_PATH, L"%s\\core.log", dir);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(h, text, (DWORD)n, &w, nullptr);
    CloseHandle(h);
}

static void DiagOnce(volatile LONG* flag, const char* fmt, ...) {
    if (InterlockedExchange(flag, 1)) return;
    SYSTEMTIME st; GetLocalTime(&st);
    char buf[512];
    int n = sprintf_s(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d [%lu] ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                      (unsigned long)GetCurrentThreadId());
    va_list ap; va_start(ap, fmt);
    n += vsnprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0 && n < (int)sizeof(buf) - 2) { buf[n++] = '\r'; buf[n++] = '\n'; DiagWrite(buf, n); }
}

static void DiagInit(const char* result, long hr, int dm) {
    volatile LONG* flag = (hr == 0) ? &g_diagOk : &g_diagFail;
    if (InterlockedExchange(flag, 1)) return;
    SYSTEMTIME st; GetLocalTime(&st);
    char buf[320];
    int n = sprintf_s(buf, sizeof(buf),
                      "%04d-%02d-%02d %02d:%02d:%02d [%lu] init %s app=%s cls=%s hr=0x%08lX dm=%d\r\n",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                      (unsigned long)GetCurrentThreadId(), result, g_app, FocusCls(),
                      (unsigned long)hr, dm);
    DiagWrite(buf, n);
}

// ---------- 事件落盘 ----------
static void OpenEventFile() {
    if (g_evtFile != INVALID_HANDLE_VALUE) return;
    wchar_t dir[MAX_PATH] = {0}, path[MAX_PATH] = {0};
    if (!TsDataDir(dir, MAX_PATH)) return;
    swprintf_s(path, MAX_PATH, L"%s\\%s", dir, TS_EVENT_NAME);
    g_evtFile = CreateFileW(path, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_evtFile == INVALID_HANDLE_VALUE) Dbg("open event file failed err=%lu", GetLastError());
}

static void InitAppName() {
    wchar_t path[MAX_PATH] = {0};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    char tmp[64] = {0};
    WideCharToMultiByte(CP_ACP, 0, base, -1, tmp, sizeof(tmp) - 1, nullptr, nullptr);
    for (char* p = tmp; *p; ++p) *p = (char)tolower((unsigned char)*p);
    strncpy_s(g_app, sizeof(g_app), tmp, sizeof(g_app) - 1);
}

// ---------- 运行时开关（暂停 / 白名单） ----------
// 共享内存由加载器创建；读不到就当作"不暂停"，避免手工注入时整条链路失效。
static TsShared* g_shared = nullptr;
static LONG      g_sharedMiss = 0;

static bool TsSuppressed() {
    if (!g_shared) {
        if (g_sharedMiss > 0 && (g_sharedMiss++ % 64) != 0) return false;   // 每秒最多试一次
        g_sharedMiss = 1;
        HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, TS_SHARED_NAME);
        if (h) {
            g_shared = (TsShared*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(TsShared));
            CloseHandle(h);
            if (g_shared && g_shared->magic != TS_SHARED_MAGIC) g_shared = nullptr;
        }
        if (!g_shared) return false;
    }
    if (g_shared->paused) {
        DiagOnce(&g_diagSuppress, "suppress app=%s reason=paused", g_app);
        return true;
    }

    LONG n = g_shared->wlCount;
    if (n <= 0 || !g_app[0]) return false;
    if (n > TS_WL_MAX) n = TS_WL_MAX;
    for (LONG i = 0; i < n; ++i) {
        if (_stricmp(g_shared->wl[i], g_app) == 0) return false;
    }
    DiagOnce(&g_diagSuppress, "suppress app=%s reason=not-in-whitelist n=%ld", g_app, (long)n);
    return true;   // 名单非空且自己不在其中
}

static void Emit(uint16_t kind, uint16_t flags, uint32_t chars) {
    if (TsSuppressed()) return;   // 暂停中，或本进程已被移出白名单

    if (chars > 0 && (kind == TK_COMMIT || kind == TK_PASSTHRU || kind == TK_BULK))
        DiagOnce(&g_diagCount, "count#1 app=%s kind=%u chars=%u", g_app, kind, chars);

    switch (kind) {
    case TK_COMMIT:   InterlockedIncrement(&g_sumCommit);   break;
    case TK_PASSTHRU: InterlockedIncrement(&g_sumPassthru); break;
    case TK_BULK:     InterlockedIncrement(&g_sumBulk);     break;
    case TK_CANCEL:   InterlockedIncrement(&g_sumCancel);   break;
    case TK_PWD_SKIP: InterlockedIncrement(&g_sumPwd);      break;
    case TK_NOOP:     InterlockedIncrement(&g_sumNoop);     break;
    default: break;
    }

    if (g_evtFile == INVALID_HANDLE_VALUE) OpenEventFile();
    if (g_evtFile == INVALID_HANDLE_VALUE) return;

    TsEvent e;
    memset(&e, 0, sizeof(e));
    e.magic = TS_MAGIC;
    e.pid   = GetCurrentProcessId();
    e.tid   = GetCurrentThreadId();
    e.kind  = kind;
    e.flags = flags;
    e.chars = chars;
    GetSystemTimeAsFileTime((FILETIME*)&e.ts);
    memcpy(e.app, g_app, sizeof(e.app));

    if (g_mtxLog && WaitForSingleObject(g_mtxLog, 200) == WAIT_OBJECT_0) {
        DWORD w = 0;
        WriteFile(g_evtFile, &e, sizeof(e), &w, nullptr);
        ReleaseMutex(g_mtxLog);
    }
    Dbg("kind=%u flags=0x%X chars=%u", kind, flags, chars);
}

// ---------- 文本长度 ----------
// 说明：TSF 没有"只问长度"的接口。GetText(pchText=nullptr,cchMax=0) 在 Win11
// 实现上恒返回 0（实测），因此只能把字符临时读进栈缓冲、取长度、立刻清零。
// 这些字符不参与任何判断、不落盘、不出进程，函数返回前内存已抹除。
static ULONG RangeLen(TfEditCookie ec, ITfRange* r) {
    if (!r) return 0;
    WCHAR buf[768];
    ULONG n = 0;
    if (SUCCEEDED(r->GetText(ec, 0, buf, 767, &n))) {
        SecureZeroMemory(buf, sizeof(buf));
        return n;
    }
    // 超长（大段粘贴）：放大到 64K 字符再读一次
    const ULONG kBig = 65535;
    WCHAR* p = (WCHAR*)HeapAlloc(GetProcessHeap(), 0, kBig * sizeof(WCHAR));
    if (!p) return 0;
    ULONG m = 0;
    HRESULT hr = r->GetText(ec, 0, p, kBig, &m);
    SecureZeroMemory(p, kBig * sizeof(WCHAR));
    HeapFree(GetProcessHeap(), 0, p);
    return SUCCEEDED(hr) ? m : 0;
}

// GUID_PROP_COMPOSING 单值：1 组合中 / 0 非组合 / -1 读不到
static int GetComposing(ITfReadOnlyProperty* p, TfEditCookie ec, ITfRange* r) {
    if (!p) return -1;
    VARIANT v; VariantInit(&v);
    int res = -1;
    if (SUCCEEDED(p->GetValue(ec, r, &v))) {
        if (v.vt == VT_I4)       res = (v.lVal  != 0) ? 1 : 0;
        else if (v.vt == VT_UI4) res = (v.ulVal != 0) ? 1 : 0;
    }
    VariantClear(&v);
    return res;
}

// 密码框 / 空上下文：TSF 标准做法，一次 QueryInterface + 两次 GetValue
static BOOL IsKeyboardDisabled(ITfContext* ctx) {
    BOOL disabled = FALSE;
    ITfCompartmentMgr* cm = nullptr;
    if (FAILED(ctx->QueryInterface(IID_ITfCompartmentMgr, (void**)&cm)) || !cm) return FALSE;

    ITfCompartment* c = nullptr;
    if (SUCCEEDED(cm->GetCompartment(kCompKbdDisabled, &c)) && c) {
        VARIANT v; VariantInit(&v);
        if (SUCCEEDED(c->GetValue(&v)) && v.vt == VT_I4) disabled = (v.lVal != 0);
        VariantClear(&v);
        c->Release(); c = nullptr;
    }
    if (SUCCEEDED(cm->GetCompartment(kCompEmptyCtx, &c)) && c) {
        VARIANT v; VariantInit(&v);
        if (SUCCEEDED(c->GetValue(&v)) && v.vt == VT_I4 && v.lVal != 0) disabled = TRUE;
        VariantClear(&v);
        c->Release();
    }
    cm->Release();
    return disabled;
}

// ---------- 每线程 TSF 会话 ----------
static uint64_t g_tick = 0;

// 每个线程记住最近用过的 8 个 context（LRU），焦点来回切不会串状态
static CtxState* CtxFind(ThreadState* ts, ITfContext* ctx) {
    CtxState* victim = nullptr;
    for (auto& cs : ts->ctxs) {
        if (cs.ctx == ctx) { cs.lastTick = ++g_tick; return &cs; }
        if (!cs.ctx) { if (!victim) victim = &cs; }
    }
    if (!victim) {
        for (auto& cs : ts->ctxs)
            if (!victim || cs.lastTick < victim->lastTick) victim = &cs;
        if (victim->ctx) { victim->ctx->Release(); victim->ctx = nullptr; }
    }
    victim->ctx = ctx;
    victim->wasComp = false;
    victim->lastTick = ++g_tick;
    if (ctx) ctx->AddRef();
    return victim;
}

class CEditSink;

struct SinkHolder {
    CEditSink*  edit  = nullptr;
    class CFocusSink* focus = nullptr;
};

static SinkHolder g_sinks[8];   // 与 g_slots 同下标

static void ScheduleAttach(ThreadState* ts, ITfContext* ctx);
static void CALLBACK AttachTimer(HWND, UINT, UINT_PTR, DWORD);

class CEditSink final : public ITfTextEditSink {
    LONG         _ref = 1;
    ThreadState* _ts;
public:
    explicit CEditSink(ThreadState* ts) : _ts(ts) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfTextEditSink)) {
            *ppv = static_cast<ITfTextEditSink*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override  { return (ULONG)InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&_ref);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    STDMETHODIMP OnEndEdit(ITfContext* pic, TfEditCookie ec, ITfEditRecord* rec) override {
        if (!rec || !pic) return S_OK;

        // 停止信号：在本次回调内注销 sink（同一线程，安全）
        if (g_evtStop && WaitForSingleObject(g_evtStop, 0) == WAIT_OBJECT_0) {
            if (!_ts->stopDone) {
                _ts->stopDone = true;
                for (auto& cs : _ts->sinks) {
                    if (!cs.ctx) continue;
                    ITfSource* src = nullptr;
                    if (SUCCEEDED(cs.ctx->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
                        if (cs.cookie != TF_INVALID_COOKIE) src->UnadviseSink(cs.cookie);
                        src->Release();
                    }
                    cs.cookie = TF_INVALID_COOKIE;
                }
                _ts->pendingChars = 0;
                if (_ts->flushTimer) { KillTimer(nullptr, _ts->flushTimer); _ts->flushTimer = 0; }
                Emit(TK_STOP, TF_STOPPED, 0);
                Dbg("stop: sink unadvised");
            }
            return S_OK;
        }

        BOOL kbd = IsKeyboardDisabled(pic);

        ITfProperty* pComp = nullptr;
        pic->GetProperty(kPropComposing, &pComp);

        IEnumTfRanges* en = nullptr;
        HRESULT hr = rec->GetTextAndPropertyUpdates(TF_GTP_INCL_TEXT, nullptr, 0, &en);

        ULONG ranges = 0, chars = 0;
        int   comp   = -1;
        bool  first  = true;
        if (SUCCEEDED(hr) && en) {
            ITfRange* r = nullptr;
            while (en->Next(1, &r, nullptr) == S_OK) {
                ranges++;
                chars += RangeLen(ec, r);
                if (first) { comp = GetComposing(pComp, ec, r); first = false; }
                r->Release();
                r = nullptr;
            }
            en->Release();
        }
        if (pComp) pComp->Release();

        // 第一次收到编辑回调：这行出现就说明 sink 真的挂对了 context，
        // 后面如果仍然没有 count#1，问题就落在字符判定而不是挂载上。
        DiagOnce(&g_diagEdit, "edit#1 app=%s ranges=%lu chars=%lu comp=%d kbd=%d",
                 g_app, ranges, chars, comp, kbd ? 1 : 0);

        // 让消息通道让位。只有「真的读到字符」才算，空事件不算：
        // Chrome 每按一键都会来一条 ranges=0 的空事件，若用它判让位，
        // 消息通道会被永久压住，传统应用就一条也统计不到。
        //
        // 只升不降：不能用「最近 N 毫秒」的时间窗判断。WM_CHAR 在字符插入
        // 之前就被钩子看到，而 OnEndEdit 在插入之后才触发，时间窗永远慢一拍，
        // Word 这类应用会把每个字符都计两次。只要 TSF 证明过自己能读字符，
        // 就整条会话都交给它。
        if (chars > 0) {
            _ts->tsfCounted = true;
            _ts->lastTsfChar = GetTickCount();
            _ts->tsfChars += chars;          // 差额对账用：TSF 到底吃下了多少字符
        }

        // 空事件：不改状态、不计数（Chrome 每次按键都会来一条）
        if (ranges == 0) {
            Emit(TK_NOOP, (uint16_t)(TF_EMPTY | (kbd ? TF_KBD_DIS : 0)), 0);
            return S_OK;
        }

        CtxState* cs = CtxFind(_ts, pic);
        bool wasComp = cs ? cs->wasComp : false;
        bool isComp  = (comp == 1);

        uint16_t kind  = TK_NOOP;
        uint32_t count = 0;
        uint16_t extra = 0;
        // 焦点在组合期间离开：MS 拼音会把组合内容就地落字，随后不再有 commit 事件。
        // 实测（P7/P7b）：切回后再上屏只计新词，不含旧词，因此这里结算不会重复计。
        if (_ts->focusLost && wasComp && chars > 0) {
            kind  = TK_COMMIT;
            count = chars;
            extra = 0x0010;          // TF_FOCUS_SETTLE
            _ts->focusLost = false;
            isComp = false;
        } else if (isComp) {
            // 组合中：不计数，也不改变分类（commit 时统一结算整段字符）
            kind = TK_NOOP;
        } else if (wasComp) {
            if (chars > 0) { kind = TK_COMMIT;   count = chars; }
            else           { kind = TK_CANCEL; }
        } else {
            if (chars == 0)      kind = TK_NOOP;
            else if (chars == 1) { kind = TK_PASSTHRU; count = chars; }
            else                 { kind = TK_BULK;     count = chars; }
        }

        // 密码框：状态照常推进，但不计数（宁可少统计，不碰敏感内容）
        if (kbd && count > 0) { count = 0; kind = TK_PWD_SKIP; }

        if (cs) cs->wasComp = isComp;

        if (g_debug) Dbg("edit ctx=%p ranges=%lu chars=%lu comp=%d was=%d -> kind=%u count=%u kbd=%d",
                         (void*)pic, ranges, chars, comp, wasComp ? 1 : 0, kind, count, kbd ? 1 : 0);
        Emit(kind, (uint16_t)((kbd ? TF_KBD_DIS : 0) | extra), count);
        return S_OK;
    }
};

class CFocusSink final : public ITfThreadMgrEventSink {
    LONG         _ref = 1;
    ThreadState* _ts;
public:
    explicit CFocusSink(ThreadState* ts) : _ts(ts) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfThreadMgrEventSink)) {
            *ppv = static_cast<ITfThreadMgrEventSink*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override  { return (ULONG)InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&_ref);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    // 所有 TSF 客户端的"挂载"动作都推迟到定时器里做，不在 TSF 自己的回调栈上
    // 调 AdviseSink/GetFocus：那既可能重入，也曾把宿主卡住。
    STDMETHODIMP OnInitDocumentMgr(ITfDocumentMgr* dim) override {
        if (!dim) return S_OK;
        ITfContext* ctx = nullptr;
        if (SUCCEEDED(dim->GetTop(&ctx)) && ctx) {
            ScheduleAttach(_ts, ctx);
            ctx->Release();
        }
        return S_OK;
    }
    STDMETHODIMP OnUninitDocumentMgr(ITfDocumentMgr*) override { return S_OK; }
    STDMETHODIMP OnPushContext(ITfContext* pic) override {
        // 新标签页 / 新面板推入 context 时唯一可靠的信号：
        // TSF 的 OnSetFocus 只在"线程级焦点变化"时来，同一窗口内切标签不会触发。
        ScheduleAttach(_ts, pic);
        return S_OK;
    }
    STDMETHODIMP OnPopContext(ITfContext*) override { return S_OK; }

    STDMETHODIMP OnSetFocus(ITfDocumentMgr* dimFocus, ITfDocumentMgr*) override {
        if (!dimFocus) {
            _ts->focusLost = true;
            DiagOnce(&g_diagFocusNull, "focus null app=%s", g_app);
            return S_OK;
        }
        ITfContext* ctx = nullptr;
        if (SUCCEEDED(dimFocus->GetTop(&ctx)) && ctx) {
            // 只要焦点落到了本线程的某个上下文，就不再是"离开"状态。
            // 注意：同一进程内切换编辑框（ctx 变化）不算离开——那种情况 IME 会
            // 正常走 commit/cancel，若在这里置位会把下一次组合更新误判成落字。
            _ts->focusLost = false;
            ScheduleAttach(_ts, ctx);
            ctx->Release();
        }
        return S_OK;
    }
};

// ---------- context 挂载 ----------
// 0.5.12 之前这里踩了一个很深的坑：初始化时无条件调用 ITfThreadMgr::Activate。
// 真机日志的对照非常明确——
//   18:59:06 [4684] init ok cls=RichEditD2DPT → attach ok → count#1 chars=1
//   19:06:39 [3148] init ok cls=Notepad       → attach miss hr=0x00000001（S_FALSE）
//                                                  → 41 次重试全空，零统计
// 差别只在 Activate 那一刻文档管理器建没建。TSF 的线程管理器一旦被一个
// "焦点还不在任何文档上"的客户端激活，这个线程就被判定为没有文本输入目标，
// 此后即使焦点进了 RichEdit，宿主也不会再建 document manager，GetFocus
// 永远返回 S_FALSE。RichEdit/Word/Chrome 都是自己 Activate 自己建 dm 的，
// 我们抢先激活反而把它们顶掉了。
// 所以改成「先看有没有 dm，有才激活」：EnumDocumentMgrs 是只读查询，
// 没有任何副作用，可以安全地反复调用。
static bool CtxAttached(ThreadState* ts) {
    if (!ts) return false;
    for (auto& s : ts->sinks) if (s.ctx) return true;
    return false;
}

static bool HasDocMgr(ITfThreadMgr* tm) {
    if (!tm) return false;
    IEnumTfDocumentMgrs* e = nullptr;
    if (FAILED(tm->EnumDocumentMgrs(&e)) || !e) return false;
    ITfDocumentMgr* d = nullptr;
    ULONG got = 0;
    e->Next(1, &d, &got);
    e->Release();
    if (got && d) { d->Release(); return true; }
    return false;
}

// 0.5.1 起每个进程只挂 1~4 个线程，而初始化那一刻 GetFocus 可能还是空的
// （窗口刚出现、焦点还没落到文档上）。旧代码只在那一次机会里挂 context，
// 挂不上就永远沉默：init ok 有日志，但一条编辑都收不到。这里改成：
//   1) 初始化后延迟 40ms 再取一次焦点并挂载；
//   2) OnPushContext / OnSetFocus / OnInitDocumentMgr 都投递挂载请求；
//   3) 仍然没有 context 时按 500ms 退避重试，最多约 20 秒。
static void AttachCtx(ThreadState* ts, ITfContext* ctx) {
    if (!ts || !ctx) return;

    int freeIdx = -1, lru = 0;
    for (int i = 0; i < 4; ++i) {
        if (ts->sinks[i].ctx == ctx) { ts->sinks[i].last = ++g_tick; return; }
        if (!ts->sinks[i].ctx && freeIdx < 0) freeIdx = i;
        if (ts->sinks[i].ctx && ts->sinks[i].last < ts->sinks[lru].last) lru = i;
    }

    int idx = (freeIdx >= 0) ? freeIdx : lru;
    CtxSink& s = ts->sinks[idx];
    if (s.ctx) {
        ITfSource* old = nullptr;
        if (SUCCEEDED(s.ctx->QueryInterface(IID_ITfSource, (void**)&old)) && old) {
            if (s.cookie != TF_INVALID_COOKIE) old->UnadviseSink(s.cookie);
            old->Release();
        }
        s.ctx->Release();
        s.ctx = nullptr;
        s.cookie = TF_INVALID_COOKIE;
    }

    ITfSource* src = nullptr;
    if (FAILED(ctx->QueryInterface(IID_ITfSource, (void**)&src)) || !src) {
        DiagOnce(&g_diagAttachFail, "attach fail app=%s reason=no-itfsource ctx=%p",
                 g_app, (void*)ctx);
        return;
    }
    int slot = (int)(ts - g_slots);
    if (!g_sinks[slot].edit) g_sinks[slot].edit = new CEditSink(ts);

    DWORD cookie = TF_INVALID_COOKIE;
    HRESULT hr = src->AdviseSink(IID_ITfTextEditSink,
                                 static_cast<ITfTextEditSink*>(g_sinks[slot].edit), &cookie);
    src->Release();
    if (FAILED(hr)) {
        DiagOnce(&g_diagAttachFail, "attach fail app=%s hr=0x%08X ctx=%p",
                 g_app, (unsigned)hr, (void*)ctx);
        return;
    }
    s.ctx = ctx; ctx->AddRef();
    s.cookie = cookie;
    s.last = ++g_tick;
    DiagOnce(&g_diagAttachOk, "attach ok app=%s ctx=%p cookie=%lu slot=%d",
             g_app, (void*)ctx, (unsigned long)cookie, idx);
}

// 真机日志里另一种失败形态：dm 明明存在，GetFocus 却返回 S_FALSE
// （"有文档管理器，但没有一个是焦点"）。WinUI 3 的编辑区会先建 dm、
// 稍后才 SetFocus，中间的空窗期很长，光等 GetFocus 会一直踩空。
// 直接把每个 dm 的 top context 都挂上：ITfTextEditSink 在非焦点 dm 上同样
// 有效，一旦它被 SetFocus，编辑事件立刻进来，不用再等下一轮定时器。
static int AttachAllDocMgrs(ThreadState* ts) {
    if (!ts || !ts->tm || ts->stopDone) return 0;
    IEnumTfDocumentMgrs* e = nullptr;
    if (FAILED(ts->tm->EnumDocumentMgrs(&e)) || !e) return 0;
    ITfDocumentMgr* dm = nullptr;
    ULONG got = 0;
    int n = 0;
    while (e->Next(1, &dm, &got) == S_OK && got == 1 && dm) {
        ITfContext* c = nullptr;
        if (SUCCEEDED(dm->GetTop(&c)) && c) {
            AttachCtx(ts, c);
            c->Release();
            ++n;
        }
        dm->Release();
        dm = nullptr;
        got = 0;
    }
    e->Release();
    return n;
}

// 焦点 sink 只在"我们确实占着这个 TSF 会话"时注册，避免在未激活的
// 线程管理器上留下回调（那种状态下回调也不会来，纯属浪费）。
static void AdviseFocusSink(ThreadState* ts) {
    if (!ts || !ts->tm || ts->cookieFocus != TF_INVALID_COOKIE) return;
    ITfSource* tmSrc = nullptr;
    if (FAILED(ts->tm->QueryInterface(IID_ITfSource, (void**)&tmSrc)) || !tmSrc) return;
    int idx = (int)(ts - g_slots);
    if (!g_sinks[idx].focus) g_sinks[idx].focus = new CFocusSink(ts);
    DWORD c = TF_INVALID_COOKIE;
    if (SUCCEEDED(tmSrc->AdviseSink(IID_ITfThreadMgrEventSink,
                                    static_cast<ITfThreadMgrEventSink*>(g_sinks[idx].focus), &c)))
        ts->cookieFocus = c;
    tmSrc->Release();
}

// 同步尝试一次挂载：确认有 dm → 激活 → GetFocus → GetTop → AdviseSink。
// 三个时机用它：初始化刚结束、轮询定时器、收到键盘消息。
// 关键约束：HasDocMgr 为假时绝不 Activate（原因见文件上方那段真机日志）。
// 返回 true 表示这次真的挂上了。
static bool TryAttachNow(ThreadState* ts, const char* why) {
    if (!ts || ts->state != 2 || !ts->tm || ts->stopDone) return false;
    if (CtxAttached(ts)) return true;                    // 已经挂上了，不必再试

    if (!HasDocMgr(ts->tm)) {
        DiagOnce(&g_diagAttachMiss, "attach miss app=%s why=%s reason=no-dm cls=%s",
                 g_app, why, FocusCls());
        return false;
    }

    TfClientId cid = 0;
    HRESULT hrAct = ts->tm->Activate(&cid);
    if (FAILED(hrAct)) {
        DiagOnce(&g_diagAttachFail, "attach fail app=%s reason=activate hr=0x%08X",
                 g_app, (unsigned)hrAct);
        return false;
    }
    ts->activated = true;
    AdviseFocusSink(ts);

    ITfDocumentMgr* dm = nullptr;
    HRESULT hr = ts->tm->GetFocus(&dm);
    if (FAILED(hr) || !dm) {
        // 有 dm 但没焦点：把现有 dm 全挂上，等它被 SetFocus（见 AttachAllDocMgrs）。
        int nDm = AttachAllDocMgrs(ts);
        if (CtxAttached(ts)) {
            DiagOnce(&g_diagAttachOk, "attach ok app=%s via=dm-enum n=%d why=%s",
                     g_app, nDm, why);
            return true;
        }
        // 只有"这次是我们激活的"才撤回；应用自己已经激活（S_FALSE）时
        // 撤回会把它的 TSF 会话一起打断。
        if (hrAct == S_OK) { ts->tm->Deactivate(); ts->activated = false; }
        DiagOnce(&g_diagAttachMiss, "attach miss app=%s why=%s hr=0x%08X dmN=%d cls=%s",
                 g_app, why, (unsigned)hr, nDm, FocusCls());
        return false;
    }
    ITfContext* c = nullptr;
    HRESULT hrTop = dm->GetTop(&c);
    if (FAILED(hrTop) || !c) {
        DiagOnce(&g_diagAttachMiss, "attach miss app=%s why=%s reason=no-top hr=0x%08X cls=%s",
                 g_app, why, (unsigned)hrTop, FocusCls());
        dm->Release();
        return false;
    }
    AttachCtx(ts, c);
    c->Release();
    dm->Release();
    return CtxAttached(ts);
}

static void ScheduleAttach(ThreadState* ts, ITfContext* ctx) {
    if (!ts) return;
    if (ctx) {
        if (ts->pending) ts->pending->Release();
        ctx->AddRef();
        ts->pending = ctx;
    }
    if (!ts->attachTimer) ts->attachTimer = SetTimer(nullptr, 0, 40, AttachTimer);
}

static void CALLBACK AttachTimer(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    ThreadState* ts = (ThreadState*)TlsGetValue(g_tls);
    if (!ts) return;
    ts->attachTimer = 0;
    // 收到停止信号就别再排下一次：加载器会紧接着卸载钩子，残留定时器没有意义
    if (ts->state != 2 || ts->stopDone ||
        (g_evtStop && WaitForSingleObject(g_evtStop, 0) == WAIT_OBJECT_0)) {
        if (ts->pending) { ts->pending->Release(); ts->pending = nullptr; }
        return;
    }

    if (ts->pending) {
        ITfContext* c = ts->pending;
        ts->pending = nullptr;
        // 有明确的 context：先让会话激活，再挂。Activate 失败也照样挂——
        // context 本身有效，AdviseSink 不依赖客户端 id。
        if (!ts->activated) {
            TfClientId cid = 0;
            if (SUCCEEDED(ts->tm->Activate(&cid))) {
                ts->activated = true;
                AdviseFocusSink(ts);
            }
        }
        AttachCtx(ts, c);
        c->Release();
    }

    if (!CtxAttached(ts)) TryAttachNow(ts, "timer");

    if (CtxAttached(ts)) {
        ts->attachTry = 0;
    } else if (++ts->attachTry <= 100) {     // 300ms × 100 = 30 秒
        ts->attachTimer = SetTimer(nullptr, 0, 300, AttachTimer);
    } else {
        DWORD fgPid = 0, fgTid = 0;
        if (HWND fg = GetForegroundWindow()) fgTid = GetWindowThreadProcessId(fg, &fgPid);
        DiagOnce(&g_diagAttachFail,
                 "attach fail app=%s reason=no-context after %d tries cls=%s my_tid=%lu "
                 "fg_pid=%lu fg_tid=%lu",
                 g_app, ts->attachTry, FocusCls(), (unsigned long)ts->tid,
                 (unsigned long)fgPid, (unsigned long)fgTid);
    }
}

static void InitOnUIThread(ThreadState* ts) {
    if (!ts) return;
    ts->state = 1;
    Dbg("core %s init on tid=%lu", TS_CORE_VER, (unsigned long)GetCurrentThreadId());

    // 测试开关：TYPESTAT_NO_TSF=1 时整条 TSF 链路都不建，只验证消息通道。
    // 用来复现「经典 Win32 控件/CUAS 不建 document manager」现场——真机日志里
    // attach fail reason=no-context 就是那种情况。普通用户不会设置这个变量。
    wchar_t noTsf[8] = {0};
    if (GetEnvironmentVariableW(L"TYPESTAT_NO_TSF", noTsf, 8) > 0) {
        ts->state = 3;
        Emit(TK_INIT, 0, 0);
        DiagInit("skip-tsf", 0, 0);
        return;
    }

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (hrCo == RPC_E_CHANGED_MODE) {
        ts->state = 3;
        Emit(TK_INIT_FAIL, TF_MTA, 0);
        DiagInit("fail-mta", (long)hrCo, 0);
        Dbg("CoInitializeEx RPC_E_CHANGED_MODE, abort");
        return;
    }

    HRESULT hr = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_ITfThreadMgr, (void**)&ts->tm);
    if (FAILED(hr) || !ts->tm) {
        ts->state = 3;
        Emit(TK_INIT_FAIL, 0, 0);
        DiagInit("fail-com", (long)hr, 0);
        Dbg("CoCreateInstance failed hr=0x%08X", (unsigned)hr);
        return;
    }

    ts->state = 2;
    Emit(TK_INIT, 0, 0);
    DiagInit("ok", 0, HasDocMgr(ts->tm) ? 1 : 0);
    Dbg("init done tm=%p", (void*)ts->tm);

    // 先按 0.5.7 的时机同步挂一次：如果线程里已经有文档管理器（Word / 浏览器
    // / 已经被输入过的记事本），这一次就能挂上；没有则交给轮询——但轮询里
    // 也只查不激活，等宿主自己把 dm 建出来。
    if (!TryAttachNow(ts, "init")) ScheduleAttach(ts, nullptr);
}

static ThreadState* GetSlot() {
    ThreadState* ts = (ThreadState*)TlsGetValue(g_tls);
    if (ts) return ts;
    if (!g_lockInit) return nullptr;

    EnterCriticalSection(&g_lock);
    for (int i = 0; i < 8; ++i) {
        if (g_slots[i].tid == 0) {
            g_slots[i].tid = GetCurrentThreadId();
            g_slots[i].state = 0;
            ts = &g_slots[i];
            break;
        }
    }
    LeaveCriticalSection(&g_lock);

    if (ts) TlsSetValue(g_tls, ts);
    return ts;
}

// ---------- 消息通道：不依赖 TSF 的字符统计 ----------
// 0.5.8 的真机日志暴露了 TSF 的硬限制：notepad.exe 里 GetFocus 连续 41 次为空，
// OnSetFocus / OnPushContext 一次都没来。原因是经典 Win32 编辑控件走 CUAS
// （Cicero Unaware Application Support）桥接，纯键盘输入时根本不会建立
// document manager——对这类窗口，TSF 这条通道等于不存在。
//
// 但字符上屏一定会留下消息痕迹：
//   * 英文/数字直通：TranslateMessage(WM_KEYDOWN) → WM_CHAR
//   * 输入法上屏：WM_IME_CHAR（DefWindowProc 通常会再转一条 WM_CHAR）
// 已注入的 WH_GETMESSAGE 钩子本来就能看到队列里的每一条消息，直接在这里
// 按「一条消息 = 一个字符」计数即可，不需要再装第二个钩子。
//
// 与 TSF 互斥：TSF 一旦报过带字符的编辑事件，本条消息通道整会话让位。
// 判据只升不降——WM_CHAR 早于字符插入，OnEndEdit 晚于字符插入，用时间窗
// 判断必然错拍，Word 这类 TSF 应用会把每个字符计两次。
static volatile LONG g_diagMsgCh = 0, g_diagMsgPwd = 0, g_diagKey = 0;

// 曾经的 TsfActive 看门狗（"TSF 报过字符就把消息通道压 30 秒"）已经删掉：
// 它会让两条通道的**时间窗错开**。真机日志（flush#1 n=1 tsf=2）显示，
// 打开记事本立刻连打 3 个字符时，第一个字符落在 TSF context 建立之前，
// 消息通道收到了它的 WM_CHAR；后两个被 TsfActive 挡在门外、由 TSF 计到。
// 于是消息通道只有 1 个、TSF 有 2 个，"TSF 已计满"的判定成立，第一个字符
// 就永远补不回来。现在所有字符一律进队列，到点按字符数差额补足，
// 两条通道各自贡献自己真正读到的部分。

// 消息通道的字符不立刻落盘：先攒 200ms，到点看这期间 TSF 计了多少字符。
//   * TSF 计满 → 这批字符 TSF 已经全部计过，一个都不补
//   * TSF 计了一部分（典型：窗口刚打开，第一个字符落在 context 建立之前）
//     → 只补差额，而不是像旧版那样整批丢弃
//   * TSF 一个都没计 → 说明这个应用里 TSF 读不到字符，全部由消息通道补上
// 为什么必须延迟：WM_CHAR 在字符真正插入之前就被钩子看到，OnEndEdit 在插入
// 之后才触发，两者相差不到 10ms。立刻计数的话，凡是 TSF 能工作的应用，
// 每个字符都会被计两次；「打开应用后 2 秒内先信 TSF」这类时间窗也治不干净——
// 用户什么时候开始打字是不可预测的。
//
// 旧版用 lastTsfChar 时间戳做布尔判断（"这期间 TSF 报过没有"），只要 TSF 报过
// 一个字符就把整批丢掉。真机压测（打开记事本立刻连打 3 个字符、10 轮）因此
// 稳定少 1 个字符：第一个落在 context 建立之前，后两个被 TSF 计到，于是 3 个
// 全被丢弃，只剩 TSF 的 2 个。改成按字符数差额补足后 10 轮全部精确。
static void CALLBACK FlushTimer(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    ThreadState* ts = (ThreadState*)TlsGetValue(g_tls);
    if (!ts) return;
    ts->flushTimer = 0;
    uint32_t n = ts->pendingChars;
    uint32_t tsfDelta = ts->tsfChars - ts->pendingTsfChars;
    ts->pendingChars = 0;
    if (!n || ts->stopDone) return;
    DiagOnce(&g_diagFlush, "flush#1 app=%s n=%u tsf=%u", g_app, n, tsfDelta);
    if (tsfDelta >= n) return;                 // TSF 全计了，不补
    Emit(TK_PASSTHRU, TF_MSG_CH, n - tsfDelta);
}

static void QueueChar(ThreadState* ts) {
    if (!ts->pendingChars) {
        ts->pendingTsfChars = ts->tsfChars;
        ts->pendingChars = 1;
        ts->flushTimer = SetTimer(nullptr, 0, 200, FlushTimer);
        return;
    }
    ts->pendingChars++;
}

// 密码框：ES_PASSWORD 只对 Edit / RichEdit 家族有意义，其他类不去猜样式位
static bool IsPasswordEdit(HWND h) {
    wchar_t cls[32] = {0};
    if (!h || !GetClassNameW(h, cls, 32)) return false;
    if (_wcsicmp(cls, L"Edit") != 0 && _wcsnicmp(cls, L"RichEdit", 8) != 0) return false;
    return (GetWindowLongPtrW(h, GWL_STYLE) & ES_PASSWORD) != 0;
}

static void OnHostMessage(ThreadState* ts, const MSG* m) {
    if (!m || !m->hwnd) return;                    // 线程消息没有窗口，不可能是文本输入
    bool isChar = (m->message == WM_CHAR || m->message == WM_IME_CHAR);
    bool isKey  = (m->message == WM_KEYDOWN);
    if (!isChar && !isKey) return;
    if (ts->stopDone) return;

    // 用户开始打字了，而 TSF 还没挂上：就地试一次。
    // 文档管理器通常在这一刻之前就已经由宿主建好，是挂载成功率最高的时机。
    // 300ms 限频：一次按键会带出 KEYDOWN/CHAR 两条消息，不必每条都做 COM 调用。
    if (ts->state == 2 && ts->tm && !CtxAttached(ts)) {
        DWORD now = GetTickCount();
        if (!ts->lastAttachTry || now - ts->lastAttachTry >= 300) {
            ts->lastAttachTry = now;
            if (TryAttachNow(ts, isKey ? "key" : "char")) {
                ts->attachTry = 0;
                if (ts->attachTimer) { KillTimer(nullptr, ts->attachTimer); ts->attachTimer = 0; }
            }
        }
    }

    if (isKey) {
        // 只记第一条按键：用来区分「钩子根本没挂到有消息的线程」和
        // 「挂对了、按键也在，但应用自己消化了 WM_CHAR」——后者不会产生字符消息。
        if (m->wParam >= 0x20) DiagOnce(&g_diagKey, "msg key#1 app=%s vk=0x%02X",
                                        g_app, (unsigned)m->wParam);
        return;
    }

    WPARAM ch  = m->wParam;
    DWORD  now = GetTickCount();

    if (m->message == WM_IME_CHAR) {
        ts->lastImeCh   = ch;
        ts->lastImeTick = now;
        if (ch < 0x20 || ch == 0x7F || ch > 0xFFFF) return;
        if (IsPasswordEdit(m->hwnd)) {
            DiagOnce(&g_diagMsgPwd, "msg pwd-skip app=%s via=wm_ime_char", g_app);
            return;
        }
        DiagOnce(&g_diagMsgCh, "msg#1 app=%s via=wm_ime_char ch=0x%04X", g_app, (unsigned)ch);
        QueueChar(ts);
        return;
    }

    // WM_CHAR：紧跟在 WM_IME_CHAR 后面的同值消息是 DefWindowProc 的转换，跳过
    if (ts->lastImeCh && ch == ts->lastImeCh && now - ts->lastImeTick <= 120) {
        ts->lastImeCh = 0;
        return;
    }
    ts->lastImeCh = 0;

    if (ch == 0x08 || ch == 0x1B || ch == 0x7F) return;        // 退格 / ESC / DEL 不上屏
    if (ch < 0x20 && ch != 0x09 && ch != 0x0D) return;         // 其余控制字符
    if (IsPasswordEdit(m->hwnd)) {
        DiagOnce(&g_diagMsgPwd, "msg pwd-skip app=%s via=wm_char", g_app);
        return;
    }
    DiagOnce(&g_diagMsgCh, "msg#1 app=%s via=wm_char ch=0x%04X", g_app, (unsigned)ch);
    QueueChar(ts);
}

// ---------- 导出：钩子入口 ----------
// 不在钩子里直接建 TSF 会话：Chrome/Word 的 UI 线程可能正处在自己的锁或
// 窗口创建过程中，在钩子里做 CoCreateInstance/Activate 会卡住它（26H2 上
// 表现为浏览器卡死、闪退）。改成挂一个线程定时器，等这条消息处理完、
// 回到消息循环后再初始化。
static void CALLBACK TSInitTimer(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    ThreadState* ts = (ThreadState*)TlsGetValue(g_tls);
    if (ts && ts->state == 1) {
        ts->timerId = 0;
        InitOnUIThread(ts);
    }
}

extern "C" __declspec(dllexport) LRESULT CALLBACK TypeStatHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        ThreadState* ts = GetSlot();
        if (ts && ts->state == 0) {
            ts->state = 1;                 // 先占住，避免同一线程重复排队
            ts->initQueued = GetTickCount();
            // nIDEvent=0：由系统分配唯一 ID，避免和宿主自己的定时器撞号
            ts->timerId = SetTimer(nullptr, 0, 1, TSInitTimer);
            if (!ts->timerId)
                InitOnUIThread(ts);        // 极老系统/无消息循环时退回同步初始化
        } else if (ts && ts->state == 1) {
            // 兜底：定时器没被派发（宿主自定义消息循环、定时器被清理等）。
            // 只要线程还在处理消息，钩子就会再次进来，1 秒后同步初始化，
            // 宁可承担一次初始化开销，也不能让统计永久失效。
            if (ts->initQueued && GetTickCount() - ts->initQueued >= 1000) {
                if (ts->timerId) { KillTimer(nullptr, ts->timerId); ts->timerId = 0; }
                InitOnUIThread(ts);
            }
        } else if (ts && (ts->state == 2 || ts->state == 3) && (wp & PM_REMOVE) && lp) {
            // state=2：TSF 就绪，但可能根本没挂上 context（传统 Win32 控件），
            //          由消息通道兜底；TSF 有字符事件时它自动让位。
            // state=3：TSF 初始化失败（MTA 线程等），消息通道是唯一通道。
            OnHostMessage(ts, (const MSG*)lp);
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// 供测试脚本探测：0=未初始化 1=初始化中 2=就绪 3=失败
extern "C" __declspec(dllexport) LONG TypeStatThreadState() {
    ThreadState* ts = (ThreadState*)TlsGetValue(g_tls);
    return ts ? ts->state : -1;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        g_hmod = h;
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_lock);
        g_lockInit = true;
        g_tls = TlsAlloc();
        InitAppName();
        wchar_t dbg[8] = {0};
        g_debug = GetEnvironmentVariableW(L"TYPESTAT_DEBUG", dbg, 8) > 0;
        g_mtxLog = CreateMutexW(nullptr, FALSE, TS_LOG_MUTEX);
        g_evtStop = CreateEventW(nullptr, TRUE, FALSE, TS_STOP_EVENT);
        OpenEventFile();
        break;
    }
    case DLL_PROCESS_DETACH:
        // 注意：DllMain 里不做任何文件 I/O（持有 loader lock，容易死锁），
        // 统计总计改为通过 events.dat 的记录数核对。
        if (g_evtFile != INVALID_HANDLE_VALUE) { CloseHandle(g_evtFile); g_evtFile = INVALID_HANDLE_VALUE; }
        if (g_mtxLog) { CloseHandle(g_mtxLog); g_mtxLog = nullptr; }
        if (g_evtStop) { CloseHandle(g_evtStop); g_evtStop = nullptr; }
        if (g_tls != TLS_OUT_OF_INDEXES) { TlsFree(g_tls); g_tls = TLS_OUT_OF_INDEXES; }
        if (g_lockInit) { DeleteCriticalSection(&g_lock); g_lockInit = false; }
        break;
    }
    return TRUE;
}
