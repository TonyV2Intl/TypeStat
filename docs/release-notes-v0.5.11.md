# TypeStat v0.5.11（内测）

## 本版修什么

**记事本这类应用在 0.5.8 之后统计归零。**

在 0.5.7 及更早，TSF 的编辑 sink 是在初始化结束的那一刻同步挂到焦点上下文上的。
0.5.8 为了修"初始化时还没有焦点"的时序问题，把挂载整体挪到了 40ms 之后的定时器里，
之后再按 500ms 退避重试。对记事本这类窗口，这个改动恰好错过了唯一的窗口期：它的
文档管理器只在初始化那一刻存在，定时器回调跑到消息循环空闲时刻时，`GetFocus` 已经
是空的。于是出现"init ok，然后连续 41 次 no-context，一条统计都没有"。

0.5.11 把两个时机都补回来：

1. 初始化一结束就**同步**取一次焦点并挂载（0.5.7 的行为），取不到再交给重试定时器；
2. 收到 `WM_KEYDOWN` / `WM_CHAR` 时如果还没挂上，**就地再试一次**（限频 500ms）。
   用户开始打字的那一刻，文档焦点往往刚刚建立，这是定时器永远踩不准的点。

## 还改了什么

- **补挂输入线程**：对只有单个窗口线程的进程（记事本、计算器这类），加载器额外挂最多
  3 个线程。部分 WinUI 3 / UWP 应用把文本输入放在独立的输入站点上，窗口线程 `init ok`
  但 `GetFocus` 永远为空、`WM_CHAR` 也不来，只挂窗口线程会两头落空。
- **诊断更细**：
  - `init` 行带 `cls=`（焦点窗口类名），可直接区分经典记事本（`Notepad` /
    `RichEditD2DPT`）和 WinUI 3（`WinUIDesktopWin32WindowClass` 等）
  - `attach miss app=... why=init|key|char hr=... cls=...`：挂载失败时记录 HRESULT
  - `attach fail ... my_tid=.. fg_pid=.. fg_tid=..`：直接看出输入是否在另一个线程
  - `focus null`：TSF 焦点事件来了但携带空文档管理器
  - `loader.log` 记录挂钩时的窗口类名与补挂线程数

## 验证

真机（Windows 11 22631，经典记事本，RichEditD2DPT）：输入 48 个字符，统计 48，
`attach ok` + `edit#1` + `count#1` 齐全，无重复计数。补挂的 3 个线程里有 1 个是 MTA，
按设计走 `init fail-mta` 后静默退出，不影响主通道。

## 装完后怎么看

在记事本里打几个字，`core.log` 应出现 `init ok app=notepad.exe cls=...`。若统计仍为 0：

- 只有 `attach fail ... reason=no-context`、没有 `msg key#1`：输入既不经过被挂的线程、
  也没有 TSF 上下文，把 `core.log` 和 `loader.log` 一起发我，`cls=` 和 `fg_tid=`
  能直接定位是不是 WinUI 3 的独立输入线程
- 有 `msg key#1` 但没有 `msg#1`：按键到了、字符消息没有，属于应用自己消化输入
- 有 `attach ok` 但没有 `edit#1`：挂到了不接收编辑的上下文

## 校验

- 包大小：1,872,648 字节
- SHA-256：`31028f1f3f25763bf077d3b7d9dc8131a3acc7964fe9666011790f7b619de75e`
