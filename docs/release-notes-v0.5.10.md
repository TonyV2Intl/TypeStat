# TypeStat v0.5.10（内测）

## 这版修的是 0.5.9 的重复计数

0.5.9 的消息通道在真机上跑通了，但第一次测试的账对不上：实际输入 48 个字符，统计到 49。

```
23:35:56 [7548] attach ok app=notepad.exe ctx=... cookie=2 slot=0
23:36:00 [7548] msg key#1 app=notepad.exe vk=0x48
23:36:00 [7548] msg#1 app=notepad.exe via=wm_char ch=0x0068
23:36:00 [7548] count#1 app=notepad.exe kind=2 chars=1
23:36:00 [7548] edit#1 app=notepad.exe ranges=1 chars=1 comp=-1 kbd=0
```

`msg#1` 和 `edit#1` 落在同一毫秒——第一个字符被两条通道各记了一次。

根因是时序：`WM_CHAR` 在字符真正插入**之前**就被钩子看到，`OnEndEdit` 在插入**之后**才触发。
先试过「刚挂上 context 的 2 秒内先信 TSF」，但用户什么时候开始打字不可预测，测试里 4 秒后才打字，照样双计。

## 改法：200ms 待确认队列

消息通道的字符不再立刻落盘：

1. `WM_CHAR` / `WM_IME_CHAR` 到来，只累加一个计数，同时记下当时的 TSF 时间戳
2. 200ms 后统一结算
3. 结算时对比 TSF 时间戳：
   - 变了 → 这批字符 TSF 已经计过，整批丢弃
   - 没变 → TSF 在这个应用里读不到字符，由消息通道补上

TSF 的 `OnEndEdit` 与字符插入同步，与 `WM_CHAR` 相差不到 10ms，200ms 足够覆盖。

顺带的好处：连续输入会被合并成一批写入。48 个字符原本要写 48 条事件，现在只写 3 条，
`events.dat` 的写入次数降到原来的 1/16。

## 真机验证（Windows 11 22631，商店版记事本 11.2112）

| 场景 | 输入 | 统计 | 事件数 |
|---|---|---|---|
| TSF 正常（两层通道都在） | 48 | **48** | 4 |
| 强制跳过 TSF，只走消息通道 | 48 | **48** | 4 |

第二行是用 `TYPESTAT_NO_TSF=1` 复现你机器上的 `attach fail reason=no-context`：
TSF 完全不建，`init skip-tsf` 后仅靠 `WM_CHAR` 统计，结果一致。

两种模式下的 `core.log`：

```
# TSF 能用
init ok app=notepad.exe
attach ok app=notepad.exe ctx=...
msg#1 app=notepad.exe via=wm_char ch=0x0068
edit#1 app=notepad.exe ranges=1 chars=1 comp=-1 kbd=0
count#1 app=notepad.exe kind=2 chars=1        # 这批被 TSF 计过，消息通道丢弃

# TSF 用不了（你的场景）
init skip-tsf app=notepad.exe
msg key#1 app=notepad.exe vk=0x48
msg#1 app=notepad.exe via=wm_char ch=0x0068
count#1 app=notepad.exe kind=2 chars=11       # 消息通道自己结算
```

## 其它

- 新增 `TYPESTAT_NO_TSF=1` 环境变量（仅用于排障，普通使用不需要）
- 事件格式、数据库、统计口径未变
- 密码框（Edit/RichEdit + `ES_PASSWORD`）在消息通道里同样跳过
