# TypeStat v0.5.0（内测版）

> 发布日期：2026-12-07 · 未签名 · 仅 Windows x64
> 这个版本的重点是**让升级这件事不再需要手动重装**。

TypeStat 是一个只统计「打了多少字」的小工具。采集走 TSF，在输入法上屏的那一刻记一个字符数；不保存任何输入内容，只把计数写进本机 SQLite。

## 这个版本有什么

**核心统计**（与 v0.4 相同）

- 今日 / 昨日 / 累计字数，按应用拆分
- 历史视图：今日、近 7 天、近 30 天、全部，可看单个应用每天的趋势
- 白名单统计，默认 Chrome / Edge / 记事本 / Word
- 密码框排除；托盘菜单：查看统计、暂停 / 恢复、添加当前应用、退出
- 深色模式、窗口位置记忆、图表悬停与自适应

**v0.5 新增**

- **应用内自动更新**：设置页「软件更新」卡片可以检查、下载、安装新版，装完自动重启；默认启动 6 秒后静默检查一次，24 小时内不重复。
- **网络代理**：设置页可填 HTTP 代理（如 `127.0.0.1:7890`），检查更新与下载都走该代理。
- **断网兜底**：更新服务器不可达时弹窗提示，并可直接打开发布页手动下载；统计功能不受影响。
- **新应用三模式**：`auto`（所有应用自动统计）/ `notify`（新应用提醒）/ `off`（只统计名单），设置页分段切换。
- **开机自启开关**：不必重跑安装脚本，设置页直接开关（写 HKCU Run 或计划任务）。
- **数据保留期自定义**：不再固定 365 天，设置页可选档位。
- **修复**：从资源管理器启动时闪出控制台窗口；托盘图标在登录自启 / 资源管理器重启后丢失；托盘左键改为直接打开统计窗口。

## 自动更新怎么工作

三段，每段都有兜底。设计前提是：**只依赖 GitHub，不引入对象存储或自建服务器**。

| 段 | 做法 | 失败怎么办 |
|---|---|---|
| 检查版本 | 读仓库根目录 `latest.json`（`version` / `download_url` / `changelog` / `sha256` / `size`） | jsDelivr → raw.githubusercontent → ghproxy 镜像，三条通道依次试；**不访问 `api.github.com`**，避免被墙 |
| 下载安装包 | 优先直连 `github.com/.../releases/download/...` | 5 秒无响应或中途断流，自动在 URL 前拼 `ghproxy.com` / `gh-proxy.com` / `ghfast.top` 重试；每个包都校验 `size` + SHA-256，不通过继续换下一个 |
| 替换重启 | 主程序启动 `TypeStatUpdater.exe` 后立即退出 | updater 等旧进程退出，`MoveFileEx` 先重命名旧文件、再把新文件改名；任一步失败整批回滚，旧版本照常可用 |

几个实现细节，方便排查：

- **不杀宿主进程**。`TypeStatCore.dll` 被 Chrome / Word / 记事本加载时，Windows 不允许删除但允许重命名，所以磁盘文件能换新；已加载旧 DLL 的进程继续跑旧代码，重启宿主后生效。
- **更新包是整包 zip**，updater 内置 miniz 解压，按固定清单写入 5 个文件，不执行包里的任何脚本。
- **统计数据不参与替换**。`C:\ProgramData\TypeStat` 原样保留，新 Server 按 `ingest_offset` 续读 `events.dat`，不会重复入库。
- **装到 `C:\Program Files` 时**，写程序目录需要管理员，updater 会回滚并提示，这种装法建议继续用 `install.ps1` 手动升级。

## 安装

下载 `TypeStat-0.5.0-win64.zip`，解压到任意目录：

```powershell
powershell -ExecutionPolicy Bypass -File install.ps1 -AutoStart
```

- `-AutoStart` 开机自启；不想要可以去掉
- 管理员程序也要统计：管理员 PowerShell 执行 `install.ps1 -AutoStartElevated`
- 自定义目录：加 `-InstallDir "D:\Apps\TypeStat"`
- 安装完自动自检，托盘出现图标即成功

**从 v0.4 升级**：直接覆盖安装即可，也可以在旧版设置页点「检查更新」走应用内更新。数据库结构兼容，无需迁移。

## 卸载

```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```

默认保留 `C:\ProgramData\TypeStat` 的统计数据；连数据一起删加 `-PurgeData`。

## ⚠️ 未签名警告

本版本的 5 个二进制**都没有 Authenticode 签名**，`Get-AuthenticodeSignature` 结果为 `NotSigned`。

- **SmartScreen**：首次运行可能提示「Windows 已保护你的电脑」，点「更多信息 → 仍要运行」。
- **SAC 强制模式会直接拦截**：Windows 11 智能应用控制在「开启」状态下，对云端无法确信安全且无有效签名的程序一律拦截，这是 SAC 的设计行为，不是本工具的缺陷。
- 遇到拦截只能关闭 SAC：`Windows 安全中心 → 应用和浏览器控制 → 智能应用控制 → 关闭`。SAC 没有针对单个应用的放行例外。

关闭 SAC 前必须知道：

1. 「评估模式」不拦截任何程序，但它只在全新安装的 Windows 11 上自动经历一次，**不是可以手动进入的开关**；
2. 一旦转为「开启」或被手动「关闭」，**旧版本 Windows 无法退回评估模式**，只能重置或重装；
3. **24H2（26100.8116 及以上）** 已支持在安全中心直接重新开启，不受第 2 条限制。

测试证书只能消除「未知发布者」，不能绕过 SAC；发布包不使用测试证书签名。

## 隐私声明

**只存计数，不存文本。**

- 记录：时间桶、进程名（如 `chrome.exe`）、事件类型（上屏 / 直通 / 粘贴 / 取消 / 密码框跳过）、字符数
- 不记录：字符内容、按键序列、剪贴板、窗口标题、输入法词库、屏幕截图
- 数据位置：`C:\ProgramData\TypeStat`（`events.dat` / `stats.db` / `server.json`），卸载默认保留

**唯一的对外请求是检查更新**：读取 `latest.json`、下载新版 zip。请求不带统计数据、不带机器标识；聚合服务仍然只监听 `127.0.0.1`。关闭「启动时自动检查」后，不点检查就完全不出网。

## 已知限制

以下 4 条是 v0.5 新增的更新相关限制，其余与 v0.4 相同：

1. **只支持 HTTP 代理**：填 SOCKS 端口会连不上，用 Clash / v2ray 的 HTTP 端口（通常 7890）。
2. **jsDelivr 有缓存**：发版后最长约 12 小时才通过 jsDelivr 看到新清单；手动检查会继续尝试 raw 与镜像通道。
3. **Program Files 安装需提权**：无写权限时更新会回滚，改用 `install.ps1` 手动升级。
4. **旧 DLL 留在宿主内**：磁盘已是新版，但已打开的 Chrome / Word 继续用旧代码，重启宿主后生效。

其余限制（仅 64 位宿主、粘贴不计、依赖 IME 行为、加载器权限须 ≥ 宿主、单用户单会话、杀软未送测、正式版 Win11 未验证）详见 [`docs/known-limitations.md`](https://github.com/TonyV2Intl/TypeStat/blob/main/docs/known-limitations.md)。

## 包内容

```
TypeStat-0.5.0-win64/
  README.txt              安装与常见问题
  LICENSE                 MIT
  install.ps1             安装 / 升级
  uninstall.ps1           卸载
  verify.ps1              自检
  payload/
    TypeStatLoader.exe
    TypeStatServer.exe
    TypeStatUI.exe
    TypeStatCore.dll
    TypeStatUpdater.exe   新增：替换文件并重启
    config.ini
```

不包含测试脚本、测试证书、`events.dat` / `stats.db` / `server.json` 等运行时数据，也不包含 PDB 符号。

自动更新下载的就是这个 zip，所以手动下载与自动更新拿到的内容完全一致。

## 校验

`TypeStat-0.5.0-win64.zip` SHA-256：

```
e49d2c1b7db25865eaa9f7c3eb38b1251d1ecd35f8d7a6911472344a5c28783e
```

大小：`1699046` 字节

Payload 内五个二进制的 SHA-256：

| 文件 | SHA-256 |
|---|---|
| `TypeStatLoader.exe` | `af83e2c06008503615ec9d9dec5d3250184d66a38f40fa65d136601005b44569` |
| `TypeStatServer.exe` | `79a2b05e10e04a7350fa5613e331927e981050346c4bd8845bbb4000f16f8a67` |
| `TypeStatUI.exe` | `44e538f964f3197309d34de5ad0e25062850a081ad6c419021852f6c20d869b1` |
| `TypeStatCore.dll` | `0c62b1be8a5c88fb973578156c22e880acfa547e5aec8778636f71750ca5a7e3` |
| `TypeStatUpdater.exe` | `2bde7bdda44749d7c898b67624a2e0332714762ba979f8de369f08cf7a4e7220` |

`TypeStatCore.dll` 与 v0.4.0 完全一致（本轮没有改采集逻辑）。

## 版本号在哪看

- 界面状态栏与关于信息：`0.5.0`
- `http://127.0.0.1:<端口>/` 首页：`TypeStat server 0.5.0`
- `C:\ProgramData\TypeStat\server.json`：`"version": "0.5.0"`
