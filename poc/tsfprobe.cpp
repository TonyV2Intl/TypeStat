// tsfprobe.cpp —— TSF commit 捕获探针（PoC）
//
// 只回答一个问题：当微软拼音是活动输入法时，进程内的 TSF 组件能否通过
// ITfTextEditSink::OnEndEdit 收到它产生的上屏事件？
//
// 隐私约束：本文件不写出任何字符内容。只记录「本次变更的 range 数」
// 和「字符数」。日志里不会出现用户输入。
//
// 加载方式（仅 PoC）：外部 injector 用 CreateRemoteThread+LoadLibrary 注入，
// 本 DLL 再用 WH_GETMESSAGE 钩子把初始化挪到目标 UI 线程（TSF 的
// ITfThreadMgr 是 per-thread 的，必须在有消息循环的线程上创建）。
// 钩子在初始化完成后立刻卸载。这不代表最终加载方案。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <msctf.h>
#include <stdio.h>
#include <string>

static HANDLE           g_logFile    = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static bool             g_csInit     = false;

static ITfThreadMgr*    g_tm         = nullptr;
static ITfDocumentMgr*  g_dm         = nullptr;
static ITfContext*      g_ctx        = nullptr;
static DWORD            g_cookieEdit = TF_INVALID_COOKIE;
static DWORD            g_cookieFocus= TF_INVALID_COOKIE;
static HHOOK            g_hook       = nullptr;
static HMODULE          g_hmodSelf   = nullptr;
static volatile LONG    g_inited     = 0;
static DWORD            g_tid        = 0;

// 跨调用的组合状态机（判定"上屏 / 直通 / 粘贴"）
static ITfContext*      g_lastCtx    = nullptr;
static bool             g_wasComposing = false;
// 进程内累计（仅用于和实际键入量对账）
static ULONG            g_sumCommit  = 0;
static ULONG            g_sumPassthru= 0;
static ULONG            g_sumPaste   = 0;
static ULONG            g_sumCancel  = 0;

// ---------- 补齐 mingw 缺失的定义（值取自 Windows SDK msctf.idl） ----------
// mingw 的 msctf.h 对这几个 GUID 只有 EXTERN_C 声明、无 DEFINE_GUID 实体，
// 直接引用会 undefined reference。这里用局部常量，避开与头文件同名符号。
//   GUID_PROP_ATTRIBUTE                    {34B45670-7526-11D2-A147-00105A2799B5}
//   GUID_PROP_COMPOSING                    {E12AC060-AF15-11D2-AFC5-00105A2799B5}
//   GUID_COMPARTMENT_KEYBOARD_DISABLED     {71A5B253-1951-466B-9FBC-9C8808FA84F2}
//   GUID_COMPARTMENT_EMPTYCONTEXT          {D7487DBF-804E-41C5-894D-AD96FD4EEA13}
static const GUID kPropAttribute   = {0x34B45670,0x7526,0x11D2,{0xA1,0x47,0x00,0x10,0x5A,0x27,0x99,0xB5}};
static const GUID kPropComposing   = {0xE12AC060,0xAF15,0x11D2,{0xAF,0xC5,0x00,0x10,0x5A,0x27,0x99,0xB5}};
static const GUID kCompKbdDisabled = {0x71A5B253,0x1951,0x466B,{0x9F,0xBC,0x9C,0x88,0x08,0xFA,0x84,0xF2}};
static const GUID kCompEmptyCtx    = {0xD7487DBF,0x804E,0x41C5,{0x89,0x4D,0xAD,0x96,0xFD,0x4E,0xEA,0x13}};

// mingw 的 TF_PROPERTYVAL 是 TSF 1.0 的旧布局（GUID guidId + VARIANT），
// Win8+ 实际是 VARIANT varId + VARIANT varValue（40 -> 48 字节）。
// 沿用旧结构会被系统写越界，必须自己定义。
struct TF_PROPERTYVAL2 { VARIANT varId; VARIANT varValue; };

// 一次编辑的属性分桶。只累加计数，不保存任何字符。
struct AttrStat {
    ULONG input        = 0;   // TF_ATTR_INPUT           组合中
    ULONG targetConv   = 0;   // TF_ATTR_TARGET_CONVERTED    上屏（已转换）
    ULONG targetNotCnv = 0;   // TF_ATTR_TARGET_NOTCONVERTED 上屏（未转换）
    ULONG converted    = 0;   // TF_ATTR_CONVERTED       已转换但非目标
    ULONG fixedConv    = 0;   // TF_ATTR_FIXEDCONVERTED
    ULONG inputErr     = 0;   // TF_ATTR_INPUT_ERROR
    ULONG noAttr       = 0;   // 无属性段 -> 直通字符 / 粘贴
    ULONG attrSegs     = 0;   // 属性段个数（诊断用）
    ULONG attrChars    = 0;   // 带属性的字符总数（诊断用）
};

// ---------- 日志：只写事件元数据，绝不写字符内容 ----------
static void LogOpen() {
    if (g_logFile != INVALID_HANDLE_VALUE) return;

    wchar_t dir[MAX_PATH] = {0}, path[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wcscat_s(dir, MAX_PATH, L"\\TypeStat");
    CreateDirectoryW(dir, nullptr);
    swprintf_s(path, MAX_PATH, L"%s\\tsfprobe.log", dir);

    g_logFile = CreateFileW(path, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_logFile == INVALID_HANDLE_VALUE) {
        // 退路：%TEMP%
        wchar_t tmp[MAX_PATH] = {0};
        if (GetTempPathW(MAX_PATH, tmp) == 0) return;
        swprintf_s(path, MAX_PATH, L"%stsprobe.log", tmp);
        g_logFile = CreateFileW(path, FILE_APPEND_DATA,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_logFile == INVALID_HANDLE_VALUE) return;
    }

    SYSTEMTIME st; GetLocalTime(&st);
    char hdr[256];
    int len = sprintf_s(hdr, "\r\n===== probe attach %04d-%02d-%02d %02d:%02d:%02d pid=%lu =====\r\n",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                        (unsigned long)GetCurrentProcessId());
    DWORD wrote = 0;
    if (len > 0) WriteFile(g_logFile, hdr, (DWORD)len, &wrote, nullptr);
}

static void Log(const wchar_t* fmt, ...) {
    if (g_logFile == INVALID_HANDLE_VALUE) return;
    wchar_t wbuf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(wbuf, _TRUNCATE, fmt, ap);
    va_end(ap);

    int need = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return;
    char* ubuf = (char*)_alloca((size_t)need);
    int got = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, ubuf, need, nullptr, nullptr);
    if (got <= 1) return;
    ubuf[got - 1] = '\n';

    if (g_csInit) EnterCriticalSection(&g_cs);
    DWORD wrote = 0;
    WriteFile(g_logFile, ubuf, (DWORD)got, &wrote, nullptr);
    if (g_csInit) LeaveCriticalSection(&g_cs);
}

static const wchar_t* HrName(HRESULT hr) {
    switch (hr) {
    case S_OK: return L"S_OK";
    case S_FALSE: return L"S_FALSE";
    case E_INVALIDARG: return L"E_INVALIDARG";
    case E_OUTOFMEMORY: return L"E_OUTOFMEMORY";
    case E_FAIL: return L"E_FAIL";
    case E_NOTIMPL: return L"E_NOTIMPL";
    case E_NOINTERFACE: return L"E_NOINTERFACE";
    case TF_E_DISCONNECTED: return L"TF_E_DISCONNECTED";
    case TF_E_INVALIDVIEW: return L"TF_E_INVALIDVIEW";
    case TF_E_NOLOCK: return L"TF_E_NOLOCK";
    case TF_E_NOTOWNEDRANGE: return L"TF_E_NOTOWNEDRANGE";
    default: return L"(other)";
    }
}

static void LogHr(const wchar_t* what, HRESULT hr) {
    wchar_t buf[64];
    swprintf_s(buf, L"0x%08X", (unsigned)hr);
    Log(L"  %-28s hr=%s (%s)", what, buf, HrName(hr));
}

// ---------- 属性分析辅助 ----------
static ULONG RangeLen(TfEditCookie ec, ITfRange* r) {
    if (!r) return 0;
    WCHAR buf[512];
    ULONG got = 0;
    if (SUCCEEDED(r->GetText(ec, 0, buf, 511, &got))) {
        SecureZeroMemory(buf, sizeof(buf));   // 字符只在栈上过一遍
        return got;
    }
    return 0;
}

static ULONG RangeLenFromVar(TfEditCookie ec, VARIANT& varId) {
    if (varId.vt != VT_UNKNOWN || !varId.punkVal) return 0;
    ITfRange* sr = nullptr;
    ULONG n = 0;
    if (SUCCEEDED(varId.punkVal->QueryInterface(IID_ITfRange, (void**)&sr)) && sr) {
        n = RangeLen(ec, sr);
        sr->Release();
    }
    return n;
}

// 密码框 / 空上下文判定：TSF 的标准做法是同时看两个 compartment
static BOOL IsKeyboardDisabled(ITfContext* ctx) {
    BOOL disabled = FALSE;
    ITfCompartmentMgr* cm = nullptr;
    if (FAILED(ctx->QueryInterface(IID_ITfCompartmentMgr, (void**)&cm)) || !cm) return FALSE;

    ITfCompartment* c = nullptr;
    if (SUCCEEDED(cm->GetCompartment(kCompKbdDisabled, &c)) && c) {
        VARIANT v; VariantInit(&v);
        if (SUCCEEDED(c->GetValue(&v)) && v.vt == VT_I4) disabled = (v.lVal != 0);
        VariantClear(&v);
        c->Release();
        c = nullptr;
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

// GUID_PROP_COMPOSING 单值：辅助交叉验证（-1 = 读不到）
static int GetComposingProp(ITfReadOnlyProperty* pComp, TfEditCookie ec, ITfRange* r) {
    if (!pComp) return -1;
    VARIANT v; VariantInit(&v);
    int res = -1;
    if (SUCCEEDED(pComp->GetValue(ec, r, &v))) {
        if (v.vt == VT_I4)      res = (v.lVal != 0) ? 1 : 0;
        else if (v.vt == VT_UI4) res = (v.ulVal != 0) ? 1 : 0;
    }
    VariantClear(&v);
    return res;
}

// 把一个变更 range 按 TF_ATTR 拆成属性段并归类计数
static void AnalyzeRange(TfEditCookie ec, ITfReadOnlyProperty* pAttr,
                         ITfRange* r, AttrStat* st) {
    bool anyAttr = false;

    if (pAttr) {
        VARIANT v; VariantInit(&v);
        HRESULT hr = pAttr->GetValue(ec, r, &v);
        Log(L"    .. attrHr=0x%08X attrVt=%d", (unsigned)hr, (int)v.vt);

        // 情况一：整个 range 只有一个属性值 -> 直接是 VT_I4
        if (SUCCEEDED(hr) && (v.vt == VT_I4 || v.vt == VT_UI4)) {
            anyAttr = true;
            st->attrSegs++;
            int a = (v.vt == VT_I4) ? v.lVal : (int)v.ulVal;
            ULONG n = RangeLen(ec, r);
            st->attrChars += n;
            switch (a) {
            case TF_ATTR_INPUT:               st->input        += n; break;
            case TF_ATTR_TARGET_CONVERTED:    st->targetConv   += n; break;
            case TF_ATTR_TARGET_NOTCONVERTED: st->targetNotCnv += n; break;
            case TF_ATTR_CONVERTED:           st->converted    += n; break;
            case TF_ATTR_FIXEDCONVERTED:      st->fixedConv    += n; break;
            case TF_ATTR_INPUT_ERROR:         st->inputErr     += n; break;
            default:                          st->noAttr       += n; break;
            }
            Log(L"    .. single attr=%d len=%lu", a, n);
        }
        // 情况二：range 内属性有分段 -> IEnumTfPropertyValue
        else if (SUCCEEDED(hr) && v.vt == VT_UNKNOWN && v.punkVal) {
            IEnumTfPropertyValue* pe = nullptr;
            if (SUCCEEDED(v.punkVal->QueryInterface(IID_IEnumTfPropertyValue, (void**)&pe)) && pe) {
                TF_PROPERTYVAL2 pv;
                ULONG fetched = 0;
                while (pe->Next(1, (TF_PROPERTYVAL*)&pv, &fetched) == S_OK) {
                    anyAttr = true;
                    st->attrSegs++;
                    int a = -999;
                    if (pv.varValue.vt == VT_I4)       a = pv.varValue.lVal;
                    else if (pv.varValue.vt == VT_UI4) a = (int)pv.varValue.ulVal;

                    ULONG n = RangeLenFromVar(ec, pv.varId);
                    st->attrChars += n;
                    switch (a) {
                    case TF_ATTR_INPUT:                 st->input        += n; break;
                    case TF_ATTR_TARGET_CONVERTED:      st->targetConv   += n; break;
                    case TF_ATTR_TARGET_NOTCONVERTED:   st->targetNotCnv += n; break;
                    case TF_ATTR_CONVERTED:             st->converted    += n; break;
                    case TF_ATTR_FIXEDCONVERTED:        st->fixedConv    += n; break;
                    case TF_ATTR_INPUT_ERROR:           st->inputErr     += n; break;
                    default:                            st->noAttr       += n; break;
                    }
                    VariantClear(&pv.varId);
                    VariantClear(&pv.varValue);
                }
                pe->Release();
            }
        }
        VariantClear(&v);
    }

    if (!anyAttr) {
        st->noAttr += RangeLen(ec, r);
    }

}

// ---------- 编辑 sink ----------
class CEditSink : public ITfTextEditSink {
    LONG _ref = 1;
public:
    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfTextEditSink)) {
            *ppv = static_cast<ITfTextEditSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&_ref);
        if (n == 0) delete this;
        return n;
    }

    // ITfTextEditSink
    STDMETHODIMP OnEndEdit(ITfContext* pic, TfEditCookie ec, ITfEditRecord* pRec) override {
        if (!pRec) { Log(L"[OnEndEdit] pEditRecord=null"); return S_OK; }

        BOOL selChanged = FALSE;
        pRec->GetSelectionStatus(&selChanged);

        // 密码框 / 空上下文：只记录标志，本次仍照常分析（PoC 要看真实数据）
        BOOL kbdDisabled = IsKeyboardDisabled(pic);

        // 属性对象（GUID_PROP_ATTRIBUTE -> TF_DA_ATTR_INFO）
        ITfProperty* pAttr = nullptr;
        HRESULT hrProp = pic->GetProperty(kPropAttribute, &pAttr);
        ITfProperty* pComp = nullptr;
        pic->GetProperty(kPropComposing, &pComp);

        IEnumTfRanges* pEnum = nullptr;
        HRESULT hr = pRec->GetTextAndPropertyUpdates(TF_GTP_INCL_TEXT, nullptr, 0, &pEnum);

        Log(L"[OnEndEdit] ctx=%p ec=%lu sel=%d kbdDisabled=%d propHr=0x%08X enumHr=0x%08X",
            (void*)pic, (unsigned long)ec, selChanged ? 1 : 0, kbdDisabled ? 1 : 0,
            (unsigned)hrProp, (unsigned)hr);

        if (SUCCEEDED(hr) && pEnum) {
            AttrStat st;
            ULONG ranges = 0, chars = 0;
            int compNow = -1;
            bool first = true;
            ITfRange* r = nullptr;
            while (pEnum->Next(1, &r, nullptr) == S_OK) {
                ranges++;
                chars += RangeLen(ec, r);
                if (first) { compNow = GetComposingProp(pComp, ec, r); first = false; }
                AnalyzeRange(ec, SUCCEEDED(hrProp) ? pAttr : nullptr, r, &st);
                r->Release();
                r = nullptr;
            }
            pEnum->Release();

            // ---- 状态机分类 ----
            bool wasComp = (g_lastCtx == pic) ? g_wasComposing : false;
            bool isComp  = (compNow == 1);

            const wchar_t* kind = L"NONE";
            ULONG count = 0;
            if (isComp) {
                kind = L"COMPOSING";                 // 组合中，不计数
            } else if (wasComp) {
                if (chars > 0) { kind = L"IME_COMMIT"; count = chars; g_sumCommit += chars; }
                else           { kind = L"IME_CANCEL"; g_sumCancel++; }
            } else {
                if (chars == 0)       kind = L"NOOP";
                else if (chars == 1)  { kind = L"PASSTHRU_KEY"; count = chars; g_sumPassthru += chars; }
                else                  { kind = L"PASTE_OR_BULK"; count = chars; g_sumPaste += chars; }
            }

            if (g_lastCtx != pic) {
                if (g_lastCtx) g_lastCtx->Release();
                g_lastCtx = pic;
                if (g_lastCtx) g_lastCtx->AddRef();
                g_wasComposing = false;
                wasComp = false;
            }
            g_wasComposing = isComp;

            Log(L"  -> ranges=%lu chars=%lu | IN=%lu TGTCONV=%lu TGTNOT=%lu CONV=%lu FIXED=%lu ERR=%lu NOATTR=%lu | segs=%lu",
                ranges, chars,
                st.input, st.targetConv, st.targetNotCnv, st.converted,
                st.fixedConv, st.inputErr, st.noAttr, st.attrSegs);
            Log(L"  >> KIND=%s COUNT=%lu  (wasComp=%d nowComp=%d)",
                kind, count, wasComp ? 1 : 0, isComp ? 1 : 0);
            Log(L"  == SUM commit=%lu passthru=%lu paste=%lu cancel=%lu",
                g_sumCommit, g_sumPassthru, g_sumPaste, g_sumCancel);
        }

        if (pAttr) pAttr->Release();
        if (pComp) pComp->Release();
        return S_OK;
    }

};

// ---------- 焦点 sink：切换到别的编辑框时重新挂 ----------
static void AttachToContext(ITfContext* ctx, const wchar_t* why);

class CFocusSink : public ITfThreadMgrEventSink {
    LONG _ref = 1;
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfThreadMgrEventSink)) {
            *ppv = static_cast<ITfThreadMgrEventSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&_ref); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&_ref);
        if (n == 0) delete this;
        return n;
    }

    STDMETHODIMP OnInitDocumentMgr(ITfDocumentMgr*) override { return S_OK; }
    STDMETHODIMP OnUninitDocumentMgr(ITfDocumentMgr*) override { return S_OK; }

    STDMETHODIMP OnSetFocus(ITfDocumentMgr* dimFocus, ITfDocumentMgr* dimPrev) override {
        Log(L"[OnSetFocus] new=%p prev=%p", (void*)dimFocus, (void*)dimPrev);
        if (!dimFocus) return S_OK;
        ITfContext* ctx = nullptr;
        if (SUCCEEDED(dimFocus->GetTop(&ctx)) && ctx) {
            AttachToContext(ctx, L"OnSetFocus");
            ctx->Release();
        }
        return S_OK;
    }
    STDMETHODIMP OnPushContext(ITfContext* pic) override {
        Log(L"[OnPushContext] ctx=%p", (void*)pic);
        return S_OK;
    }
    STDMETHODIMP OnPopContext(ITfContext* pic) override {
        Log(L"[OnPopContext] ctx=%p", (void*)pic);
        return S_OK;
    }
};

static CEditSink*  g_editSink  = nullptr;
static CFocusSink* g_focusSink = nullptr;

static void AttachToContext(ITfContext* ctx, const wchar_t* why) {
    if (!ctx) return;
    if (g_ctx == ctx) return;

    if (g_ctx) {
        ITfSource* oldSrc = nullptr;
        if (SUCCEEDED(g_ctx->QueryInterface(IID_ITfSource, (void**)&oldSrc)) && oldSrc) {
            if (g_cookieEdit != TF_INVALID_COOKIE)
                oldSrc->UnadviseSink(g_cookieEdit);
            oldSrc->Release();
        }
        g_ctx->Release();
        g_ctx = nullptr;
        g_cookieEdit = TF_INVALID_COOKIE;
    }

    ITfSource* src = nullptr;
    HRESULT hr = ctx->QueryInterface(IID_ITfSource, (void**)&src);
    Log(L"[Attach] why=%s ctx=%p QI(ITfSource) hr=0x%08X", why, (void*)ctx, (unsigned)hr);
    if (FAILED(hr) || !src) return;

    if (!g_editSink) g_editSink = new CEditSink();
    DWORD cookie = TF_INVALID_COOKIE;
    hr = src->AdviseSink(IID_ITfTextEditSink, static_cast<ITfTextEditSink*>(g_editSink), &cookie);
    LogHr(L"AdviseSink(TextEditSink)", hr);
    src->Release();
    if (SUCCEEDED(hr)) {
        g_ctx = ctx; ctx->AddRef();
        g_cookieEdit = cookie;
        Log(L"[Attach] OK cookie=%lu", (unsigned long)cookie);
    }
}

// ---------- 初始化（必须在目标 UI 线程执行） ----------
static void InitOnUIThread() {
    LogOpen();
    Log(L"[Init] on thread %lu (target tid %lu)", GetCurrentThreadId(), g_tid);

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    LogHr(L"CoInitializeEx", hrCo);

    HRESULT hr = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_ITfThreadMgr, (void**)&g_tm);
    LogHr(L"CoCreateInstance(TF_ThreadMgr)", hr);
    if (FAILED(hr) || !g_tm) { Log(L"[Init] 拿不到 ITfThreadMgr，终止"); return; }

    TfClientId cid = 0;
    HRESULT hrAct = g_tm->Activate(&cid);
    LogHr(L"TM.Activate", hrAct);
    Log(L"  clientId=%lu", (unsigned long)cid);

    // 1) 挂 thread manager 级 sink，跟踪焦点切换
    ITfSource* tmSrc = nullptr;
    hr = g_tm->QueryInterface(IID_ITfSource, (void**)&tmSrc);
    LogHr(L"TM.QueryInterface(ITfSource)", hr);
    if (SUCCEEDED(hr) && tmSrc) {
        if (!g_focusSink) g_focusSink = new CFocusSink();
        DWORD c = TF_INVALID_COOKIE;
        hr = tmSrc->AdviseSink(IID_ITfThreadMgrEventSink,
                               static_cast<ITfThreadMgrEventSink*>(g_focusSink), &c);
        LogHr(L"AdviseSink(ThreadMgrEventSink)", hr);
        if (SUCCEEDED(hr)) g_cookieFocus = c;
        tmSrc->Release();
    }

    // 2) 直接挂当前焦点 context
    ITfDocumentMgr* dm = nullptr;
    hr = g_tm->GetFocus(&dm);
    LogHr(L"TM.GetFocus", hr);
    if (SUCCEEDED(hr) && dm) {
        g_dm = dm;
        ITfContext* ctx = nullptr;
        if (SUCCEEDED(dm->GetTop(&ctx)) && ctx) {
            AttachToContext(ctx, L"Init");
            ctx->Release();
        } else {
            Log(L"[Init] GetTop 失败：当前没有编辑上下文（焦点不在输入框）");
        }
    }
    Log(L"[Init] 完成");
}

static LRESULT CALLBACK GetMsgProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && InterlockedCompareExchange(&g_inited, 1, 0) == 0) {
        InitOnUIThread();
        // 初始化完成，钩子使命结束
        if (g_hook) { UnhookWindowsHookEx(g_hook); g_hook = nullptr; }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

struct FindCtx { DWORD pid; HWND hwnd; };
static BOOL CALLBACK EnumProc(HWND h, LPARAM lp) {
    FindCtx* f = (FindCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == f->pid && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == nullptr) {
        wchar_t cls[128] = {0};
        GetClassNameW(h, cls, 128);
        if (wcscmp(cls, L"IME") != 0 && wcscmp(cls, L"MSCTFIME UI") != 0) {
            f->hwnd = h;
            return FALSE;
        }
    }
    return TRUE;
}

static DWORD WINAPI InitThread(LPVOID) {
    InitializeCriticalSection(&g_cs);
    g_csInit = true;
    Sleep(200);

    DWORD pid = GetCurrentProcessId();
    FindCtx f = { pid, nullptr };
    EnumWindows(EnumProc, (LPARAM)&f);
    if (!f.hwnd) { LogOpen(); Log(L"[Init] 找不到顶层窗口，无法定位 UI 线程"); return 0; }

    g_tid = GetWindowThreadProcessId(f.hwnd, nullptr);
    LogOpen();
    Log(L"[Init] target hwnd=%p tid=%lu", (void*)f.hwnd, g_tid);

    // 在目标 UI 线程装钩子，投递消息触发
    g_hook = SetWindowsHookExW(WH_GETMESSAGE, GetMsgProc, g_hmodSelf, g_tid);
    if (!g_hook) { Log(L"[Init] SetWindowsHookEx 失败 err=%lu", GetLastError()); return 0; }
    Log(L"[Init] hook installed, posting WM_NULL to trigger");

    for (int i = 0; i < 50 && InterlockedCompareExchange(&g_inited, 0, 0) == 0; i++) {
        PostMessageW(f.hwnd, WM_NULL, 0, 0);
        Sleep(100);
    }
    if (InterlockedCompareExchange(&g_inited, 0, 0) == 0)
        Log(L"[Init] 30 秒内钩子未被触发（目标线程可能没有消息循环）");
    return 0;
}

// ---------- 钩子入口（正式加载路径：SetWindowsHookEx 直接送进来） ----------
// WH_GETMESSAGE 的回调本身就在目标 UI 线程执行，所以这里不需要再套一层
// 线程钩子 + PostMessage —— 这是比"远程线程注入 + 二次挂钩"更干净的路径。
extern "C" __declspec(dllexport) LRESULT CALLBACK TypeStatHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && InterlockedCompareExchange(&g_inited, 1, 0) == 0) {
        InitOnUIThread();
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// 供加载器查询初始化状态（0=未初始化 1=已初始化）
extern "C" __declspec(dllexport) LONG TypeStatIsReady() {
    return InterlockedCompareExchange(&g_inited, 0, 0);
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hmodSelf = h;
        DisableThreadLibraryCalls(h);
        // 只为兼容旧的 injector 路径；正式钩子加载不会走到这里起线程。
        if (GetEnvironmentVariableW(L"TYPESTAT_SELFINJECT", nullptr, 0) > 0)
            CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
