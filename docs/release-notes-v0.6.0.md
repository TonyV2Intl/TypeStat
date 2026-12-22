# TypeStat 0.6.0（第 2 轮：Direct2D + DirectWrite 渲染底座）

## 这轮做了什么

UI 渲染底座从 GDI+ 迁到 Direct2D + DirectWrite（第 1 轮只读分析定下的路线），
同时按设计稿 token 表落地了主题模块与主窗口骨架。**本轮是底座 + 静态骨架，
不接真实数据，没有实时刷新**（下一轮做）。

### 三条硬约束的兑现

| 约束 | 兑现方式 |
| --- | --- |
| 纯 Win32 外壳，不换框架 | 仍是单个 `WNDCLASSEXW/CreateWindowExW` 主窗口，无 XAML/WinRT/WinUI3 |
| GDI+ 路径保留可回退 | v0.5.15 全部绘制代码原样保留；`--gdi` 或 `TYPESTAT_UI_GDI=1` 走旧路径 |
| 小步 patch | 新逻辑全部在新文件，`TypeStatUI.cpp` 只加分流，不改业务/托盘/数据库 |

### 新增文件（全部在 GUI 层，Zig 只做交叉编译）

* `src/ui/ThemeToken.h/.cpp` —— 设计稿 token 表（颜色/圆角/间距/字号），Light/Dark 两套，
  跟随系统 + Ctrl+T 手动翻转（自测用）。
* `src/ui/D2DBase.h/.cpp` —— D2D/DWrite 底座：工厂、RenderTarget、画刷/文本格式/文本测量
  三级缓存、`D2DERR_RECREATE_TARGET` 设备丢失自动重建。
* `src/ui/Widgets.h/.cpp` —— 圆角卡片、按钮、徽章、开关、分段控件、进度条、
  垂直滚动容器（clip + translate + 滚动条），命中表与绘制同帧登记。
* `src/ui/ShellView.h/.cpp` —— 主窗口骨架：顶部标题/状态区、左侧导航
  （概览/应用/隐私/设置）、底部状态栏、左下隐私卡、概览页静态骨架
  （三张统计卡 / 按应用列表 / 最近 7 天图表，全部占位值）。

### 呈现路径：本地 HwndRenderTarget，远程环境 DCRenderTarget

在挂机宝（远程接管的控制台）上实测发现：`ID2D1HwndRenderTarget` 的 `EndDraw`
返回 `S_OK` 但内容不出屏（`CopyFromScreen` 证实 GDI 呈现正常、D2D 呈现黑箱）。
因此底座按环境分两条呈现路径：

* 本地会话：`ID2D1HwndRenderTarget` 直绘（DWM 合成，ClearType 可用）；
* 远程会话（`SM_REMOTESESSION`）或显式 `--dcrt`：`ID2D1DCRenderTarget`
  —— D2D 光栅化 + `EndDraw` 自动 blit 到 GDI DC，GDI 呈现路径在本环境已验证可用，
  且 DCRT 同样支持 ClearType。

判定不出屏不能靠返回值（它返回成功），只能靠环境探测或显式开关，这是
"挂机宝可测试、真机 26H2 用直绘"的折中。两条路径共用同一套绘制代码。

### 缓存纪律

* 画刷按颜色 key（0xAARRGGBB）缓存，主题切换时整体清空重建；
* 文本格式按（字号×2 定点，字重，字族）缓存，对齐用运行时 `SetTextAlignment` 复用；
* 文本测量按（字号/字重/字族，字符串）缓存，上限 512 条整表清空；
  骨架文本以常量为主，帧内不再新建 TextLayout。
* 所有绘制坐标是逻辑 DIP：RT `SetDpi` 负责物理换算，代码里不再手写缩放乘法。

### 视觉修正的落实

* 文本一律单行 + 不折行（DWrite `WORD_WRAP` 默认关不掉，但绘制矩形高度
  固定为一行，第二行被裁剪）——从根上杜绝单字孤行；
* 图表标题独立行（34 DIP 含间隙），纵轴刻度列固定预留 44 DIP，互不重叠；
* 日期标签按绘图区宽度抽稀（<420 DIP 时隔一个画一个）。

## 测试过程中修掉的 bug

1. **滚动容器平移量错**：`PushTranslate(0, -off)` 把内容原点放在客户区原点，
   正确语义是 `PushTranslate(0, vy - off)`（内容 y=0 对齐视口顶）。表现为
   "按应用"卡片被裁得只剩一条。命中表 bias 同步改为 `vy - off`。
2. **状态栏版本文字被裁**：右对齐文本的矩形起点写成 `W-20`（rect 跑到窗口外），
   应为 `W-320`。
3. **`--dcrt` 开关失效**：`Init()` 里残留一行旧的
   `s_remote = GetSystemMetrics(SM_REMOTESESSION)` 把命令行传进来的
   `forceDcrt` 覆盖掉了。删掉残留行。
4. **诊断脚本自己的坑**：PowerShell 向 P/Invoke 传 `$null` 字符串被封送成
   空串指针，`FindWindowW(cls, "")` 只匹配空标题窗口——排查期间一度误判
   "窗口被销毁"，实际窗口一直健在。

## 挂机宝实测结果

* `--dcrt` 启动：`backend=d2d (fac=00000000 dw=00000000 rt=dcrt dpi=96 frame1 hr=00000000)`；
* 浅色/深色整窗切换正常（改注册表 + 广播 `WM_SETTINGCHANGE` 实测，客户区
  全部跟随 token 重绘）；
* 125% DPI（`--dpi 120`）：`paint dip=806x545 px=1008x681`，DIP/物理换算正确，
  文字清晰、无溢出，内容超高时滚动条正常；
* `--gdi` 回退路径：旧 v0.5.15 界面照常渲染并跟随系统主题，无回归；
* 已知环境限制：挂机宝的会话 DWM 组合被禁用，DWM 深色标题栏不生效
  （标题栏仍浅色）。这是环境问题不是代码问题，真机 26H2 不受影响。

## 回退开关

| 开关 | 效果 |
| --- | --- |
| `--gdi` / `TYPESTAT_UI_GDI=1` | 整个 UI 回到 v0.5.15 GDI+ 路径 |
| `--dcrt` / `TYPESTAT_UI_DCRT=1` | 强制 DC 呈现路径（远程接管环境需要） |
| `--dpi N` / `TYPESTAT_UI_DPI=N` | 强制按指定 DPI 渲染（回归测试用） |

## 下一轮（已在第 3 轮完成）

接真实数据（复用现有 127.0.0.1 HTTP 拉数与 `g_data`），然后做实时刷新
（原生 Win32，命名管道优先；SSE 需原生 socket 客户端解析 + PostMessage，
禁用 Web 的 EventSource）。

---

# 第 3 轮追加（2026-12-22，UI 仍标 v0.6.0）：真实数据 + 最近 7 天图表 + 实时刷新

## 范围

* 概览页接真实统计：今日 / 昨日 / 累计三卡（含上屏、直通拆分），
  按应用今日 Top 4（真实进程名、字数、占比、上屏/直通），最近 7 天柱状图
  （真实每日字数、今日高亮、悬停 tooltip）。
* 实时刷新：`TypeStatServer.exe` 开命名管道 `\\.\pipe\TypeStatUI` 推“有新记录”通知，
  UI 收到后走原有 127.0.0.1 HTTP 聚合重新取数；管道不可用时自动退回 HTTP 轮询。
* 应用明细 / 隐私 / 设置仍为占位页，不改其业务逻辑。
* 不引入 Web EventSource / JS，不新增网络端口；`--gdi` 旧 GDI+ 路径原样保留。

## 数据口径

* UI 不直接读 SQLite，仍由服务端唯一入库与聚合；`LoadData()` 继续请求
  `/api/health`、`/api/summary?range=today|yesterday|all|7d|30d` 与 `/api/settings`。
* 三卡取 `totals.chars / commit / passthrough`；按应用取 `today.apps`
  （`app` 为库中的真实进程名，只保留 `chars>0`，按字数降序，展示前 4 个）；
  7 天图取 `week.days`（空天补 0，今日高亮）。
* 隐私边界未变：UI 只解析字数与进程名，不读输入内容、窗口标题、剪贴板；
  新管道消息也只有协议版本、序号、新增条数与 tick。

## 状态呈现

* 正常：状态徽章「统计中」+ 状态栏「实时刷新 · 管道」。
* 暂停：页面内 Banner + 顶部徽章「已暂停」+ 按钮变「恢复统计」+ 状态栏「统计已暂停」。
* 服务未运行：整块状态卡 +「重试」，不显示任何旧数字、不误导为 0。
* 空数据：三卡显示真实 0 与「上屏 0 · 直通 0」，按应用「今天还没有打字记录」，
  图表「暂无最近 7 天记录」。

## 最近 7 天柱状图与 DPI

* Direct2D 手绘：`NiceScale` 取 1/2/2.5/5/10 阶梯 4 等分；标题、副标题、
  刻度列（44 DIP）、柱顶数值与日期标签分层留白，文字一律单行不折行 + 省略号。
* 今日柱用 `chartBarStrong`，悬停柱用 `primary` 并弹圆角 tooltip（夹在视口内）。
* 修复 150% DPI 小屏（1024×768 逻辑 682×454 DIP）下三卡改单列后列表/图表被裁掉的问题：
  概览页标题以下内容（Banner / 三卡 / 按应用 / 图表）整体放入滚动容器，
  内容不超高时无滚动条，超高时可滚到图表；悬停命中坐标随之补偿。

## 实时刷新链路

* **服务端**（`TypeStatServer.exe`，唯一入库进程）：
  监听线程用 overlapped `ConnectNamedPipe` 接受客户端，最多 8 实例；
  管道 `PIPE_ACCESS_OUTBOUND | PIPE_REJECT_REMOTE_CLIENTS`，SDDL 仅授权当前用户 + SYSTEM；
  拿不到当前用户 SID 就不建管道（不降级 Everyone）。
  `IngestOnce` 新增 `added>0`、`SetPaused`、`ResetAll` 触发通知；通知线程做 250ms
  合并窗口后向所有连接广播一行 JSON，写失败即断开移除。
* **客户端**（`TsLive` 后台线程，主线程只收 `PostMessage`）：
  连接成功后循环读行，收到 `\n` 即 `PostMessage(WM_APP_STATS)`；
  主线程 200ms 节流执行 `LoadData()` 并只失效概览内容区。
  断开后 `WM_APP_LIVE(0)` 把轮询切到 2s；连接成功 `WM_APP_LIVE(1)` 立即刷新并恢复 10s 兜底。
* **协议**（`src/pipe_proto.h`）：
  `{"v":1,"ev":"stats|state","seq":N,"added":M,"tick":T}\n`
  —— 仅序号/计数/类别，无内容、无窗口标题、无进程名、无统计数值。
* **回退**：管道连接失败 / 服务为旧版 / 启动顺序不对 / 权限不可用时，
  UI 不报错，继续走原有 127.0.0.1 HTTP 2 秒轮询；服务恢复后后台线程自动重连切回管道。

## 本轮改动文件

* 新增 `src/pipe_proto.h`、`src/ui/LivePipe.h`、`src/ui/LivePipe.cpp`
* 修改 `src/TypeStatServer.cpp`（管道服务端 + 通知触发）
* 修改 `src/TypeStatUI.cpp`（真实数据映射、`SyncShellOverview`、实时刷新消息与节流、局部失效）
* 修改 `src/ui/ShellView.h/.cpp`（概览真实数据、Top、7 天图、状态、整体滚动）
* 修改 `src/ui/Widgets.cpp`（统计卡“字”单位）、`src/ui/D2DBase.cpp`（单行不折行 + 省略号、测量 key 修正）
* 修改 `src/build.sh`（编译 `ui/LivePipe.cpp`）

## 实测（Windows 11 22624 挂机宝，DCRT 呈现）

| 项 | 结果 |
| --- | --- |
| 正常统计 | 注入 36 条事件后为 2,380 字（上屏 2,100 / 直通 280），按应用 Top 4 与 7 天图一致 |
| 管道实时刷新 | 注入后约 1s UI 自动更新（日志 `ui live refresh #1 (pipe=1)`），未手动刷新 |
| 悬停 | 今日柱高亮并弹出「今天（12月22日）：2,380 字」tooltip |
| 暂停 / 恢复 | 页面 Banner、徽章、按钮文案与状态栏同步切换；恢复后继续正常 |
| 空数据 | `/api/reset` 后三卡 0、空状态文案真实，无假数据 |
| 服务停止 | 管道断开日志 + 状态卡「统计服务未运行」+ 状态栏「轮询刷新 · 回退」 |
| 服务重启 | 自动重连管道（`pipe client connected` / `livepipe: connected`），数据恢复 |
| 旧版服务（无管道） | 服务在线但管道不存在：UI 仍显示真实数据，状态栏「轮询刷新 · 回退」；追加第二批事件约 2s 内自动刷新到 2,744 |
| 125% / 150% DPI | 125% 三卡并排清晰；150% 改单列且可滚动到按应用与完整 7 天图，无标题/刻度重叠 |
| 浅色 / 深色 | 整窗 token 切换正常，真实数据与图表可读 |
| `--gdi` 回退 | 旧 GDI+ 界面正常启动并显示真实数据，无回归 |
| 隐私检查 | 新增代码无剪贴板/窗口标题/输入内容读取；日志与管道载荷仅含数量与连接状态 |

## 已知限制

* 命名管道只对本机当前用户开放；旧版服务或管道不可用时退回 2s HTTP 轮询，
  此时刷新延迟最多约 2 秒（不会丢数据）。
* 应用明细 / 隐私 / 设置页面仍是占位，本轮不做下钻与设置项完整功能。
* `--gdi` 路径保持旧界面，不包含本轮的概览真实数据与 7 天图（回退用途）。
* 挂机宝会话 DWM 关闭导致深色标题栏不生效（环境限制，非代码问题）。

---

# 第 4 轮追加（2026-12-22，应用明细页；UI 仍标 v0.6.0）

## 范围与结论

* **服务端未改动**：既有 `/api/summary?range=today|yesterday|7d|30d|all` 与
  `/api/app?name=<exe>&range=7d|30d|all` 已提供所需字段，本轮无 API 变更、无新端口。
  UI 仍在 `FillSummary` 补齐读取既有 `pwd_skip / cancel / noop / events`。
* **数据链路**：应用列表取 `/api/summary?range=<当前范围>`（按 chars 降序，只取进程名与聚合计数）；
  选中应用详情取 `/api/app?name=<选中>&range=<当前范围>`；`days` 缺日由 `UiFillDaysBack(7/30)` /
  `UiFillDaysAll` 补齐为连续自然日。UI 不直接读 SQLite / `events.dat`。
* **实时刷新**：复用第 3 轮命名管道链路——`WM_APP_STATS` → 200ms 合并定时器 → `RefreshShellPage()`
  （应用页走 `LoadAppsData()` 只拉当前范围与选中详情）；`WM_APP_LIVE(1/0)` 切回 10s / 2s HTTP 兜底；
  定时器兜底同样按当前页分发。切换范围只重拉当前范围列表 + 当前选中详情；选中应用只重拉 `/api/app`。
* **页面结构**（`PaintApps`，整体置于滚动容器）：顶部「近 7 天 / 近 30 天 / 全部」分段切换；
  两列（宽 ≥ 620 逻辑像素）或单列（窄屏/高 DPI）：左侧应用列表（进程名、字数、占比、日均，
  按字数排序、选中高亮与悬停反馈）＋ 应用份额堆叠条（Top5 + 其他，最大余数法保证占比合计 100）
  与图例；右侧未选中显示引导卡，选中显示头部卡（字母图标、进程名、范围自然日数、总字数、日均、
  粘贴参考）、每日趋势柱状图（复用 Direct2D 绘图，今日高亮、柱/行悬停提示、日期抽稀、标题与刻度不重叠）、
  底部 2×2 统计卡（上屏 / 键盘直通 / 密码框跳过 / 粘贴参考）。
* **状态**：加载、服务未运行（带重试）、暂停 Banner（数据仍可看）、空数据卡、选中应用不在新范围时
  自动回到引导态；浅/深主题沿用现有 token；`--gdi` 保持旧 GDI+ 界面。
* **隐私**：仅展示进程名（小写 exe 名）与聚合计数，不读取窗口标题、输入内容、剪贴板；
  新增代码无 `GetClipboardData / OpenClipboard / GetWindowText / SendInput` 等调用。

## 本轮改动文件

* 修改 `src/ui/ShellView.h`（`AppStat / AppDetailInfo / AppsView` 与 `SetApps / AppRange / ClickedApp`；
  `Click` 返回码新增 4=范围切换、5=选中应用）
* 修改 `src/ui/ShellView.cpp`（`PaintApps`、应用份额/趋势图/悬停命中、滚动与点击分发、`SetApps`）
* 修改 `src/TypeStatUI.cpp`（`Summary` 补字段、`LoadAppsData / LoadSelectedApp / SyncAppsView`、
  `RefreshShellPage` 按页分发、点击动作 4/5 定向加载、导航切换整窗失效）
* 未改 `src/TypeStatServer.cpp`、`src/pipe_proto.h`、`src/ui/LivePipe.*`、`src/build.sh`

## 实测（Windows 11 22624 挂机宝，DCRT 呈现；过程截图本地归档，不随仓库提交）

| 项 | 结果 |
| --- | --- |
| 初始应用页 | 列表 chrome 1,400 / notepad 440 / msedge 330 / Code 210，占比 59/18/14/9%，日均正确；份额条与图例一致；右侧引导卡 |
| 选中应用 | chrome 头部（1,400 字/日均 200/粘贴参考 0）、7 天趋势今日柱高亮、统计卡 1,200/200/0/0；改选 notepad 只更新详情 |
| 范围切换 | 近 30 天列表日均改 /30、趋势日期抽稀；全部为从首条记录至今；切回近 7 天选中仍正确 |
| 悬停 | 今日柱高亮并显示 tooltip（不被裁剪）；未选中行悬停背景变化 |
| 管道实时刷新 | 选中 chrome 时注入第二批事件，约 1s 内 chrome→1,650、新增 winword.exe 114、总量 2,744、状态栏「实时刷新 · 管道」 |
| 暂停 / 恢复 | 页面 Banner + 徽章「已暂停」+ 状态栏同步；恢复后继续实时刷新 |
| 空数据 | `/api/reset` 后显示「这个范围还没有打字记录」，无假数据；重新注入后列表恢复、右侧回引导态 |
| 服务停止 / 重启 | 显示「统计服务未运行」+ 重试，状态栏「轮询刷新 · 回退」；重启后自动重连管道 |
| 旧版服务回退 | 换 v0.5.15 服务端（无管道），应用页仍可浏览列表与详情，追加事件约 2s 内自动刷新，状态栏「轮询刷新 · 回退」 |
| 125% / 150% DPI | 125% 两列适配、可滚；150% 单列可滚，趋势 y 轴/日期/统计卡完整无重叠、无单字孤行；导航修复侧栏高亮正确 |
| 浅色 / 深色 | 深色下列表选中高亮、头部、趋势图、统计卡、份额图例配色正常 |
| `--gdi` 回退 | 旧 GDI+ 界面正常启动并显示真实数据，无回归 |
| 概览页回归 | 概览页 100% / 滚动 / 管道实时刷新正常，与第 3 轮一致 |
| 隐私检查 | 新增代码仅进程名与聚合计数；grep 无剪贴板/窗口标题/输入内容读取 |


---

# 第 5 轮追加（2026-12-22，设置页与隐私说明页；UI 仍标 v0.6.0）

## 范围与结论

* **服务端未改动**：全部设置通过既有 `X-TypeStat-Token` 本机接口完成，无新增端口、无新增外网请求；
  UI 不直接读写 SQLite / `events.dat`。数据目录仅展示只读路径，所有写入仍由服务端执行。

## 设置页接口映射

| 设置项 | 界面操作 → 既有接口 / 复用函数 | 说明 |
| --- | --- |
| 暂停 / 恢复 | `POST /api/settings/pause {"paused":bool}` → `SetPaused` + `PipeKick`；读取复用 `GET /api/settings` → `SettingsJson()` | 顶部徽章/状态栏/隐私按钮同步 |
| 清空统计 | `POST /api/reset` → `ResetAll()`（删 buckets、截断 events.dat、`PipeKick`） | 仅删事件与聚合，不动 `config.ini` |
| 保留期 | `POST /api/settings/retention {"days":30..3650}` → `MetaSetInt` + `PruneOld` | 预设 90/180/365/730 与自定义 30–3650 本地校验后提交 |
| 开机自启 | `POST /api/settings/autostart {"enabled":bool}` → `AutostartEnable/Disable` | 409 错误中文原样经友好化提示 |
| 新应用处理 | `POST /api/settings/newapp {"mode":"auto|notify|off"}` → `ConfigWriteNewApp` | 分段自动/提醒/仅名单 |
| 白名单增删 | `POST /api/settings/whitelist {"add"|"remove":name}` → `CleanExe` | UI 先行转小写并按服务端规则校验（≤31 字符、须含 `.`） |
| 网络设置 | `POST /api/settings/proxy {"proxy":host:port}`、`POST /api/settings/mirror {"mirror":id}` | 复用 `update_client.h` 的 `TsMirrorCount/TsMirrorAt`（7 镜像）与 `ValidProxyText` |
| 检查更新 | 复用既有 `StartCheck(bool)` / `StartDownload()` / `UpdOpenPage()` / `UpdSetAutoCheck` | 不改更新器、SHA-256 与 `update.log` |
| 权限自检 | UI 本地真实检测：Toolhelp 找加载器 + `OpenProcessToken/TokenElevation`、数据目录临时写探针（自动删除）、`config.ini` 可写探测、64 位运行时、服务健康 | 不伪造结果、不新增管道字段 |
| 数据位置 | 复用 `TsDataDir` 只读展示与 `config.ini` 路径 | 卸载仅 `-PurgeData` 才删数据 |

## 输入框与模态层实现

* **单 HWND 自绘输入**：`TsShell` 保存 `s_focus(1 白名单/2 保留期/3 代理)`、`s_caret` 与输入缓冲；后台 `WM_APP_STATS/WM_APP_LIVE` 只更新 `SettingsView` 快照（`SetSettings`），不触碰输入缓冲、光标、焦点与模态状态，不抢焦点。宿主仅转发 `WM_CHAR`（含 IME 提交字符）、`WM_KEYDOWN`（退格/Delete/方向/Home/End/Esc/Enter）、`WM_PASTE` 与 `Ctrl+V`（仅输入框聚焦时读 `CF_UNICODETEXT`，只做过滤，不写入日志/配置/统计）、`WM_IME_STARTCOMPOSITION/COMPOSITION` → `ImmSetCompositionWindow` 定位光标。白名单输入实时转小写并过滤非法字符；保留期只收数字与上限；错误提示保持到提交/Esc。
* **清空数据二次确认模态层**：`Frame` 绘制后 `PaintClearModal` 绘制 `scrim` 全窗遮罩与卡片；点击背景不穿透；`Esc` 取消、`Enter` 激活当前按钮（默认 Cancel，左右/上下/Tab 切换焦点）、滚轮禁用；确认才发 `/api/reset`。

## 本轮改动文件

* 修改 `src/ui/ShellView.h`（`SettingsView / UpdateView / CheckItem` 与设置/隐私/输入/模态接口）
* 修改 `src/ui/ShellView.cpp`（`PaintSettings / PaintPrivacy / PaintClearModal`、输入与模态状态机、动作码 10–24）
* 修改 `src/ui/ThemeToken.h` / `src/ui/ThemeToken.cpp`（新增半透明 `scrim` token，浅/深两套）
* 修改 `src/ui/Widgets.cpp`（`Segmented` 支持 `sel<0` 无高亮）
* 修改 `src/TypeStatUI.cpp`（设置加载/同步、`HandleShellAction`、剪贴板粘贴、IME 定位、自检、管道/更新消息按页刷新）
* 未改 `src/TypeStatServer.cpp`、`src/pipe_proto.h`、`src/ui/LivePipe.*`、`src/build.sh`

## 实测（Windows 11 22624 挂机宝，D2D；过程截图本地归档，不随仓库提交）

| 项 | 结果 |
| --- | --- |
| 设置页布局 | 100% 两列：统计与启动/白名单/托盘与通知 + 更新/数据/权限；滚动正常，无单字孤行与文本重叠 |
| 暂停/恢复 | 设置开关、隐私按钮、顶部徽章与状态栏同步，服务端 `paused` 状态正确；恢复后继续刷新 |
| 开机自启 | 开关启用显示「已启用 · 登录自启（当前用户）」，关闭恢复「未启用」；`autostart.enabled` 回落 false |
| 新应用分段 | 自动/提醒/仅名单切换即写入 `config.ini`，描述与托盘摘要同步；空白名单三种提示文案分别正确 |
| 白名单增删 | 输入大写自动转小写；空格被忽略、中文/非法字符内联提示；无扩展名回车提示；粘贴含非法字符提示；回车/添加成功清空并刷新计数；移除同步刷新；白名单清空后 6 次移除无异常 |
| 保留期 | 预设 90/180/365/730 与自定义 400 生效（API 核对）；`4000`、非数字/空输入内联错误 |
| 清空确认模态 | 按钮与隐私页快捷入口均打开模态；Esc/取消关闭、方向键切换焦点、回车确认执行 `/api/reset`，白名单 5 项/保留期/其他设置保留，数据归零后重灌 batch1 恢复 2,380 |
| 更新检查 | 点击「检查更新」进入处理中态，随后真实镜像返回「已是最新版本 v0.6.0」；设置不可达代理后触发「更新通道均不可用」失败卡与重试/发布页；代理清空恢复 |
| 网络设置 | 展开显示 7 个真实镜像 chip 与代理输入；切换 ghfast 写入 `mirror=ghfast` 并回显，切回 ghproxy；代理 `127.0.0.1:7890` 保存回显、`badproxy` 提示格式错误；清空恢复系统代理 |
| 权限自检 | 加载器 PID/提权状态、当前界面权限、数据目录可写、配置文件可写、64 位、服务健康 6 项真实结果；SAC 5 行说明与已知限制 4 行完整显示 |
| 输入框交互 | 点击聚焦光标、键入/退格/Delete/Home/End、自动转小写；IME 定位消息与中文提交字符被拒并内联提示；Ctrl+V 与 WM_PASTE 均有效；Enter 提交；Esc 清焦点 |
| 后台刷新保护 | 输入框未提交文本与焦点在管道刷新/定时刷新期间保持不变，刷新后回车仍可用 |
| 隐私说明页 | 横幅+4 徽章、写入 4 字段与聚合示例、永远不会写入 6 项、密码框跳过、数据流向图（窄宽纵向、宽幅横向分支，无重叠）；「你能控制」暂停/恢复、管理白名单、设置保留期、清空数据、自动检查开关跳转/触发真实动作并核对注册表 `AutoCheck` |
| 服务停止/重启 | 无服务时设置页显示「统计服务未运行」+重试、状态栏「轮询刷新 · 回退」；重启加载器后自动恢复管道实时刷新，数据仍在 |
| 125% / 150% DPI | 两页单列重排、整体滚动、卡片/输入框/按钮/流向图不裁切；150% 下隐私页单列顺序修正后无重叠无空白 |
| 浅色 / 深色 | 两页与模态、遮罩、输入框、徽章、流向图配色正常 |
| `--gdi` 回退 | 旧 GDI+ 概览与设置界面正常启动并显示真实数据，无回归 |
| 概览/应用页回归 | 概览 2,380、Top4、7 天图；应用列表与选中详情/份额/趋势正常，管道刷新正常 |
| 隐私检查 | 新增 UI 仅输入框粘贴路径读取 `CF_UNICODETEXT`，不写入日志/配置/统计；无窗口标题、输入内容、按键序列读取；管道载荷与日志无新增敏感字段 |

## 已知限制

* 更新检查受测试环境外网与镜像可用性影响，超时/失败会按既有逻辑尝试下一镜像；
  未触发真实下载与 SHA-256 校验失败分支（更新器与校验逻辑本轮未改，沿用既有测试结论）。
* 首次启动引导与托盘交互仍为第 6 轮范围，本轮设置页托盘区仅展示摘要说明。
* 屏幕分辨率 1024×768 下仅覆盖窄宽纵向数据流向图分支；宽屏横向分支按同一坐标逻辑实现。
* 挂机宝会话 DWM 关闭导致深色标题栏不生效（环境限制，非代码问题）。

---

# 第 6 轮追加（2026-12-22，首次启动引导 / 状态 Banner / 托盘与通知；UI 仍标 v0.6.0）

## 范围与结论

* **首次启动引导**作为真实入口（不是规范展示板）：单 HWND 内绘制隐私承诺、默认 4 应用白名单、仅本机 127.0.0.1、未签名/SAC 提示与「开始统计」，完成后写入真实持久化标记。
* **状态 Banner/上下文提示**覆盖服务未运行、加载器权限不足、SAC 强制/评估、更新失败、空数据、白名单为空；清空数据仍复用第 5 轮模态层。
* **托盘与通知**复用原生 `Shell_NotifyIconW + TrackPopupMenu`：左键打开/前置主窗口，右键仅保留轻入口，气泡每应用每次运行只提醒一次，点击加入白名单并反馈。
* **未改服务端**：`TypeStatServer.cpp`、`TypeStatCore.cpp`、`TypeStatUpdater.cpp`、`pipe_proto.h`、`ui/LivePipe.*`、更新器 SHA-256 均未改；无新增端口、无第三方依赖；UI 不直接读写 SQLite/`events.dat`；加载器仅新增系统库 `winhttp`（本机 127.0.0.1 API）。

## 首次启动标记与跳过策略

* 标记位置：`HKCU\Software\TypeStat\UI\Onboarded`（REG_DWORD=1），与 UI 本地偏好 `AutoCheck`、窗口位置同一注册表键；不写服务端单一写者维护的 `config.ini`。
* 触发：`WM_CREATE` 在 D2D 路径下调用 `InitOnboarding()`（只读注册表/本地文件，不发网络、不等待服务/管道）。
  * 已有标记 → 跳过。
  * 无标记但 `HasExistingSetup()` 为真（`%ProgramData%\TypeStat\events.dat` 非空，或 `config.ini` 偏离默认：`newapp!=notify`、`proxy` 非空、`mirror` 非空且非 `ghproxy`、白名单排序后≠默认 4 项）→ 自动补写标记并跳过（旧用户升级不打断、不覆盖）。
  * 全新环境 → 显示引导覆盖层；点击「开始统计」动作 30 写标记成功后 `CompleteOnboarding()` 回概览并重读，失败在覆盖层内提示，不关闭引导。
* 不阻塞：引导只由 `WM_CREATE` 设置状态位并整窗失效，定时器、`TsLive::Start`、加载器守护/服务启动与管道线程照常运行。

## 托盘与通知实现

* 原生方案：加载器 `Shell_NotifyIconW`（`NIM_ADD/NIM_MODIFY/NIM_DELETE`）+ 隐藏窗口消息 `WM_TRAY=WM_APP+1`，`TaskbarCreated` 重新添加，`NIM_ADD` 失败 2s 重试。
* 入口：
  * 左键 `WM_LBUTTONUP` → `LaunchUI()`（UI 单实例互斥，已有窗口前置/还原最小化）。
  * 右键 `WM_RBUTTONUP` → 取前台窗口 PID 仅用 `QueryFullProcessImageNameW` 取 exe 名（绝不读窗口标题），经服务端同规则 `ValidWlName`（转小写、1..31 字符、须含 `.`、仅 `[a-z0-9._-]`）且未在白名单、非壳噪声、非自身时，动态添加第一项「添加当前应用到白名单」；之后固定「查看统计」「退出」。选中后动作：添加 → `WinHTTP POST 127.0.0.1 /api/settings/whitelist {"add":...}`（带 `X-TypeStat-Token`）→ `ReloadConfig()` → 气泡反馈；查看 → `LaunchUI()`；退出 → `WM_CLOSE`。
  * 气泡：`HandleForeground` 对新应用提醒时记录 `g_balloonApp` 并记入 `g_prompted`（每应用每次运行一次，上限 32）；点击气泡取 `g_balloonApp` 走同一 `TrayAddApp` 并反馈（不强制打开设置页）。
* 托盘提示：仅模式/状态「TypeStat · 自动统计所有应用 / 新应用会提醒 / 仅名单模式」，暂停时优先显示「TypeStat · 已暂停」；`TraySetTip` 去重，`TIMER_POLL` ≤300ms 检测 `paused` 变化；`WM_DESTROY` 调用 `NIM_DELETE` 并记录结果。

## 状态映射与补充修正

| 状态 | 呈现 |
| --- | --- |
| 服务未运行 | 概览/应用页离线卡 +「重试」「查看启动方式」；设置页离线卡含「查看启动方式」；隐私页顶部 54 高紧凑 Banner（重试/查看启动方式）；状态栏「轮询刷新 · 回退」 |
| 加载器权限不足 | 概览/应用页警示 Banner（说明管理员应用不会被统计、请以管理员运行加载器）+「权限自检」跳设置页权限卡；设置页权限卡显示当前界面/加载器真实权限，自检可重跑 |
| SAC 强制/评估 | 概览/应用页 Banner（强制红色 error 调、评估 warning 调）+「SAC 说明」跳设置页 SAC 段；设置页 SAC 段显示真实读取值「当前：强制开启/评估模式/已关闭/未检测到」与「打开安全中心」；协议未注册时给出应用内手动打开提示，避免系统 OpenWith 弹窗 |
| 更新失败 | 设置页更新卡红色原因 + 详情「可重试/调网络/发布页；已安装版本不受影响」+「重试更新」「网络设置」「发布页」；不触碰已安装版本 |
| 空数据 / 白名单为空 | 复用概览「今天还没有打字记录」/应用页「这个范围还没有打字记录」/设置页「白名单为空」+模式对应提示 |
| 查看启动方式 | 模块内 `PaintHelpModal`：6 行步骤（开始菜单/安装目录、管理员 `install.ps1 -AutoStartElevated`、自动恢复、`loader.log/server.log`）；Esc/Enter/Space/「知道了」关闭，禁用滚轮/输入/悬停 |
| 服务恢复 | `LoadSettingsPage` 在服务态与上次自检态不一致时自动重跑权限自检，避免离线旧结果残留；设置页错误条固定在滚动视口顶部（在内容之后绘制，不被卡片遮挡），非 25 动作清除旧失败提示 |

## 本轮改动文件

* 修改 `src/ui/ShellView.h`（`SettingsView::sacState/permLow/selfcheckRan`、引导接口 `SetOnboarding/Onboarding/CompleteOnboarding/OnboardFailed`）
* 修改 `src/ui/ShellView.cpp`（`WarnBanner`、概览/应用/设置/隐私 Banner 与离线卡扩展；`PaintHelpModal`、`PaintOnboarding`；设置页 SAC 真实状态/打开安全中心/托盘卡文案、错误条置顶、权限与更新失败文案；动作 25/30/31/32/33）
* 修改 `src/TypeStatUI.cpp`（`ReadSacPolicyState/RefreshRuntimeFlags`、`OnboardMarkerExists/SaveOnboardMarker/InitOnboarding`、`HasExistingSetup/ConfigLooksPristine`、`SyncSettingsView` 字段、`HandleShellAction` 30/31/32/25 分支、服务态变化重跑自检）
* 修改 `src/TypeStatLoader.cpp`（托盘提示模式/暂停、动态右键菜单、`ValidWlName/ReadServerInfo/ApiWhitelistAdd/TrayAddApp`、气泡单次提醒与点击加入；删除原直写 `config.ini` 的 `AddWhitelist`）
* 修改 `src/build.sh`（`TypeStatLoader.exe` 链接增加 `-lwinhttp`）
* 未改：`src/TypeStatServer.cpp`、`src/TypeStatCore.cpp`、`src/TypeStatUpdater.cpp`、`src/pipe_proto.h`、`src/ui/LivePipe.*`、更新器校验代码
* 文档：`docs/release-notes-v0.6.0.md` 本节、`docs/known-limitations.md` 第 6 轮变更行与 SAC 验证说明（过程截图仅本地归档，不随仓库提交）

## 实测（Windows 11 22624 挂机宝，D2D 100%；过程截图本地归档，不随仓库提交）

| 项 | 结果 |
| --- | --- |
| 首次启动（全新数据/默认配置） | 100% 显示引导：隐私承诺、4 个默认白名单应用、仅 127.0.0.1、真实 SAC「已关闭」提示与「开始统计」；点击后写入 `Onboarded=1` 并进入空数据概览（截图 01/02）；再次启动直接进概览不再引导（03）；150%（04）与深色（05）完整不裁切 |
| 已有配置/数据跳过 | 已有 `events.dat`/非默认配置自动补标并跳过，概览 2,380 不被覆盖（06）；恢复备份后同样跳过且数据完好（07） |
| 服务未运行 / 恢复 | 经托盘退出及停服务后：概览/应用页离线卡（13/14）、设置离线卡含「查看启动方式」（16）、隐私页顶部紧凑离线 Banner 无重叠（15）、状态栏「轮询刷新 · 回退」；点「查看启动方式」弹出 6 行帮助模态，点击「知道了」关闭（17）；重启加载器后各页自动恢复（18），数据 2,380 与管道实时刷新恢复 |
| 权限不足（真实普通令牌） | 测试机 UAC 关闭（`EnableLUA=0`），用临时本地标准用户启动独立副本加载器（真实 `TokenElevation=0`，加载器与服务均在运行），管理员 UI 检测到 `permLow`：概览出现橙色「加载器权限不足」Banner 与「权限自检」（25）；点击跳设置页权限卡显示「当前界面：管理员 · 加载器权限不足：管理员应用不会被统计」「加载器权限：运行中 · 普通权限」，自检真实显示加载器 PID 与 6 项结果（26）；清理测试用户后恢复 |
| SAC 真实状态告警 | 临时把真实策略值置 1（强制）后 UI 重新读取：概览出现红色 SAC Banner 与「SAC 说明」（21）；点击跳设置页 SAC 段定位，显示「当前：强制开启」与「打开安全中心」（22）；本机无 `windowsdefender` 协议/安全中心应用，点击后显示应用内手动打开提示条（23），不再弹系统 OpenWith；恢复策略值 0 后 Banner 消失、SAC 段恢复「当前：已关闭」（24） |
| 更新失败卡 | 设置代理 `127.0.0.1:1` 后点「检查更新」，7 个镜像依次请求失败；在既有「是否打开发布页」询问选择否后，更新卡显示红色失败原因、详情「可重试/调网络/发布页；已安装版本不受影响」及「重试更新/网络设置/发布页」（27）；清空代理后回显「系统代理」，设置恢复 |
| 空白名单 / 空数据 | 移除全部 5 项白名单：设置页显示「白名单为空」及提醒模式文案（28），恢复 5 项成功；`/api/reset` 后概览 0/0/0 与「今天还没有打字记录」（29）、应用页「这个范围还没有打字记录」（30）；从备份恢复 `stats.db/events.dat` 后恢复 2,380（31） |
| 托盘左键 | 最小化主窗口并切走前台后，向加载器发送托盘左键消息：主窗口还原并成为前台（08） |
| 托盘右键菜单 | 前台为未白名单应用（charmap.exe）时显示三项「添加当前应用到白名单 / 查看统计 / 退出」（10）；前台为已白名单/壳进程时仅两项「查看统计 / 退出」（09）；选「添加当前应用到白名单」→ `tray add (menu): charmap.exe`，白名单 5→6，气泡反馈「已添加「charmap.exe」，立即生效」（11）；选「查看统计」还原最小化主窗口；选「退出」加载器/服务退出且日志 `tray icon removed ok=1`（12），重启任务后恢复 |
| 气泡与只提醒一次 | 新应用 charmap.exe 只在首次前台时提醒（同一运行内再次前台不重复，`PROMPT_COUNT=1`）；点击气泡经 API 加入白名单并 `ReloadConfig`，日志 `tray add (balloon): charmap.exe`，配置 7 项后清理回 5 项；气泡仅显示 exe 名 |
| 暂停双处可见 | API 暂停后托盘提示日志 `tray tip updated: paused=1`，设置页顶部徽章/开关/状态栏显示暂停（20），概览显示暂停 Banner 与顶部「统计已暂停」徽章（19）；恢复后日志 `paused=0` 正常 |
| 125% / 150% DPI | 125% 概览清晰、设置页单列重排并滚动到底部无重叠裁切（36/37/38）；150% 概览与设置滚动（39/40）、已有 150% 引导（04）正常 |
| 浅色 / 深色 | 深色 150% 概览与设置配色正常（41/42），恢复浅色后最终四页正常（32–35） |
| `--gdi` 回退 | `--gdi` 启动日志 `ui backend=gdi (forced)`，旧 GDI+ 概览正常显示 2,380 与图表（43） |
| 概览/应用/设置/隐私回归 | 最终 100% 浅色：概览 2,380/Top4/7 天图（32）、应用明细列表/份额/详情占位（33）、隐私说明全页（34）、设置页各卡与白名单 5 项（35）；管道实时刷新与 2s 轮询回退正常；数据恢复后今日 2,380 |
| 隐私检查 | 新增代码无 `GetWindowText/WM_GETTEXT/SendInput/GetKeyboardState`；`GetClipboardData/OpenClipboard` 仍仅在既有输入框粘贴路径；加载器只 `QueryFullProcessImageNameW` 取进程名，未读窗口标题/输入内容；气泡与日志只含进程名/添加结果/模式数字；管道协议未改，无新增敏感字段 |

## 已知限制

* 测试机 `EnableLUA=0`，管理员令牌均提权；权限不足 Banner 用临时本地标准用户启动加载器副本（真实 `TokenElevation=0`，已清理用户与副本目录）复现，未验证真实低权限环境下「管理员应用计数被跳过」的数值差异。
* 测试镜像缺少 Windows 安全中心应用与 `windowsdefender:` 协议，故「打开安全中心」验证的是应用内回退提示；在标准 Win10/11 上协议存在时会直接打开系统安全中心。
* 测试机托盘图标默认收进溢出面板，未截到悬停 tooltip 的屏幕截图；托盘提示更新以 `Shell_NotifyIconW(NIM_MODIFY)` 成功返回及 `loader.log` 的 `tray tip updated: paused=1/0` 验证，菜单/左键/气泡均实测。
* SAC 评估模式（值 2）与强制模式共用同一真实读取与告警路径，仅对强制模式（值 1）做了重启 UI 截图。
* 更新失败沿用既有系统询问框（是否打开发布页）后才回到设置页失败卡；更新器与 SHA-256 校验未改动。

---

# 第 7 轮追加（2026-12-22，全量验收 / 性能与资源 / 隐私审计 / 文档收尾；UI 仍标 v0.6.0）

## 范围与结论

* 本轮**默认不新增功能**：按设计稿与已有 10 张截图逐页复核，对全部状态、回退路径、性能/资源、隐私边界与工程文档做全量回归。
* 回归中发现并直接修复 **2 个实际问题**：
  1. **设置页错误提示条遮挡滚动内容**：错误条原先浮在 `viewTop` 顶点、内容从同一起点绘制且不留白，会盖住滚动到顶部的卡片。现错误条独占 `errH`（38 DIP，含 8 DIP 间隔共 46 DIP）的独立行，滚动视口从 `viewTop + errH` 开始，错误条绘制于视口上方不再遮挡卡片（截图 01）。
  2. **命名管道监听实例耗尽导致新 UI 回退轮询**：`TypeStatServer.exe` 的 `PipeListenProc` 用 `nMaxInstances=8` 反复 `CreateNamedPipeW`，而断开的 UI 连接只有在下次写通知失败时才会从 `g_pipeClients` 移除；连续开关 UI 8 次且无统计写入时，8 个实例全部被残留连接占用，第 9 个连接让 `CreateNamedPipeW` 每秒报 `ERROR_PIPE_BUSY(231)`，新 UI 只能退回 2s 轮询（日志出现大量 `pipe create failed err=231`）。现改为 `PIPE_UNLIMITED_INSTANCES`，客户端列表仍由既有上限 8 做 FIFO 淘汰（关闭最旧句柄），OS 实例与句柄占用保持有界。
* 其余边界保持不变：`--gdi` 回退、旧服务端无管道时 2s HTTP 轮询回退、管道实时刷新、125% / 150% DPI、浅/深主题、更新器 SHA-256 校验代码、既有 SQLite/事件格式与隐私承诺均未改动。
* 无新增端口、无新增第三方依赖；UI 不直接读写 SQLite/`events.dat`。

## 本轮改动文件

| 文件 | 改动 |
|---|---|
| `src/ui/ShellView.cpp` | 设置页错误条改为独立占位行，滚动区域下移，避免覆盖底部卡片 |
| `src/TypeStatServer.cpp` | 命名管道监听实例改为 `PIPE_UNLIMITED_INSTANCES`，保持 8 客户端 FIFO 上限 |
| `src/TypeStatLoader.cpp` | 右键菜单弹出前追加不敏感诊断日志 `tray menu: fg=<exe> canAdd=0/1`（只含进程名与布尔值） |
| `README.md` | 当前版本更新为 v0.6.0、安装包名 `TypeStat-0.6.0-win64.zip`、界面描述更新为 Win32 + Direct2D/DirectWrite（`--gdi` 回退 GDI+） |
| `docs/known-limitations.md` | 最后更新日期与第 7 轮变更记录 |
| `docs/release-notes-v0.6.0.md` | 本节 |
| 验收过程截图 | 本地归档，不随仓库提交（文档不引用截图路径） |

## 构建与静态检查

* 构建命令：`bash src/build.sh`（在 `/workspace` 下执行，Zig 交叉编译 x86_64-windows-gnu）。
* 结果：退出码 0，0 warning / 0 error；产物 `TypeStatCore.dll` 421,376 B、`TypeStatLoader.exe` 562,176 B、`TypeStatServer.exe` 1,693,184 B、`TypeStatUI.exe` 868,864 B、`TypeStatUpdater.exe` 598,016 B。
* 部署一致性：重部署后安装目录 `TypeStatServer.exe` 与本地构建 `dist/TypeStatServer.exe` SHA-256 一致（`9452266c8fc67e80…`），加载器与 UI 沿用本轮已核对哈希的构建。
* 静态扫描：源码与文档无模型占位符标记、无 OCR 乱码/替换字符、无错误注册表路径或重复段落；新增日志仅进程名/模式/计数/布尔值。

## 验收矩阵（Windows 11 22624 挂机宝，1024×768，最后恢复 100% 浅色 D2D；默认 `--dcrt` 以外的本机 D2D 路径与远程 DCRT 路径均复用同一套代码）

| 项目 | 结果 | 证据 |
|---|---|---|
| 设置页错误条（本轮修复） | 错误条独立成行，下方 SAC/白名单卡片不被遮挡，滚动内容完整 | 截图 01；`shellErr` 占位逻辑复核 |
| 旧版服务端（v0.5.15，无管道） | UI 连接管道失败后回退 2s HTTP 轮询：`livepipe: disconnected (fallback to HTTP polling)` / `ui live: pipe disconnected -> 2s HTTP polling fallback`，概览显示 7,112 字与「轮询刷新 · 回退」，追加事件约 2s 内刷新 | 截图 02；loader.log / update.log |
| 暂停 / 恢复 | API 暂停后顶部徽章「统计已暂停」+ 概览暂停 Banner + 设置页开关开启；恢复后消失；托盘提示日志 `tray tip updated: paused=1/0` | 截图 03、04；server/loader.log |
| 服务停止 / 重启 | `--stop` 后概览/应用/隐私/设置四页离线卡与紧凑 Banner 正常、状态栏回退；「查看启动方式」6 行帮助模态打开/关闭正常；重启 `TypeStatLoader` 任务后自动恢复在线与 2,380 数据 | 截图 05–11；loader.log `tray icon removed ok=1` |
| 更新失败 / 重试 | 代理设为 `127.0.0.1:1` 触发失败卡：红色原因、详情、重试更新/网络设置/发布页齐全；随后代理清空、白名单 5 项、暂停=0 | 截图 12；`SETTINGS3` |
| 权限不足（真实普通令牌） | 临时标准用户启动加载器副本（真实 `TokenElevation=0`），管理员 UI 显示橙色「加载器权限不足」Banner；「权限自检」跳设置页显示加载器普通权限与 6 项真实自检结果 | 截图 16、17；`r7_lowprep/clean` 输出 |
| SAC 强制 / 关闭 | 临时将 `HKLM\...\CI\Policy\VerifiedAndReputablePolicyState` 置 1 重启 UI：概览红色 SAC Banner + 设置页「当前：强制开启」「打开安全中心」；恢复 0 重启后 Banner 消失并出现系统通知气泡 | 截图 13–15 |
| 首次引导（首次 / 再次 / 已有配置） | 清空标记与配置/事件后首次启动显示「欢迎使用 TypeStat」引导（隐私承诺 2×2、默认 4 应用、SAC 提示、开始统计）；点击后写 `Onboarded=1` 并进入概览；恢复非默认配置/数据后无标记启动自动补标跳过；已有标记再次启动直接跳过 | 截图 26–29；`OLD/NEW_ONBOARDED=1` |
| 空数据 / 空白名单 | 移除 5 项白名单后设置页显示「白名单为空」及提醒模式说明；清空数据后概览 0/0/0 与空状态、应用页空状态、隐私页空数据均正常；恢复备份后 2,380 | 截图 30、33–35；API `SETTINGS_EMPTY` / `SUM_AFTER_CLEAR` |
| 清空二次确认（取消 / 确认） | 点击「清空统计数据」弹确认框，取消后数据保持 9,492 不变；再次确认后 API summary 全 0，白名单 5 项保留 | 截图 31、32；`SUM_AFTER_CLEAR` |
| 托盘左键 | 最小化 UI 后向加载器发送 `WM_TRAY` 左键消息：主窗口还原、置前，UI 进程仍为单实例 | 截图 24；`AFTER_CLICK iconic=False FGpid=7368 uicount=1` |
| 托盘右键菜单 | 前台为未入白名单 `charmap.exe` 时三项「添加当前应用到白名单 / 查看统计 / 退出」，日志 `canAdd=1`；前台为已入白名单/壳进程时两项，`canAdd=0`；选中第一项后日志 `tray add (menu): charmap.exe`、白名单 5→6、系统气泡反馈「已添加「charmap.exe」，立即生效」；移除后不重启加载器，菜单再次三项（`reload 6 -> 5` 后 `canAdd=1`） | 截图 18–23；loader.log |
| 托盘气泡只提醒一次 / 点击加入 | `charmap.exe` 首次前台提醒气泡「「charmap.exe」未启用统计，点击此提示添加到白名单」；点击气泡消息（`NIN_BALLOONUSERCLICK`）后日志 `tray add (balloon): charmap.exe`、白名单 6 项，移除后回 5 项；同一运行内重复前台不再提醒（按 `g_prompted` 每应用一次） | 截图 18、19；loader.log |
| 托盘退出 | 菜单选中「退出」→ 加载器 `tray icon removed ok=1` 并停止服务退出，UI 保持；重启 `TypeStatLoader` 任务后服务/加载器恢复新 PID，API 正常 | 截图/日志；`AFTER_EXIT` 与重启输出 |
| 管道残留客户端修复（本轮修复） | 连续强制结束 8 个 UI 留下 8 个失效连接后启动第 9 个 UI：修复后服务器不再 `pipe create failed`，日志 `pipe client connected (8)`（FIFO 淘汰最旧），新 UI 状态栏恢复「实时刷新 · 管道」 | 截图 25；server.log 新运行段 0 条失败、update.log `livepipe: connected` |
| 125% / 150% DPI | 125% 设置页单列重排、文本清晰可滚动；150% 概览单列、设置页滚动到底显示 SAC/关于等末尾卡片，无裁切、重叠、单字孤行 | 截图 36–40 |
| 浅色 / 深色 / 运行时切换 | 深色概览/应用/设置配色正常；运行中改回浅色并广播 `WM_SETTINGCHANGE` 即时重绘，无需重启 | 截图 41–44 |
| `--gdi` 回退 | 日志 `ui backend=gdi (forced)`，旧 v0.5.15 GDI+ 界面正常加载并显示 2,380 数据与 7 天柱状图 | 截图 45；update.log |
| 最终正常状态 | 100% 浅色 D2D、2,380 数据、白名单 5 项、状态栏「实时刷新 · 管道」、版本 v0.6.0；无通知遮挡 | 验收记录 46 |

## 性能与资源结果（Windows 11 22624，100% D2D，UI 主窗口正常显示；单位为 MB / 毫秒）

| 场景 | CPU（占总时间） | 工作集 WS（起→止，峰值） | 句柄（起→止，峰值） | GDI / USER 峰值 | 线程 |
|---|---|---|---|---|---|
| 基线进程 | — | UI 20.87 / PM 15.18；Loader 5.42；Server 4.11 | UI 328；Loader 145；Server 103 | UI 20 / 22 | UI 10；Loader 1；Server 3 |
| 空闲 10s | 31.2 ms（0.31%） | 20.87 → 21.16（峰 21.16） | 329 → 319（峰 332） | 20 / 22 | 10 |
| 概览悬停 5s | 0 ms（0%） | 21.16 → 21.18（峰 21.18） | 319 → 325（峰 334） | 20 / 22 | 10 |
| 设置页滚动+悬停 8s | 62.5 ms（0.75%） | 21.19 → 21.31（峰 21.40） | 327 → 327（峰 327） | 20 / 22 | 10 |
| 页面切换 12 次 | 31.2 ms（0.44%） | 21.31 → 21.41（峰 21.41） | 327 → 373（峰 373，含子进程/壳层瞬时） | 20 / 22 | 10 |
| 持续上屏 12s（12 批，共 156 事件 / 6,748 字） | 406.2 ms（0.98%，含 12 次测试子进程启动） | 21.41 → 21.54（峰 21.63） | 377 → 474（峰 474，测试子进程瞬时） | 20 / 23 | 10 |
| 主题切换 8 次 | 15.6 ms（0.17%） | 21.56 → 21.50（峰 21.57） | 462 → 459（峰 477） | 20 / 22 | 10 |
| 最小化/恢复 10 次 | 78.1 ms（1.30%） | 21.50 → 21.54（峰 21.63） | 459 → 432（峰 459） | 20 / 25 | 10 |
| 采样后空闲 8s | 0 ms（0%） | 21.54 恒定 | 432 → 404（回落） | 20 / 23 | 10 |
| 修复后空闲 45s（新 UI） | 125 ms（约 0.28%，15s 采样累计） | 24.72（启动稳定后；首采样 28.67） | 稳定在 340→362（无单调增长） | 18 / 23 | 12 → 10 |
| UI 关闭清理 | 3s 内进程退出（`uiAlive=False`），Loader/Server 保持运行；重开 UI 句柄 290–334、WS 约 29 MB（启动后回落） | — | — | — | — |

* 资源复用/清理审计：`D2DBase` 画刷按颜色缓存、文本格式按字号×2/字重/字体缓存、文本测量上限 512 整表清空；主题切换与 `EndDraw` 失焦（D2DERR_RECREATE_TARGET）释放重建；`Resize` 仅同步 RT 尺寸，`WM_PAINT`/`WM_SIZE` 不重建资源；DCRT 每帧 `BindDC` 复用同一 RT；退出时 `TsLive::Stop` 停止管道线程、`TsShell::Shutdown` 释放 D2D 工厂/字体/画刷，`CoUninitialize` 与加载器 `NIM_DELETE` 均执行。实测无持续内存/句柄增长与闪烁。
* 启动/退出：UI 退出后进程与线程全部消失，COM/管道线程随进程回收；加载器退出日志 `tray icon removed ok=1`，服务随之停止；重启由计划任务恢复。

## 隐私审计结论

* 全量源码检索（`TypeStatUI.cpp`、`src/ui/*`、`TypeStatLoader.cpp`、`TypeStatServer.cpp`、`TypeStatCore.cpp`、`TypeStatUpdater.cpp`）：
  * 除设置页输入框粘贴路径的 `OpenClipboard/GetClipboardData(CF_UNICODETEXT)`（配合 `GetKeyState(VK_CONTROL)` 仅判 Ctrl+V）外，**没有** `GetWindowText`、`WM_GETTEXT`、读取剪贴板/按键序列/输入内容/窗口标题的代码；
  * 加载器仅用 `QueryFullProcessImageNameW` 取进程名（不读窗口标题），`GetClassNameW` 仅用于既有挂钩诊断（只取类名）；
  * 新增 `tray menu: fg=%s canAdd=%d` 日志只包含进程名与布尔值；气泡文案只含 exe 名与添加结果；管道载荷仍只有 `v/ev/seq/added/tick`，无输入内容、字符内容或窗口标题；
  * UI 不访问 SQLite 与 `events.dat` 内容：仅读取 `config.ini`（`ConfigLooksPristine` 只读判断）、`server.json`、事件文件大小（`HasExistingSetup`），自检临时探针 `\.ui_selfcheck.tmp` 以 DELETE_ON_CLOSE 打开后即关；
  * UI 网络请求仅 `WinHTTP` 本机 `127.0.0.1`（token 来自 `server.json`），唯一外部请求仍是既有更新检查；服务端监听 `127.0.0.1` 随机端口；管道 SDDL 仅当前用户 + SYSTEM，`PIPE_REJECT_REMOTE_CLIENTS`，未新增端口或外网请求；更新器 SHA-256 校验代码未改。
* 结论：**隐私边界保持原承诺**，未发现输入内容、按键序列、剪贴板、窗口标题进入日志/管道/HTTP/SQLite/界面。

## 遗留问题与人工确认项

### 轻微 / 环境限制
* 测试机 `EnableLUA=0`（提权令牌），权限不足用临时标准用户启动加载器副本复现；未在真实低权限主机上验证管理员应用被跳过的数值差异。
* 测试镜像无 `windowsdefender:` 协议/安全中心应用，SAC 段「打开安全中心」验证的是应用内手动提示回退；SAC 评估模式（值 2）未单独截图，强制模式（值 1）已测。
* 托盘图标默认收进溢出面板，tooltip 以 `NIM_MODIFY` 成功与 `tray tip updated: paused=1/0` 日志验证（屏幕截图项见第 6 轮备注）。
* 设置页外部变更（托盘/API 直接改白名单等）最长 10s 轮询刷新；设置页自身动作与暂停/恢复/统计实时通知均即时刷新。清空确认时 UI 线程同步等待本地重置与重新拉数，画面可能短暂停留旧帧（实测 <2s），数据正确。
* 测试用系统通知气泡曾遮挡截图右下角，已优先选择无遮挡截图；通知为系统层残留，与应用无关。

### 发布状态（已同步）
* `README.md`、`docs/release-notes-v0.6.0.md`、`docs/known-limitations.md`、`latest.json` 已同步 v0.6.0；`TypeStat-0.6.0-win64.zip` 已生成并计算 SHA-256，发布包与 `latest.json` 已上传 GitHub Releases（预发布/内测未签名）。
* `TypeStatServer.exe`（`TS_SERVER_VER`）与 `TypeStatUpdater.exe`（`TS_UPD_VER`）已统一为 `0.6.0`，Loader/Core 增加同版本常量并记录到启动/调试日志；UI 保持 `0.6.0`；管道协议版本仍为 `1`，更新器 SHA-256 校验逻辑未改。
* 加载器新增的诊断日志 `tray menu: fg=... canAdd=...` 保留为正式诊断日志（仅进程名与布尔值，不含敏感内容）。

## 清理结果

* winbox 临时计划任务 `TypeStatAdmin`（含本轮测试脚本）已卸载；恢复原有 `TypeStatLoader` / `TypeStatEdgeTest` / `TypeStatTypeTest` 三个任务，`TypeStatLoader` 保持运行。
* 测试用户 `tstest` 与副本目录 `C:\TypeStatLow` 已删除；无残留测试进程。
* 清理 `C:\Windows\Temp` 下本轮临时脚本/截图/日志、备份 `ts_backup_r7`、旧版服务 `ts_old` 与 `TypeStatServer-0.5.15.exe`、`r7_perf` 日志等；系统通知残留不在应用目录内。
* 恢复状态：`AppsUseLightTheme=1`（浅色）、UI 100% D2D 正常窗口、`Onboarded=1`、`AutoCheck=1`、`newapp=notify`、`proxy=`、`mirror=ghproxy`、白名单 5 项（`chrome.exe/msedge.exe/notepad.exe/winword.exe/powershell.exe`）、`VerifiedAndReputablePolicyState=0`；数据恢复为 2,380 字（`events.dat` 1,440 B）；加载器/服务/UI 重新运行，管道连接与状态栏正常。

---

# v0.6.0 发布（2026-12-22，内测 / 未签名）

## 版本常量与范围

* 当前版本统一为 **0.6.0**：`TS_SERVER_VER`、`TS_UI_VER` / `TS_UI_VER_W`、`TS_UPD_VER`、`TS_LOADER_VER`、`TS_CORE_VER`、`README.md`、`deploy/README.txt`、`latest.json`、本发布说明与 `docs/known-limitations.md`。
* 历史版本引用（如回退路径 `v0.5.15`）保持不变；管道协议版本 `TS_LIVE_PIPE_VER=1` 与事件格式不变；更新器 SHA-256 校验逻辑未改。
* 未新增功能、端口或第三方依赖；UI 仍不直接读写 SQLite / `events.dat`，隐私边界不变。

## 发布包与清单

* 产物：`dist/TypeStat-0.6.0-win64.zip`，大小 **2,054,983 字节**，SHA-256：
  `24e567070604403a0ebbf136bbdd79dc6ccc316abbb2660baac1652beb1b269c`。
* 包含：`payload/` 下 5 个运行文件（`TypeStatLoader.exe`、`TypeStatServer.exe`、`TypeStatUI.exe`、`TypeStatCore.dll`、`TypeStatUpdater.exe`）与默认 `config.ini`，以及根目录 `install.ps1`、`uninstall.ps1`、`verify.ps1`、`README.txt`、`LICENSE`。
* 排除：`events.dat`、`stats.db`、`server.json`、运行日志、测试配置与临时文件；5 个二进制均未签名。
* `latest.json` 已更新到 `0.6.0`，`download_url` 指向 v0.6.0 Release 的 `TypeStat-0.6.0-win64.zip`，`sha256` / `size` 与包一致，`page_url` 指向 `releases/tag/v0.6.0`；随根目录入库并作为 Release 资产上传。
* 过程验收截图不进入仓库，文档不依赖这些截图路径。

## 构建与启动验证

* 构建：`bash src/build.sh` 退出码 0，0 warning / 0 error；`bash deploy/package.sh --skip-build` 通过未签名检查并出包。
* 部署：winbox（Windows 11 22624）安装目录 5 个二进制替换为本次构建产物。
* 版本显示：界面顶部与状态栏显示 `v0.6.0` / `v0.6.0 · D2D`；`server.json` 与 `/api/health` 返回 `"version":"0.6.0"`；`loader.log` 记录 `loader version 0.6.0`；`TypeStatUpdater.exe` / `TypeStatCore.dll` / `TypeStatLoader.exe` / `TypeStatServer.exe` 内版本串为 `0.6.0`。
* 管道：服务端 `pipe listening name=TypeStatUI` / `pipe client connected (1)`，客户端 `livepipe: connected` / `ui live: pipe connected`，状态栏显示「实时刷新 · 管道」并更新至最新数据 2,405 字。
* 轮询回退：停止加载器与服务后，客户端日志 `livepipe: disconnected (fallback to HTTP polling)` / `ui live: pipe disconnected -> 2s HTTP polling fallback`，界面显示「统计服务未运行」与状态栏「轮询刷新 · 回退」；重启加载器后自动重连管道并恢复数据。
* GitHub Release 以 **pre-release** 发布（内测、未签名），资产为 `TypeStat-0.6.0-win64.zip` 与 `latest.json`。
