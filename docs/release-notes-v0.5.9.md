# TypeStat v0.5.9（内测）

## 这一版修的是「TSF 根本没有这条路」

v0.5.8 的日志给出了明确答案：

```
17:35:04 [25284] init ok app=notepad.exe hr=0x00000000
17:35:24 [25284] attach fail app=notepad.exe reason=no-context after 41 tries
```

初始化成功，但连续 41 次（约 20 秒）拿不到任何 document manager。
这不是"挂载时机"的问题——**传统 Win32 编辑控件在纯键盘输入时压根不建立 TSF 上下文**。
它们通过 CUAS（Cicero Unaware Application Support）桥接，只有输入法真正介入时才临时建一个
document manager；英文直通输入全程与 TSF 无关。所以 `GetFocus` 恒为空，
`OnSetFocus` / `OnPushContext` 一次都不会来，`attach` 永远挂不上。

## 新增消息通道

已注入的 `WH_GETMESSAGE` 钩子本来就能看到目标线程队列里的每一条消息，
现在直接从消息里取字符，不再依赖 TSF：

| 消息 | 含义 | 处理 |
|---|---|---|
| `WM_CHAR` | `TranslateMessage(WM_KEYDOWN)` 生成，英文/数字直通 | 计 1 个字符 |
| `WM_IME_CHAR` | 输入法上屏 | 计 1 个字符 |

去重与过滤：

- `WM_IME_CHAR` 之后 120ms 内的**同值** `WM_CHAR` 是 `DefWindowProc` 的转换，跳过
- 退格（`0x08`）、ESC（`0x1B`）、DEL（`0x7F`）不上屏，不计
- 其余控制字符不计；`Tab`、回车计入（与 TSF 口径一致）
- 密码框：窗口类为 `Edit` / `RichEdit*` 且带 `ES_PASSWORD` 时跳过

## 两条通道怎么共存

| 场景 | 走哪条 |
|---|---|
| 记事本、旧版 Win32 程序 | 消息通道（TSF 无 context） |
| 浏览器、Office、Windows Terminal | TSF（消息通道自动让位） |
| TSF 初始化失败（MTA 线程） | 消息通道 |
| TSF 只桥接输入法上屏 | 静默 30 秒后消息通道接管 |

让位判据是**只升不降**的：TSF 一旦报过带字符的编辑事件，本次会话就整条交给它。
不能用"最近 N 毫秒"的时间窗——`WM_CHAR` 出现在字符插入**之前**，`OnEndEdit` 在插入**之后**，
时间窗永远慢一拍，Word 这类应用会把每个字符计两次。

代价是「TSF 应用停手 30 秒后的第一个字符」可能被两条通道各计一次，误差 1 个字符。

## 新的诊断行

`core.log` 里现在能一眼看出走了哪条通道：

| 日志 | 含义 |
|---|---|
| `msg key#1 app=... vk=0x41` | 钩子挂到了有消息的线程，且按键在（但没产生字符消息） |
| `msg#1 app=... via=wm_char ch=0x0041` | 消息通道开始计数 |
| `msg#1 app=... via=wm_ime_char ch=0x4F60` | 输入法上屏被消息通道接住 |
| `msg pwd-skip app=...` | 识别为密码框，已跳过 |
| `edit#1 app=... ranges=.. chars=..` | TSF 通道收到了编辑事件 |

如果某个应用**完全没有** `msg key#1`，说明钩子没挂到处理输入的那个线程；
如果有 `msg key#1` 但没有 `msg#1`，说明该应用自己消化了按键、不产生字符消息（多为 UWP/WinUI 应用）。

## 其他

- 事件格式、数据库结构、统计口径均未变，服务端无需迁移
- `--stats` 仍读 `%ProgramData%\TypeStat\events.dat`
- 应用图标自 0.5.8 起随包发布（9 档尺寸）
