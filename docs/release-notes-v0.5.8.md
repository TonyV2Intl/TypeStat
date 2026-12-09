# TypeStat v0.5.8（内测版）

这一版只做一件事：把「core.log 里 init ok、但一个字都统计不到」这条链路查清楚，并把能确定的漏洞补上。

## 一、现象

- 0.5.0 统计正常；0.5.1 之后统计静默失效，界面数字不再增长。
- 0.5.6 / 0.5.7 的 core.log 里能看到 `init ok app=...`，说明 TSF 会话确实建起来了。
- 但 `events.dat` 没有新增记录，`--stats` 也一直是 0 条。

「TSF 起来了」和「能收到编辑事件」之间还差一层：**编辑 sink 必须挂在某个 `ITfContext` 上**。日志只证明了前一半。

## 二、根因（两处，都是真 bug）

### 1. 挂载 context 只有一次机会，失败后永远沉默

`InitOnUIThread()` 的原来写法：

```cpp
ITfDocumentMgr* dm = nullptr;
if (SUCCEEDED(ts->tm->GetFocus(&dm)) && dm) {
    if (SUCCEEDED(dm->GetTop(&ctx)) && ctx) AttachToContext(ts, ctx);
}
```

`GetFocus()` 在**窗口刚出现、文档焦点还没落到编辑框上**时返回空。而 TSF 的
`ITfThreadMgrEventSink::OnSetFocus` 只在「线程级焦点变化」时触发——0.4 的 PoC 报告
（`docs/04-PoC-TSF上屏捕获报告.md` §3.5）就记录过「焦点跟随：挂载成功，本次未触发」。

于是：初始化那一刻取不到焦点 → 挂不上 → 之后再也不尝试 → 这个进程永远零事件，
而 `init ok` 照样写进日志。

0.5.0 之所以看起来正常，是因为它每个进程挂 16 个窗口线程，总有一个线程在初始化时
恰好有焦点；0.5.1 把注入范围收紧到「可见顶层窗口线程，每进程最多 4 个」，
这个概率游戏就输了。

### 2. `--stats` 读错目录

DLL 把事件写到 `%ProgramData%\TypeStat\events.dat`，加载器却从**安装目录**读同名文件，
所以 `TypeStatLoader.exe --stats` 永远返回 0 条。排障时这条假数据会把人带偏。

## 三、改动

### Core（TypeStatCore.dll）

| 改动 | 说明 |
|---|---|
| 延迟挂载 | 初始化后 40ms 再取一次焦点并 `AdviseSink`，不在 TSF 回调栈上做 COM |
| 多 context | 每个线程最多同时挂 4 个 context（LRU 淘汰），不再只认第一个 |
| 推入即挂 | `OnPushContext` / `OnSetFocus` / `OnInitDocumentMgr` 都投递挂载请求——切标签页、开新面板后仍能继续计数 |
| 自动重试 | 一个 context 都没挂上时，按 500ms 退避重试，最多约 20 秒 |
| 诊断 | 新增 `attach ok` / `attach fail` / `edit#1` / `count#1` / `suppress` 五类日志行 |

### Loader

- 事件文件统一从数据目录读，`--stats` 恢复真实含义。
- `loader.log` 记录每次前台切换：`fg app=xxx.exe hook=0/1`，能直接看出某应用有没有被接管。
- 挂钩日志带上应用名：`pid=… app=… hooked N new thread(s)`。

## 四、日志怎么读

`%ProgramData%\TypeStat\core.log` 里每个宿主进程最多写这么几行（不含任何输入内容）：

| 日志行 | 含义 |
|---|---|
| `init ok app=chrome.exe` | TSF 会话建立成功（旧版只有这一行） |
| `attach ok app=… ctx=… cookie=…` | 编辑 sink 挂上了，**这一行出现就说明挂载链路通了** |
| `attach fail app=… hr=0x…` | 挂载失败，hr 是 TSF 返回码 |
| `edit#1 app=… ranges=… chars=… comp=… kbd=…` | 收到第一条编辑回调（会不会计数另说） |
| `count#1 app=… kind=1 chars=2` | 第一条真正记账的事件 |
| `suppress app=… reason=paused` | 已暂停，事件被主动丢弃 |
| `suppress app=… reason=not-in-whitelist` | DLL 认为本进程不在白名单（加载器与 DLL 名单不一致时会这样） |

对照表：

| 看到的日志 | 结论 |
|---|---|
| 只有 `init ok`，没有 `attach` | 还是挂不上 context，需要看 `attach fail` 的 hr |
| `attach ok` 但无 `edit#1` | sink 挂到了不接收编辑的 context（多半是挂错了文档） |
| `edit#1` 但无 `count#1`，且 `chars=0` | 编辑回调里读不到文本增量，问题在 `RangeLen`/`GetTextAndPropertyUpdates` |
| `count#1` 有，但界面不涨 | 问题在写盘之后：`events.dat` → 服务端入库 → 界面查询 |
| `suppress reason=not-in-whitelist` | 加载器挂钩了但 DLL 名单没有它，属于配置不一致 |

## 五、验证边界

这版仍没有真机验证（测试机连不上）。已经做的检查：

- 交叉编译零告警；四个 exe 的图标资源、PE 结构正常。
- 包内 `TypeStatCore.dll` 与构建产物逐字节一致，新日志字符串确认存在。
- 挂载逻辑按「定时器 → 取焦点 → AdviseSink」的顺序静态复核，避开了在 TSF 回调里做 COM。

如果这版仍不计数，core.log 会落在上表某一格里，把 `core.log` 和 `loader.log` 发我即可定位，不用再猜。
