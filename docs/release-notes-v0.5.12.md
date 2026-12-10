# TypeStat v0.5.12（内测）

## 本版修什么

**找到记事本零统计的真正原因了：不是挂载时机，是 TSF 会话被提前激活。**

同一台机器、同一个版本，两条相邻的日志：

```
18:59:06 [4684] init ok app=notepad.exe cls=RichEditD2DPT
18:59:06 [4684] attach ok ... cookie=2 slot=0
18:59:10 [4684] count#1 app=notepad.exe kind=2 chars=1

19:06:39 [3148] init ok app=notepad.exe cls=Notepad
19:06:39 [3148] attach miss app=notepad.exe why=init hr=0x00000001
19:06:59 [3148] attach fail ... reason=no-context after 41 tries cls=RichEditD2DPT
```

`hr=0x00000001` 是 `S_FALSE`，不是失败，是"这个线程上没有文档管理器"。

区别只在初始化那一刻焦点在哪。0.5.1 之后，初始化一律无条件调用
`ITfThreadMgr::Activate`。如果这一刻窗口刚创建、焦点还在主窗口上、编辑区还没
建出文档管理器，TSF 就把这个线程判定成"没有文本输入目标"，此后即使焦点进了
`RichEditD2DPT`，宿主也不会再建 document manager，`GetFocus` 永远返回 `S_FALSE`。
RichEdit / Word / 浏览器本来都是自己 `Activate`、自己建 dm 的，我们抢先激活
反而把它们顶掉了——所以 Word 一直好，记事本时好时坏。

这也解释了为什么 0.5.1 改"把初始化挪到定时器"之后问题反而更常见：定时器让初始化
更容易落在"焦点还没进编辑区"的那一小段窗口里。

## 怎么改的

初始化不再无条件激活，改成**先探测、再激活**：

1. 用 `ITfThreadMgr::EnumDocumentMgrs`（只读，无副作用）查这个线程有没有文档管理器；
2. 有 → 才 `Activate`，然后 `GetFocus → GetTop → AdviseSink` 挂载；
3. 没有 → **完全不激活**，保持安静，每 300ms 再看一次（最多 30 秒），
   同时用户一按键就立刻就地再试（限频 300ms）；
4. 如果这次是我们激活的、但 `GetFocus` 仍然为空，**立即 `Deactivate` 撤回**，
   把线程还给宿主，绝不留下"空会话"。

轮询和按键两条路都不再抢跑，宿主愿意什么时候建文档管理器都行。

## 诊断

`init` 行新增 `dm=0/1`，直接标出初始化那一刻线程里有没有文档管理器：

```
init ok app=notepad.exe cls=Notepad hr=0x00000000 dm=0
```

`dm=1` 说明当场就能挂上；`dm=0` 说明本版会等宿主建好再挂。若统计仍为 0，
这一位就能区分"宿主始终没建 dm"和"建了但我们没挂上"。

## 验证

真机 Windows 11 22631 / 新版记事本（`RichEditD2DPT`）：

| 场景 | 输入 | 统计 |
| --- | --- | --- |
| 打开后等 8 秒再打字 | 11 | 11 |
| 连开连关 3 轮，每轮 6 字 | 18 | 18 |
| 打开 0.5 秒内立刻打字 | 11 | 11 |
| 探针程序：主窗口先初始化、4 秒后才建 RichEdit | 8 | 8 |

探针这一项是关键：它让 `init` 发生在 `cls=TsTestWnd`（此时线程里没有编辑控件），
4 秒后 RichEdit 才创建并获得焦点，本版照样 `attach ok` 并精确计到 8 个字符。
旧版在同一探针上会因为主窗口自己也有 CUAS 文档管理器而"碰巧成功"，
所以真正的判据是 `dm=` 这一位。

## 装完后怎么看

在记事本里打几个字，`core.log` 里应该看到：

```
init ok app=notepad.exe cls=... dm=1
attach ok app=notepad.exe ctx=...
count#1 ...
```

如果只有 `init ok ... dm=0`，之后既没有 `attach ok` 也没有 `count#1`，
说明这个应用的宿主从头到尾没建文档管理器（典型是纯自绘的 WinUI 输入框），
把 `core.log` 发我，需要另走一条输入通道。

## 校验

- 包大小：1,872,871 字节
- SHA-256：`e33c1dce5992f74b341badbd9d91ffbcfe86ac8c03d12f446db63a5b6f3f567b`
