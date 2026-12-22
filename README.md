# TypeStat

> 一个只统计「打了多少字」的 Windows 小工具。不记录输入内容，只记数字。
>
> 当前版本 **v0.6.0（内测，未签名）**。SAC 强制模式会拦截，安装前请先看[未签名与 SAC](#未签名与-sac)。
> 本版更新见 [`docs/release-notes-v0.6.0.md`](docs/release-notes-v0.6.0.md)。

采集走 TSF（Text Services Framework），在输入法把文字送进编辑框的那一刻记一个字符数。
事件按 40 字节定长追加到本地文件，由单独的聚合进程入库（SQLite），界面只读本机 HTTP 接口。

---

## 功能简介

| 能力 | 说明 |
|---|---|
| 字数统计 | 今日 / 昨日 / 累计，按应用拆分 |
| 历史视图 | 今日 / 近 7 天 / 近 30 天 / 全部；点应用可看每天趋势 |
| 趋势图 | 数据点 ≤ 16 天用柱状图，> 16 天自动转折线；悬停显示「某月某日：N 字」 |
| 外观 | 跟随系统浅色 / 深色，切换即时生效；窗口位置与大小记忆（会校验是否在当前屏幕内） |
| 白名单 | 默认 Chrome / Edge / 记事本 / Word，托盘菜单可添加当前应用 |
| 设置页 | 白名单管理、新应用处理模式、数据保留期、开机自启、暂停 / 恢复、网络代理、软件更新，全部走本机 HTTP 接口（带 token） |
| 密码框排除 | Chrome / Edge 可识别键盘禁用状态并跳过；Word 密码框收不到事件 |
| 自动更新 | 设置页「网络设置」可选镜像源（默认 gh-proxy）；清单多通道取最高版本，安装包校验 SHA-256 后由独立 updater 原子替换并重启 |
| 部署 | 静默安装、自检、卸载脚本，支持开机自启（普通权限或计划任务） |

界面为原生 Win32 + Direct2D / DirectWrite 自绘（`--gdi` 可回退旧 GDI+ 路径），已适配 Per-Monitor V2 高 DPI。

---

## 隐私声明

这是这个工具唯一值得强调的部分。

**记录什么**

- 时间桶（按小时）
- 进程名（`chrome.exe` 这种，不含窗口标题）
- 事件类型（上屏 / 直通 / 粘贴 / 取消 / 密码框跳过）
- 字符数

**不记录什么**

- 不保存任何字符内容、按键序列、剪贴板
- 不读窗口标题、不读输入法词库、不截屏
- 统计不联网：聚合服务只监听 `127.0.0.1` 的随机端口，不上传任何统计数据
- 唯一的外网请求是检查更新：读取 jsDelivr / GitHub 上的 `latest.json`、下载安装包；请求只带 User-Agent，不带机器码、账号或统计结果。可在设置页关闭"启动时自动检查"。

**密码框**

识别到键盘禁用 compartment 时直接跳过，不计数。Word 的密码对话框更彻底——
系统在密码上下文里直接关掉了 TSF 输入通道，按键根本进不了统计链路。

**数据在哪**

`C:\ProgramData\TypeStat`：`events.dat`（定长事件）、`stats.db`（聚合库）、`server.json`（本机端口与令牌）。
卸载默认保留这份数据，要一起删加 `-PurgeData`。

---

## 已知限制

1. **只支持 64 位宿主进程**。32 位程序打字不计，这是加载方式的硬约束。
2. **粘贴不计入打字量**。只统计输入法上屏与键盘直通；粘贴单独记为 `bulk`，接口里能看到，但不进主数字。单字符粘贴在事件层无法与按键区分，会算 1 字。
3. **依赖输入法行为**。目前只对微软拼音做过逐字对账；换输入法（尤其是五笔、双拼、第三方输入法）后组合时序可能不同，需要重新核对。
4. **加载器权限必须 ≥ 宿主**。用管理员权限跑的 Word / Chrome 不会被统计，除非加载器也以管理员启动（`install.ps1 -AutoStartElevated`）。
5. **单用户单会话**。两个账号同时登录会各起一个聚合进程、共用一份数据库，可能重复计数。
6. **默认只统计白名单里的程序**（`notify` 模式）。名单可在 `config.ini` 或设置页增删；改成 `auto` 则所有应用都统计，`off` 则只统计名单。
7. **未签名**。首次运行会触发 SmartScreen 提示；SAC 强制模式下会被直接拦截，处理办法见下一节。
8. **DLL 会驻留在宿主进程里**，直到宿主退出。正常 `--stop` 会让它随钩子卸载，加载器被强杀时才会残留。
9. **正式版 Windows 11 验证未完成**。目前只在 22624.1680（Insider Beta）上测过，23H2 / 24H2 正式版待补。
10. **自动更新只支持 HTTP 代理**（`host:port`）。WinHTTP 不支持 SOCKS，填 SOCKS 地址会被设置页拒绝。
11. **jsDelivr 的 `@main` 有缓存**，发布后最长约 12 小时才全网可见；检查失败时会自动回落到 GitHub raw。
12. **已注入的 `TypeStatCore.dll` 要等宿主进程重启才换新**。EXE 与磁盘上的 DLL 立即更新，已打开的 Chrome / Word 继续用内存里的旧 DLL，不影响计数，重启宿主后生效。
13. **装到 `Program Files` 需要管理员权限才能自动更新**；默认安装目录在当前用户目录，不需要提权。

完整清单（含证据边界与验证覆盖）见 [`docs/known-limitations.md`](docs/known-limitations.md)。

---

## 未签名与 SAC

本工具**未签名**。五个二进制（Loader / Server / UI / Core.dll / Updater.exe）都没有 Authenticode 签名，可以用 `Get-AuthenticodeSignature` 验证，结果是 `NotSigned`。

**Windows 11 SAC（智能应用控制）强制模式会拦截未签名程序**，这是 SAC 的设计行为，不是本工具的缺陷。如遇拦截：

```
Windows 安全中心 → 应用和浏览器控制 → 智能应用控制 → 关闭
```

关闭后统计功能完全正常——计数、入库、界面都不依赖签名。

有三点必须提前知道，避免以为可以随时切回来：

1. SAC 的「评估模式」不拦截任何程序，但它只在全新安装的 Windows 11 上自动经历一次，**不是可以手动进入的开关**；
2. 一旦 SAC 从评估转为「开启」或被手动「关闭」，**旧版本 Windows 无法退回评估模式**，要恢复只能重置或重装；
3. 较新的 **24H2（26100.8116 及以上）** 已支持在安全中心直接重新开启，不受第 2 条限制。

SAC 没有针对单个应用的放行例外，所以「关掉」是唯一可行的用户侧操作。SmartScreen 的「更多信息 → 仍要运行」只适用于普通拦截，绕不过 SAC。

正式证书采购无限期推迟，触发条件与测试证书的定位见 [`docs/known-limitations.md`](docs/known-limitations.md#1-代码签名与-sac)。

---

## 自动更新

更新分三段，任何一段失败都不会破坏已安装版本：

1. **检查**：读仓库根目录的 `latest.json`（`version` / `download_url` / `changelog` / `sha256` / `size`），
   不访问 `api.github.com`。默认顺序是 `gh-proxy → ghfast → ghproxy.net → gh.llkk → gitmirror →
   jsDelivr → GitHub 直连`，所有成功的通道里取版本最高的一条（某个镜像缓存旧清单不会误报"已是最新"）。
2. **下载**：从所选镜像源开始（默认 `gh-proxy`），连不上、8 秒没有数据或中途断流就换下一个，
   GitHub 直连作为最后的兜底。每次下载完立即比 `size` 与 SHA-256，不一致就删掉重来。
3. **替换**：UI 启动 `TypeStatUpdater.exe` 后立即退出；updater 等 Loader / Server / UI 全部退出，
   把旧文件改名为 `*.old.<pid>`、新文件改名到位，失败逐项回滚。`TypeStatCore.dll` 即使被宿主
   加载也能这样替换（Windows 允许重命名已映射的映像，不允许删除），随后拉起新版 Loader 和 UI。

**网络设置**：入口在设置页「软件更新」卡片里（`网络设置` 按钮）。里面可以选更新镜像源
（`gh-proxy` / `ghfast` / `ghproxy.net` / `gh.llkk` / `gitmirror` / `jsDelivr` / `GitHub 直连`），
选中项只是"优先"，连不上会自动回退其余通道；也可以填 `127.0.0.1:7890` 这类 HTTP 代理，
留空则沿用系统代理。代理与镜像只用于更新请求，统计服务仍然只走回环。

**兜底**：连不上更新服务器时，设置页会给出错误和「打开发布页」按钮，并弹窗询问是否打开
GitHub Releases 手动下载；任何失败都可以重试。

### 发布新版本时

1. 统一修改 `TS_SERVER_VER` / `TS_UI_VER` / `TS_UPD_VER` / `TS_LOADER_VER` / `TS_CORE_VER`，构建并用 `deploy/package.sh` 出包；
2. 在 GitHub 创建 Release，上传 `TypeStat-<ver>-win64.zip`；
3. 用 `sha256sum` 和文件大小更新根目录 `latest.json`（`version` 必须是新版本号）；
4. 推送 `main`。jsDelivr 最长缓存 12 小时，急的话可以在 jsDelivr 控制台 purge，或等 GitHub raw 回落生效；
5. 老版本客户端下一次自动检查（每天一次）或手动点「检查更新」时就能看到。

`latest.json` 里只放 GitHub Releases 的下载地址，更新器会拒绝其他域名（本机回环地址仅用于测试）。

---

## 安装

从 [Releases](https://github.com/TonyV2Intl/TypeStat/releases) 下载 `TypeStat-0.6.0-win64.zip`，解压后执行：

```powershell
powershell -ExecutionPolicy Bypass -File install.ps1 -AutoStart
```

- `-AutoStart` 开机自启（当前用户，普通权限）；不想要可以去掉
- 管理员程序也要统计：用管理员 PowerShell 执行 `install.ps1 -AutoStartElevated`
- 自定义目录：加 `-InstallDir "D:\Apps\TypeStat"`
- 安装完会自动自检，托盘出现图标即成功

升级：v0.5 起可以直接在设置页「软件更新」里检查并安装，不需要手动覆盖；也可以停掉旧实例后重跑同一个 `install.ps1`。若提示文件被占用，先关闭 Chrome / Word 等宿主再装。

## 卸载

```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```

默认保留 `C:\ProgramData\TypeStat` 下的统计数据；连数据一起删加 `-PurgeData`。

详细步骤、自检项与升级说明见 [`docs/09-部署到新机器.md`](docs/09-部署到新机器.md)。

---

## 构建

交叉编译到 `x86_64-windows-gnu`，不需要 Windows 机器：

```bash
pip3 install ziglang          # 提供 zig
./src/build.sh                # 产物在 dist/
deploy/package.sh             # 生成 dist/TypeStat-<ver>-win64.zip
```

七个步骤：图标资源 → SQLite amalgamation + miniz → 核心 DLL → 加载器 → 聚合服务 → 更新器 → 统计界面。
图标由 `tools/gen_icon.py` 从 `assets/icon/app.svg` 生成 9 个尺寸的 `src/app.ico`，
再经 `src/app.rc` 编进四个 exe（资源 ID 1），任务栏、Alt+Tab、资源管理器、托盘共用一份。
`package.sh` 会检查 5 个二进制的 PE 安全目录，带任何 Authenticode 签名（包括测试证书）都会拒绝打包。

---

## 目录结构

```
src/          核心 DLL、加载器、聚合服务、统计界面、图标资源（app.rc / app.ico）
assets/       图标源文件（SVG / ICO / 256px PNG）
deploy/       安装 / 卸载 / 自检脚本与打包脚本
tools/        交叉编译辅助、远程执行、文档转换
tests/        记事本 / Chrome / Word / 时序 / 卸载等场景脚本
poc/          TSF 上屏捕获与注入方式的前期验证
docs/         各阶段报告（Markdown）
```

## 第三方组件

| 组件 | 版本 | 许可证 | 说明 |
|---|---|---|---|
| SQLite amalgamation | 3.46.1 | Public Domain | 直接编入聚合服务，未修改源码 |
| miniz | 3.0.2 | MIT | 单文件 zip 读取，编入 updater，未修改源码（`src/third_party/miniz/`） |

其余代码（TSF 封装、加载器、服务端、界面、脚本）均为本项目自写，未从其他开源项目拷贝。
COM / TSF 的接口声明按 Windows SDK 头文件书写，属于 API 使用，不构成代码复制。

## 许可证

本项目采用 [MIT 许可证](LICENSE)：可以自由使用、修改、分发，包括商用，保留版权声明即可。

编入的 SQLite amalgamation 属公有领域（Public Domain），不受本项目许可证约束，也不附加额外条件。
