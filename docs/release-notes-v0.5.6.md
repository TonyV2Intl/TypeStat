# TypeStat v0.5.6（内测版，未签名）

## 现象与根因

界面正常之后暴露出一个更早就存在的回归：**钩子挂上了，但一个字都不计**。

对比各版本包内的 `TypeStatCore.dll` 哈希可以确认，这个文件只在 **v0.5.1** 变过一次，v0.5.2–v0.5.5 与它完全相同：

| 版本 | TypeStatCore.dll SHA-256（前 16 位） |
|---|---|
| v0.5.0 | `0c62b1be8a5c88fb` |
| v0.5.1 | `7b1086001aaef5d6` |
| v0.5.2–v0.5.5 | `7b1086001aaef5d6`（未变） |

你在 v0.5.0 上确认过统计正常，之后一直在测界面，所以这个回归被界面问题盖住了。v0.5.1 对核心做了两处改动，都可能导致"静默不计数"：

**1. TSF 初始化改成线程定时器，但没有任何兜底**

```cpp
// v0.5.0：钩子里同步初始化
if (ts && ts->state == 0) InitOnUIThread(ts);

// v0.5.1：只挂一个 1ms 定时器
if (ts && ts->state == 0) {
    ts->state = 1;
    if (!SetTimer(nullptr, 0, 1, TSInitTimer))
        InitOnUIThread(ts);
}
```

`SetTimer` 成功只代表定时器排上了队，**不代表回调一定会被派发**。Chrome、Office 和不少 Electron 应用的消息泵是自己实现的，低优先级的 `WM_TIMER` 可能被长期饿死甚至吞掉；个别宿主还会清理"不属于自己"的定时器。一旦回调没来，`state` 就永远停在 `1`（初始化中），后续每次钩子回调都因为 `state != 0` 直接跳过——**挂钩是成功的，但 TSF 会话从未建立，所以一个字符都不会记**。这与"更新后统计没反应"的体感完全一致。

**2. 进程名缓冲区只有 12 字节**

```cpp
static char g_app[12];   // 最多 11 个字符 + 结束符
```

`WindowsTerminal.exe`（18 字符）会被截断成 `windowstermina`，和白名单里的 `windowsterminal.exe` 永远匹配不上；`TsSuppressed()` 于是把整个进程的事件全部丢弃。`Visual Studio Code.exe`、`WindowsTerminalPreview.exe`、`Notepad++.exe` 等长名字应用都有同样问题。这个 bug 从 v0.3 就在，只是之前测试用的是 Chrome / 记事本这类短名字。

## 修法

**初始化兜底**：定时器保留（正常情况下仍然是延迟初始化，避免卡住宿主 UI 线程），但下一次钩子回调时如果发现 `state` 还停在 `1` 且已超过 1 秒，就同步初始化。只要线程还在处理消息，钩子就会再次进来，统计不会永久失效。

```cpp
} else if (ts && ts->state == 1) {
    if (ts->initQueued && GetTickCount() - ts->initQueued >= 1000) {
        if (ts->timerId) { KillTimer(nullptr, ts->timerId); ts->timerId = 0; }
        InitOnUIThread(ts);
    }
}
```

**进程名缓冲区 12 → 64 字节**，白名单匹配用完整名字。事件记录仍是 40 字节定长格式（`app` 字段 12 字节），不改磁盘格式，旧数据继续可读。

**另外三处健壮性改动**：

- 加载器每 3 秒检查一次服务端进程，退出后 10 秒退避自动重启（原来只在启动时拉起一次，服务端因数据库/端口异常退出后就永久静默）；
- `LoadLibrary(TypeStatCore.dll)` 失败时重试 4 次（更新刚替换完文件时可能被杀软/索引器短暂占用）；
- 核心初始化成功/失败各写一行 `core.log`（每进程最多两行，不含任何输入内容），下次排查可以直接区分"没挂钩"和"TSF 没起来"：
  ```
  2026-12-09 00:20:11 [12345] init ok app=notepad.exe hr=0x00000000
  2026-12-09 00:20:11 [12345] init fail-mta app=foo.exe hr=0x80010106
  ```

## 升级后必须做的一件事

**已经注入到运行中进程里的旧 DLL 不会自动换新**——Windows 允许替换磁盘上的文件，但已加载的模块仍指向旧映像，直到宿主进程退出。所以更新完成后：

1. 关掉要统计的应用再重新打开（Chrome、编辑器、终端都算）；
2. 或者直接重启一次电脑，最省事；
3. 想快速验证，就新开一个记事本打几个字，看统计页的字符数有没有增加。

如果更新只重启了 TypeStat 自己而没重启宿主应用，看起来就会像"还是不行"。

## 验证情况

- 交叉编译无警告；包内 `TypeStatCore.dll` 与构建产物 SHA-256 一致（`86e4e6035afe64e4…`），确认不是旧文件；
- 新增字符串 `fail-mta` / `fail-activate` / `init %s app=%s` 已确认在包内二进制中；
- 初始化兜底、服务守护、加载重试都是本地逻辑，无法在 Linux 上跑真机验证；挂机宝恢复后建议按上面的三步复测。

## 升级

设置页点「检查更新 → 立即更新」，或手动下载覆盖安装（数据目录不动）。

- 安装包：`TypeStat-0.5.6-win64.zip`
- 大小：`1709180` 字节
- SHA-256：

```
7c84ffb946f4faa877cd379b011d7b6439b0f38a4f375a978e8248e962c2bd0e
```

- 发布页：https://github.com/TonyV2Intl/TypeStat/releases/tag/v0.5.6
