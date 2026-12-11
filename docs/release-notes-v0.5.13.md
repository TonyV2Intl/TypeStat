# TypeStat 0.5.13

## 修了什么

记事本（Windows 11 新版，Microsoft.WindowsNotepad 11.x）一直零统计，原因是**钩子挂错了线程**。

真机同一天的日志对照：

```
23:58:04 [436]  init ok cls=RichEditD2DPT dm=1 → attach ok → count#1 chars=1   ← 成功
17:32:56 [13432] init ok cls=Notepad       dm=1 → attach miss hr=0x00000001  ← 失败
```

失败那次，钩子挂在主窗口线程上：那个线程的 TSF 里 document manager 是有的（`dm=1`），但 `GetFocus` 恒为 `S_FALSE`——焦点从来不在它上面，重试 101 次也挂不上。成功那次挂在 `RichEditD2DPT` 线程上，一次就中。

### 1. 钩子跟随真正的键盘焦点线程

- `GetGUIThreadInfo` 问出前台线程此刻真正持有键盘焦点的 HWND，挂它的线程（`why=focus`）；
- 全局监听 `EVENT_OBJECT_FOCUS`，焦点一落进编辑控件就挂钩子（`why=focus-ev`）；
- `EnumChildWindows` 递归收集子窗口线程——新版记事本的编辑区是主窗口的子窗口；
- 单进程钩子上限 4 → 8，`SetWindowsHookEx` 用 `PostThreadMessage` 立即唤醒目标线程；
- 前台处理去重键从「窗口」改成「窗口 + 焦点窗口」，焦点在窗口内部换线程也会重新处理。

### 2. TSF 挂载兜底

`dm` 存在但 `GetFocus` 返回 `S_FALSE` 时，不再空等：直接枚举所有文档管理器，把每个 dm 的 top context 都 `AdviseSink`。sink 在非焦点 dm 上同样有效，一旦它被 `SetFocus`，编辑事件立刻进来。

`attach` 日志新增 `via=dm-enum` 与 `dmN=`，能直接看出走了哪条路。

## 真机验证

同一台 Windows 11 22631、同一版本记事本：

| 场景 | 输入 | 统计 |
| --- | --- | --- |
| 打开后立即打字 | 10 | 10 |
| 连开连关 3 轮（每轮打开就打） | 18 | 18 |
| 打开后空闲 10 秒再打字 | 9 | 9 |

每一轮的日志都是 `init ok cls=RichEditD2DPT dm=1 → attach ok → edit#1 → count#1`。

## 已知边界

打开窗口后 150ms 内立刻连打 3 个字符这种极端场景，第一个字符偶尔会落在 TSF context 建立之前（走消息通道），而 200ms 待确认队列会把它当作重复丢掉。正常打字节奏（哪怕一秒两个字）不受影响。下一版会把待确认队列从"整批丢弃"改成"按 TSF 实计数差额补足"。
