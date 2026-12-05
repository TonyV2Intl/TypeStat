# TypeStat v0.4.0（内测版）

> 发布日期：2026-12-06 · 未签名 · 仅 Windows x64

TypeStat 是一个只统计「打了多少字」的小工具。采集走 TSF，在输入法上屏的那一刻记一个字符数；不保存任何输入内容，只把计数写进本机 SQLite。

## 这个版本有什么

**核心统计**

- 今日 / 昨日 / 累计字数，按应用拆分
- 白名单统计，默认 Chrome / Edge / 记事本 / Word
- 密码框排除（Chrome / Edge 识别键盘禁用状态；Word 密码框进不了 TSF 链路）
- 托盘菜单：查看统计、暂停 / 恢复、添加当前应用、退出

**v0.4 新增**

- **历史视图**：统计页顶部切换「今日 / 近 7 天 / 近 30 天 / 全部」，卡片与应用列表联动刷新
- **按应用趋势**：点击应用行进入详情页，展示该应用在当前范围里每天的字数，可返回
- **图表自适应**：≤ 16 个数据点用柱状图，> 16 个自动转折线；悬停显示「某月某日：N 字」并高亮
- **深色模式**：跟随系统 `AppsUseLightTheme`，监听 `WM_SETTINGCHANGE` 实时切换，标题栏一并适配
- **窗口位置记忆**：退出时保存位置与大小，启动恢复；坐标不在当前屏幕工作区内时回退居中，避免拔掉副屏后窗口丢失
- **空态提示**：没有数据时图表与列表居中显示说明，不再留白
- **设置页**：白名单管理、保留期、开机自启、暂停 / 恢复（本机 HTTP 接口，带访问令牌）

## 安装

下载 `TypeStat-0.4.0-win64.zip`，解压到任意目录：

```powershell
powershell -ExecutionPolicy Bypass -File install.ps1 -AutoStart
```

- `-AutoStart` 开机自启；不想要可以去掉
- 管理员程序也要统计：管理员 PowerShell 执行 `install.ps1 -AutoStartElevated`
- 自定义目录：加 `-InstallDir "D:\Apps\TypeStat"`
- 安装完自动自检，托盘出现图标即成功

**升级**：先停掉旧实例，再对同一目录重跑 `install.ps1`。若提示文件被占用，关闭 Chrome / Word 等宿主后重试。

## 卸载

```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```

默认保留 `C:\ProgramData\TypeStat` 的统计数据；连数据一起删加 `-PurgeData`。

## ⚠️ 未签名警告

本版本的 4 个二进制**都没有 Authenticode 签名**，`Get-AuthenticodeSignature` 结果为 `NotSigned`。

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
- 不联网：聚合服务只监听 `127.0.0.1` 的随机端口，令牌保护写接口，不上传任何数据
- 数据位置：`C:\ProgramData\TypeStat`（`events.dat` / `stats.db` / `server.json`），卸载默认保留

## 已知限制

1. **仅 64 位宿主**：32 位程序不计数，这是线程钩子加载方式的硬约束。
2. **粘贴不计**：只统计输入法上屏与键盘直通；粘贴单独记为 `bulk`，不进主数字。单字符粘贴会算 1 字（事件层无法与按键区分）。
3. **依赖 IME 行为**：只对微软拼音做过逐字对账；五笔、双拼、第三方输入法需重新核对。
4. **加载器权限必须 ≥ 宿主**：管理员权限运行的程序需要加载器同样提权。
5. **单用户单会话**：多账号同时登录会共用数据库，可能重复计数。
6. **只统计白名单程序**：默认 4 个，可在 `config.ini` 或托盘菜单增删。
7. **DLL 驻留宿主**：正常停止会随钩子卸载；加载器被强杀时残留到宿主退出。
8. **正式版 Windows 11 未验证**：目前只在 22624.1680（Insider Beta）上测过，23H2 / 24H2 正式版待补；Windows 10 未验证。
9. **杀软未送测**：全局钩子 + 进程内注入的行为与部分安全软件启发式重合，可能误报。

完整清单见 [`docs/known-limitations.md`](known-limitations.md)。

## 包内容

```
TypeStat-0.4.0-win64/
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
    config.ini
```

不包含测试脚本、测试证书、`events.dat` / `stats.db` / `server.json` 等运行时数据，也不包含 PDB 符号。

## 校验

`TypeStat-0.4.0-win64.zip` SHA-256：

```
4aa00354e64a36c17332f990e37143a947b4469b16e844dccf4b282469071953
```

Payload 内四个二进制的 SHA-256：

| 文件 | SHA-256 |
|---|---|
| `TypeStatLoader.exe` | `c07310cc92fa07ffc0b080487482a43629e7d6c219da6a6306ad6f9589517d1f` |
| `TypeStatServer.exe` | `80a5618d5beb65b6b32ea62bcbf5f7f3a07bb310ab3701ebf3dc8723ce87ff2a` |
| `TypeStatUI.exe` | `dbbe07e88788519a85f312f67045ebcfc5a9f6a61bc094bf366f7283885148e7` |
| `TypeStatCore.dll` | `0c62b1be8a5c88fb973578156c22e880acfa547e5aec8778636f71750ca5a7e3` |

## 从 v0.3.0 升级

- 直接覆盖安装即可，数据库结构兼容（仅新增 `idx_buckets_app_day` 索引，启动时自动创建）
- v0.4 起发布二进制不再包含 `TYPESTAT_UI_*` 测试钩子；统计与隐私行为不变
- 版本号：`0.4.0`（服务端 `/` 页面、界面状态栏、`server.json` 均可查看）
