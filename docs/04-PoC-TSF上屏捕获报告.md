# PoC 报告：TSF 能否捕获微软拼音的上屏事件

**问题**：当微软拼音是活动输入法时，进程内的 TSF 组件能否收到它产生的上屏（commit）事件？

**答案**：**能**。`ITfTextEditSink::OnEndEdit` 在记事本和 Chrome 里都收到了微软拼音的每一次编辑，包括最终上屏那一次，且上屏的字符数与实际落地文本完全一致。

**但同时测出三个必须知道的事实**：TSF 不区分「组合」与「上屏」；不排除密码框；英文直通字符同样触发。这三条决定了下一步的产品设计，不能当成实现细节。

---

## 一、挂接的角色

| 角色 | 接口 | 怎么挂 | 本次结果 |
|---|---|---|---|
| **主捕获点** | `ITfTextEditSink` | `ITfContext` → `QI(ITfSource)` → `AdviseSink` | 挂上，cookie=2，收到上屏事件 |
| **焦点跟随** | `ITfThreadMgrEventSink` | `ITfThreadMgr` → `QI(ITfSource)` → `AdviseSink` | 挂载成功，本次未触发（§3.5） |
| 文档管理器 | `ITfDocumentMgr` | `ITfThreadMgr::GetFocus` → `GetTop` | 已验证，能取到 context |

> 关键点：**`ITfThreadMgr` 是 per-thread 的**。必须在目标应用**自己的 UI 线程**上 `CoCreateInstance(CLSID_TF_ThreadMgr)`，才能拿到它正在用的那个 thread manager；在别的线程上创建只会得到一个没有焦点的空实例。这是整个 PoC 里最容易做错的一步。

### 1.1 挂接链路

![图 1 · 挂接链路](assets/03-poc-attach.svg)

PoC 的加载方式是「注入 + 钩子搬家」：`injector.exe` 用 `CreateRemoteThread + LoadLibraryW` 把 DLL 送进目标进程；DLL 在 `DllMain` 里起一个普通线程，该线程用 `SetWindowsHookExW(WH_GETMESSAGE, ..., 目标UI线程tid)` 安装线程级钩子，再 `PostMessage(WM_NULL)` 触发一次；钩子回调**运行在 UI 线程上**，在那里完成 TSF 初始化并 `AdviseSink`，随后立刻 `UnhookWindowsHookEx` 卸载钩子。

这只是为了把「能不能捕获」这个变量单独隔离出来的 PoC 手段，**不是最终加载方案**。

---

## 二、收到的事件内容

### 2.1 回调签名与实际取值

```cpp
STDMETHODIMP OnEndEdit(ITfContext* pic, TfEditCookie ec, ITfEditRecord* pRec)
```

| 参数 | 实测值 | 说明 |
|---|---|---|
| `pic` | 固定同一个指针（如 `0x1F77F9688D0`） | 同一编辑框内不变 |
| `ec` | 每次递增（如 `2525548554` → `...556`） | 只读编辑 cookie |
| `pRec` | 非空 | 用它取变更范围 |

### 2.2 从 `ITfEditRecord` 取变更范围

```cpp
BOOL selChanged = FALSE;
pRec->GetSelectionStatus(&selChanged);

IEnumTfRanges* pEnum = nullptr;
pRec->GetTextAndPropertyUpdates(TF_GTP_INCL_TEXT, nullptr, 0, &pEnum);
```

> **踩坑记录**：`dwFlags` 传 `0` 会直接返回 `E_INVALIDARG`。按文档，`0` 表示「只查属性变更」，此时 `prgProperties` 不能为 NULL 且 `cProperties` 必须大于 0。要拿文本变更必须传 `TF_GTP_INCL_TEXT`（= `0x1`）。第一版探针就是栽在这里，14 个事件全部 `enumHr=0x80070057`。

拿到枚举后逐个 `ITfRange::GetText(ec, ...)` 读长度。**读出来的字符只在栈上过一遍，立刻 `SecureZeroMemory`，只把长度和字符类别计数写日志。**

### 2.3 事件内容的真实形态

日志一行长这样（这是记事本里敲 `nihao` 的第一键）：

```text
[OnEndEdit] ctx=0x... ec=2525548554 selChanged=1 enumHr=0x00000000
  -> ranges=1 textRanges=1 chars=1 | ascii=1 cjk=0 other=0
```

- `ranges`：本次变更涉及几个 range
- `chars`：range 内字符数
- `ascii / cjk / other`：字符**类别计数**，不记录任何字符本身

---

## 三、实测结果

环境：Win11 22624.1680，微软拼音 `HKL=0x08040804`（非兼容模式），Session 1 真实桌面，远程驱动。

### 3.1 记事本：`nihao` → `你好`，`shijian` → `时间`

| # | chars | ascii | cjk | 判定 |
|---|---|---|---|---|
| 1 | 1 | 1 | 0 | 组合 `n` |
| 2 | 2 | 2 | 0 | 组合 `ni` |
| 3 | 4 | 4 | 0 | 组合 `ni'h`（自动插入音节分隔符） |
| 4 | 5 | 5 | 0 | 组合 `ni'ha` |
| 5 | 6 | 6 | 0 | 组合 `ni'hao` |
| **6** | **2** | **0** | **2** | **上屏 `你好`** |
| 7 | 1 | 1 | 0 | 组合 `s` |
| 8 | 2 | 2 | 0 | 组合 `sh` |
| 9 | 3 | 3 | 0 | 组合 `shi` |
| 10 | 5 | 5 | 0 | 组合 `shi'j` |
| 11 | 6 | 6 | 0 | 组合 `shi'ji` |
| 12 | 7 | 7 | 0 | 组合 `shi'jia` |
| 13 | 8 | 8 | 0 | 组合 `shi'jian` |
| **14** | **2** | **0** | **2** | **上屏 `时间`** |

对照记事本实际内容 `你好时间`（状态栏「行 1，列 5」，即 4 个字符 + 光标位），**上屏事件里的 `cjk=2` 与实际落地的 2 个汉字完全对应**。

注意第 3 行：`ni` 之后按 `h`，长度从 2 跳到 4，因为微软拼音自动插入了音节分隔符 `'`。这说明我们拿到的是**完整的组合缓冲区**，不是增量。

### 3.2 Chrome：同样命中

`textarea` 中敲同样内容，事件序列与记事本**逐条一致**（1→2→4→5→6→**2 CJK**，1→2→3→5→6→7→8→**2 CJK**），剪贴板回读 `你好`、`时间` 均正确。

差异只有一处：Chrome 在每次上屏后多一个 `ranges=0 chars=0` 的空事件（应为组合终止时的选区/状态同步）。**这说明不同应用的 TSF 实现会在细节上有出入，解析逻辑不能假设事件条数固定。**

### 3.3 英文直通字符：也触发

上屏完 `你好时间` 后切回英文模式，键入 `abc123`：

```text
6 个事件，每个 chars=1 ascii=1
```

记事本最终内容 `你好时间abc123`，与 6 次事件一一对应。

> **结论**：`OnEndEdit` 捕获的是**该 context 内所有文本变化**，不只是 IME 上屏。粘贴、程序化写入、英文直打都会进来。这既是能力（能统计全部输入），也是风险（不能无脑累加）。

### 3.4 密码框：照样触发（重要负面结论）

Chrome 页面放一个 `<input type="password">`，点进去直接键入 `abc123`：

```text
6 个字符 → 6 次 OnEndEdit，每次 chars=1 ascii=1
```

截图确认焦点确实在密码框（6 个圆点），事件确实产生了。

> **TSF 不会因为它是密码框就不给你事件。** 必须自己判断并跳过，否则「密码框不产生任何计数」这条验收直接失守。

### 3.5 关于 `OnSetFocus` 没触发

本次注入时机是在点进编辑框**之后**，`Init` 里直接 `GetFocus → GetTop` 就拿到了 context，随后全程没切换焦点，所以 `ITfThreadMgrEventSink::OnSetFocus` 一次都没回调。**这条路径本次未验证**，属于下一步要补的（切窗口、切标签页、切输入框）。

---

## 四、这三条实测对设计的直接影响

**① 组合期每次按键都触发，且 range 覆盖整个组合串**

无脑累加会把 `ni'hao` 的 6 个字符和 `你好` 的 2 个字符重复计入。
→ 只在「非组合态」的编辑里计数，或只取上屏那一次。

**② 密码框照常触发**

密码内容会被计数（虽然不含明文，但字数本身也是泄露）。
→ 计数前检查 `GUID_COMPARTMENT_KEYBOARD_DISABLED` 隔室（青简用的就是这条），或更保守的前置判定。

**③ 英文直打、粘贴也触发**

「字数」口径被放大。
→ 产品决策：只统计 IME 上屏，还是统计全部文本变化。

**上屏判定**目前用的是字符类别启发式（组合=ASCII、上屏=CJK），**不可靠**：用户完全可以上屏英文词（`hello` + 回车），也可以用全角标点。正式方案要用 TSF 自己的语义信号，两个候选：

1. `ITfContext::GetProperty(GUID_PROP_COMPOSING)` —— 属性值为非零表示该 range 仍在组合中；
2. `ITfRange::GetAttribute(ec, GUID_PROP_ATTRIBUTE, ...)` —— 取显示属性 atom，`TF_ATTR_INPUT`(0x10) 即组合文本。

两者都需要拿到 `GUID_PROP_COMPOSING` 的 GUID 常量（mingw 头文件只声明不定义，MSVC 的 `msctf.lib` 里有）。这是下一步第一件要解决的事。

---

## 五、如果捕获不到，备选路径与代价

本次捕获成功，此节仅作为风险备案。按可行性排序：

| 路径 | 做法 | 精度 | 代价 / 结论 |
|---|---|---|---|
| **A. TSF 进程内**（本次，已跑通） | 目标进程内挂 `ITfTextEditSink` | 字符级准确，含上屏 | 需要进程内加载器 |
| **B. 键盘钩子 + 候选窗** | 低级钩子记账 + 读候选窗判定 | 漏字、误判（选词回退、云候选） | 低；只能兜底 |
| **C. UIA 轮询编辑框** | 定时读 `ValuePattern` 做差分 | 漏字（轮询间隔）、拿不到光标 | 中；市面脚本的做法 |
| **D. ETW** | 订阅 IME provider | 事件粒度粗，无字符数 | 高（需提权、解析复杂）；不可行 |
| **E. 替换输入法** | 自研 TIP | 完全可控 | 违背「用微软拼音」前提 |

---

## 六、这个 PoC 证明了什么、没证明什么

**证明了**

1. 微软拼音的上屏动作会在 TSF 层产生 `OnEndEdit`，且能拿到「本次新增了几个字符」；
2. 记事本（WinUI3 / RichEditD2DPT）与 Chrome（Chromium TSFTextStore）两个目标应用行为一致；
3. 整个链路可以在 Session 1 真实桌面里被远程驱动复现。

**没证明**

1. **加载方式**——PoC 用的是远程线程注入。这是 D3 的核心，本次只是把「捕获」这个变量隔离出来，没有回答「正式版怎么把 TSF 客户端放进微软拼音的宿主进程」；
2. **上屏判定**——目前靠字符类别，不是语义判定；
3. **密码框排除**——已证明必须显式处理，但还没实现；
4. **焦点切换**——`OnSetFocus` 路径未触发过；
5. **空输入框**——本次注入时编辑框是空的，但「空文档下第一次输入」与「已有内容时插入」的事件形态未做对比。

---

## 七、复现方式

```bash
# 1. 上传（Linux 沙箱 → 挂机宝）
scp tsfprobe.dll injector.exe winbox:C:/ts/poc/
scp poc_run.ps1 winbox:C:/Windows/Temp/

# 2. 在 Session 1 里跑（sshd 在 Session 0，必须走交互式计划任务）
winrun ps 'schtasks /create /tn TypeStatPoc /it /f /sc once /st 23:59 /ru Administrator /rp <pwd> /tr "powershell -File C:\Windows\Temp\poc_run.ps1"'
winrun ps 'schtasks /run /tn TypeStatPoc'

# 3. 看事件日志（只含计数，不含字符）
winrun ps 'type C:\ProgramData\TypeStat\tsfprobe.log'
```

**证据文件**（挂机宝侧）

| 路径 | 内容 |
|---|---|
| `C:\ProgramData\TypeStat\tsfprobe.log` | 三次实测的完整事件序列，2460 字节，**无任何字符内容** |
| `C:\ts\poc\tsfprobe.dll` | 探针 DLL（402 KB） |
| `C:\ts\poc\injector.exe` | PoC 注入器（400 KB） |

---

## 八、需要你拍板的一件事

PoC 已通过，按约定该回到 D3。但现在多了一个此前没列出的选项，需要你选：

| 选项 | 含义 | 后果 |
|---|---|---|
| **D3-a** | 接受「注入仅作加载器，统计走 TSF」 | 能统计微软拼音；需要处理杀软/系统完整性对注入的态度 |
| **D3-b** | 不接受注入，改为自研 TIP | 零注入、零合规风险；但用户必须切换到我们的输入法，不是「给微软拼音做统计」 |
| **D3-c** | 接受注入，但只在用户显式开启统计时注入，且进程退出即卸载 | 折中；默认关闭时零存在感 |

无论选哪个，**上屏判定与密码框排除都要先做**——这两件事与加载器无关，可以立即开工。
