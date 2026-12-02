# 微软拼音打字统计工具 · 阶段一交付

**连接方案对比 + TSF/IME 调研 + 架构建议 + 决策清单**

> 版本 v0.1 ｜ 2026-12-01 ｜ 适用目标：Windows 11 + 新版微软拼音（TSF 文本服务，非 IMM32 兼容模式）
> 本文只做调研与设计，不含业务代码。所有 PowerShell 片段均为**运维/连接命令**，不是产品实现。

---

## 0. 结论摘要

1. **连接**：推荐 **OpenSSH Server（控制面）+ scp（产物/日志）+ 会话内 Agent（交互面）+ RDP（仅人工首配与视觉复核）**。若挂机宝没有可用入站端口，追加 **cloudflared 反向隧道**（出站 443）作为降级通路。理由：CLI 幂等、低带宽、与桌面会话解耦，且我这台沙箱**没有图形栈、apt 刷新超时、装不了 RDP 客户端**，RDP 只能当旁路而不是主控。
2. **TSF 有一件必须先讲清的事**：TSF 的所有"能看到文本"的接口（`ITfTextEditSink`、`ITfThreadMgrEventSink`、`ITfCompartmentEventSink`）**都是进程内、且只对已被加载/激活的组件生效**。官方 API 里**不存在**"第三方在进程外旁听微软拼音上屏"的能力。调研的 5 个开源输入法（水杉/青简/Nova/PIME/小狼毫）全部是"自己就是输入法"，没有一个做"统计别人的输入法"——这本身就是最强的证据。
3. **因此，"统计微软拼音"与"不用任何注入/钩子"这两条硬约束在当前 Windows 上是互斥的**。这不是工程难度问题，是架构边界问题。需要你在 §4 的 **D3/D4** 里做一个明确取舍。
4. **推荐架构 C（混合：TSF 进程内采集 + 独立 Server 聚合）**，并把"**加载器**"和"**统计路径**"拆成两件事：统计路径 100% 走 TSF 事件；加载器有三种可选实现（自研 TIP / 全局钩子仅作加载 / AppInit）。
5. **工程上建议分两跳落地**：阶段 2a 先做"自研 TSF TIP 骨架"把整条链路（采集→聚合→持久化→CLI→隐私验证）跑通，零注入、零合规风险；阶段 2b 再加"微软拼音观察模式"（换加载器，采集/聚合/CLI 完全复用）。这样即使 2b 被否，2a 也是可交付产品。
6. **隐私上有一条硬不变量必须在代码评审里卡死**：**文本永不出采集进程**——DLL 内当场折算成字符数，IPC 只传 `{app_id, len, ts, flags}`。这条比"不落盘"更强，直接消灭了 90% 的泄露面。

---

## 1. 我这边的环境基线（已实测，非推测）

| 项 | 实测结果 | 对方案的影响 |
|---|---|---|
| OS / 权限 | Ubuntu 24.04，root | 可以装包、可以起后台进程 |
| SSH 客户端 | OpenSSH_9.6p1 | √ 主控方案可用 |
| scp / sftp | 可用 | √ 产物与日志传输可用 |
| rsync / sshpass | **未安装** | scp 够用；密码登录无法脚本化 → 必须走密钥 |
| 任意 TCP 出网 | √ 已连通 `github.com:22`、`1.1.1.1:53` | SSH 直连挂机宝**理论上可行**（前提是挂机宝有可达端口） |
| 图形栈 | 无 X server（有 Xvfb/xdotool/scrot/ImageMagick） | RDP 要跑在 Xvfb 里，体验差、带宽高 |
| RDP 客户端 | **未安装**；`apt-get update` 跑了 4m55s 未完成（超时终止） | × 不能把"RDP 驱动"当主方案 |
| Python | 3.11，pip 可用（PyPI 可达） | 首连可用 paramiko 兜底密码登录，随后立刻切密钥 |

> 结论：**方案设计不能依赖"在沙箱里开图形界面点鼠标"**。任何需要 GUI 的操作，都应该变成"挂机宝侧一次性配置 + 之后纯 CLI"。

---

## 2. 任务一：连接方案

### 2.1 先把需求拆成 5 类能力

| 能力 | 具体动作 | 频次 | 要求 |
|---|---|---|---|
| C1 远程命令 | 跑 cmake/msbuild、regsvr32、启停 Server、跑测试 | 每天几十次 | 幂等、可脚本、有退出码 |
| C2 文件传输 | 传 DLL/EXE/脚本上去，拉日志/DB/ETW 下来 | 每天几十次 | 二进制安全、可断点、可校验 |
| C3 长任务 | 首次装 VS Build Tools（数 GB）、全量构建 | 每周几次 | 断连不中断、能看进度 |
| C4 交互驱动 | 在**用户桌面会话**里模拟真实按键、截图 | 每次验收 | 必须进 session 1，不能是 session 0 |
| C5 桌面保持 | 让会话一直存在，IME 状态不丢 | 常驻 | 断 RDP 不掉会话、重启能自恢复 |

> **C4 是最容易被低估的一条**：SSH 服务跑在 **session 0**，`SendInput` 在 session 0 里发出去的键**到不了用户桌面**。所以"SSH 里直接调 SendInput"必然失败——必须有一个跑在 session 1 的常驻 Agent。

### 2.2 候选方案矩阵

**先看"能不能干这五件事"**（能力维度，★ 越多越合适）：

| # | 方案 | C1 远程命令 | C2 文件传输 | C3 长任务 | C4 交互驱动 | C5 会话保持 |
|---|---|---|---|---|---|---|
| A | **OpenSSH Server**（系统可选功能） | ★★★★★ | ★★★★★ | ★★★★★ | × session 0 隔离 | 无关 |
| B | **WinRM / PS Remoting** | ★★★★☆ | ★★★☆☆ | ★★★★☆ | × | 无关 |
| C | **RDP（xfreerdp + Xvfb）** | ★☆☆☆☆ | ★★☆☆☆ | × | ★★★★★ | ★★★★★ |
| D | **第三方远控**（ToDesk / 向日葵） | ☆ | ★★☆☆☆ | × | ★★★★☆ | ★★★★☆ |
| E | **反向隧道 + A**（cloudflared / Tailscale / ngrok） | ★★★★★ | ★★★★★ | ★★★★★ | 同 A | 同 A |
| F | **SMB / FTP / HTTP 文件服务** | × | ★★★★☆ | × | × | × |
| G | **Ansible / Salt**（over A 或 B） | ★★★★★ | ★★★★☆ | ★★★★★ | × | × |

**再看"要付什么代价"**（约束维度）：

| # | 方案 | 前提条件 | 安全考量 | 资源开销 | 挂机宝侧额外配置 | 沙箱可行性 |
|---|---|---|---|---|---|---|
| A | OpenSSH | Win11 + 管理员；**需可达端口** | 密钥认证、禁密码、限源 IP、非 22 端口 | 极低（常驻 ~10MB） | 装能力 + 起服务 + 防火墙 | √ 最佳 |
| B | WinRM | 启用 PSRemoting；非域需 TrustedHosts 或 HTTPS 证书 | 非域下 NTLM/Basic 配置易踩坑；5985 明文 | 低 | `Enable-PSRemoting` + 防火墙 | × 需 pywinrm/pwsh |
| C | RDP | 3389 可达；专业版以上 | 暴露 3389 风险高；凭据管理麻烦 | 中高（图形编码 + 带宽） | 开 RDP + 建用户 | × 装不上客户端 |
| D | 第三方远控 | 装客户端 + 注册账号 | 数据过第三方服务器，**隐私项目不建议** | 中 | 装客户端 | × 无 GUI |
| E | 隧道 | **只需出站 443**；cloudflared 需 tunnel token | token 等同凭据；quick tunnel 域名随机 | 低 | 放一个 exe + 计划任务 | √ 可行 |
| F | 文件服务 | 开共享 / 端口 | SMB 445 高危，常被运营商封 | 低 | 开共享 | × 仅作补充 |
| G | Ansible | 依赖 A/B 先通 | 同 A/B | 中 | 同 A/B | × 原型期过重 |

**图例**：★ 越多越合适；× 表示不具备该能力；C1-C5 定义见 §2.1。

**结论**：**A 是唯一同时满足 C1-C3 的方案，E 是它在"无入站端口"时的等价替代；C4 任何方案都补不了，必须靠会话内 Agent；C/D/F/G 不进入主方案。**

### 2.3 推荐方案

> **主链路：A（OpenSSH）+ 会话内 Agent（补 C4）+ RDP（人工旁路）**
> **无入站端口时：E（cloudflared 反代 SSH）+ A**
> **不用：C 作为主控、D（第三方远控）、F（SMB）**

具体分工见下图（源文件：`assets/01-connection-topology.svg`）：

![图 1 · 连接拓扑](assets/01-connection-topology.svg)


**为什么是它**（针对"Linux 沙箱 + Win11 挂机宝 + CLI 驱动 + TSF 编译注册验证"）：

1. **只有 SSH 能同时满足 C1/C2/C3**：regsvr32、cmake、`sc query`、`taskkill`、`Get-Content -Wait` 全是天然 CLI；RDP 做这些要么点鼠标要么开终端窗口，无法幂等。
2. **带宽友好**：挂机宝通常上行小、延迟高。SSH 一次构建日志几百 KB；RDP 同样时长要几 MB 且对丢包敏感。
3. **断连不中断**：装 VS Build Tools 这种 30 分钟起步的操作，RDP 一断就前功尽弃；SSH 里跑 `Start-Process -Wait` 或计划任务都能扛住。
4. **注册/验证天然分离**：TSF 注册（`regsvr32` + HKLM 写）在 session 0 就能完成；**验证**必须回 session 1，由 Agent 做。这条链路把"特权操作"和"桌面操作"干净地分开了，也让最小权限更好做。
5. **沙箱侧零图形依赖**：我这台机器装不了 xfreerdp（apt 索引超时），但 SSH 是系统自带且已实测可用。
6. **可复现**：所有步骤可写成脚本进仓库，换一台挂机宝 20 分钟重建。

### 2.4 网络形态分支（这一步需要你先告诉我属于哪种）

| 形态 | 特征 | 用哪条 | 你要做的额外动作 |
|---|---|---|---|
| **N1 公网 IP + 可加端口** | 面板能开 22/2222 | 直连 SSH | 防火墙放行，最好只放行我这台沙箱的出口 IP（若固定） |
| **N2 只有 RDP 端口映射**（挂机宝最常见） | 只给了一个 `IP:端口 → 3389` | 先用 RDP 一次性开 SSH，再把 22 也映射出去；**或**直接上 cloudflared | 面板加一条端口映射，或允许装 cloudflared |
| **N3 完全无入站**（NAT 后，只能出站） | 不能加映射 | **cloudflared 反向隧道**（Windows 主动出站 443） | 装 cloudflared + 一个 tunnel token（我给你创建步骤） |
| **N4 有面板 Web 控制台** | 网页 VNC/串口 | 用它做首配，之后同 N1 | 网页里贴命令即可 |

> 注意：**不建议**把 RDP 直接暴露公网长期开着：3389 是全网扫描第一目标，且挂机宝常被用来跑灰产，一旦被撞库会牵连你的测试环境。若必须开，至少改非标端口 + 强密码 + 限制源 IP。

### 2.5 逐步引导（每步都写清"你做 / 我做 / 怎么验证 / 失败怎么办"）

#### Step 0 · 环境体检（**你先做**，5 分钟）

在挂机宝上按 `Win+X` → "终端(管理员)"，整段粘贴，把输出贴回给我：

```powershell
$os = Get-CimInstance Win32_OperatingSystem
"OS      : $($os.Caption) $($os.Version) build $($os.BuildNumber)"
"Arch    : $env:PROCESSOR_ARCHITECTURE"
"User    : $env:USERNAME"
"IsAdmin : $(([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))"
"---- 监听端口 ----"
Get-NetTCPConnection -State Listen -EA SilentlyContinue | Where-Object LocalPort -in 22,3389,5985,5986 |
  Select-Object LocalAddress,LocalPort | Format-Table -Auto
"---- OpenSSH ----"
Get-WindowsCapability -Online -Name OpenSSH.Server* -EA SilentlyContinue | Select-Object Name,State | Format-Table -Auto
Get-Service sshd -EA SilentlyContinue | Select-Object Name,Status,StartType | Format-Table -Auto
"---- 输入法 ----"
Get-Process ChsIME,ctfmon,TextInputHost -EA SilentlyContinue | Select-Object Name,Id,SessionId | Format-Table -Auto
(Get-ItemProperty 'HKCU:\Software\Microsoft\InputMethod\Settings\CHS' -EA SilentlyContinue).EnableCompatibilityMode
"---- 会话 ----"
query session
```

**我要看的三件事**：① 是否有管理员；② 22 端口是否已在监听 / OpenSSH 能力是否已装；③ `EnableCompatibilityMode` 是否为 0（非兼容模式）、`ChsIME.exe` 是否在跑。

#### Step 1 · 开 SSH（**你执行**，我提供命令）

```powershell
# 1) 安装并启动（Win11 自带可选功能，离线也可用 DISM 源）
Add-WindowsCapability -Online -Name OpenSSH.Server~~~~0.0.1.0
Set-Service -Name sshd -StartupType Automatic
Start-Service sshd

# 2) 防火墙（装完通常已有 OpenSSH-Server-In-TCP，确认一下）
Get-NetFirewallRule -Name *ssh* -EA SilentlyContinue | Select-Object Name,Enabled,Direction,Action

# 3) 默认 shell 换成 PowerShell（否则 ssh 进来是 cmd，后续脚本全是转义地狱）
New-ItemProperty -Path "HKLM:\SOFTWARE\OpenSSH" -Name DefaultShell `
  -Value "C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe" -PropertyType String -Force

# 4) 端口（可选，建议非 22）
(Get-Content C:\ProgramData\ssh\sshd_config) -replace '^#?Port .*','Port 2222' | Set-Content C:\ProgramData\ssh\sshd_config -Encoding ascii
Restart-Service sshd
```

> 若 `Add-WindowsCapability` 报 0x800f0954（组策略/WU 源问题），改用：
> `DISM /Online /Add-Capability /CapabilityName:OpenSSH.Server~~~~0.0.1.0`

#### Step 2 · 放公钥（**二选一，你定**）

- **方式 A（推荐，最干净）**：我在沙箱生成 ed25519 密钥对（纯本地，不联网），把**公钥**贴给你，你在挂机宝执行：

```powershell
$key = 'ssh-ed25519 AAAA...你的公钥... typestat@linux-sandbox'
$f = "$env:ProgramData\ssh\administrators_authorized_keys"   # 管理员账户必须用这个文件
if (!(Test-Path $f)) { New-Item -ItemType File -Path $f -Force | Out-Null }
Add-Content -Path $f -Value $key -Encoding ascii
icacls $f /inheritance:r /grant "Administrators:F" /grant "SYSTEM:F"
Restart-Service sshd
```

- **方式 B（你不想手动贴）**：你把 `IP:端口` + 用户名 + 密码给我，我用 Python `paramiko` 登录、自动投放公钥、改 `sshd_config`（`PasswordAuthentication no`），随后**只用密钥**。密码不写盘、不进仓库、不写日志。

> 我更建议 A：本项目本身就在做"隐私零落盘"，第一颗扣子就按这个标准来。

#### Step 3 · 首次连接验证（**我做**）

```bash
ssh -o BatchMode=yes -o ConnectTimeout=10 -p 2222 <user>@<host> \
  'powershell -NoProfile -Command "whoami; (Get-Host).Version.ToString(); [System.Environment]::OSVersion.Version.ToString()"'
```

**通过标准**：`whoami` 返回目标账户、PowerShell 版本 ≥5.1、退出码 0、**无需输入密码**。

> 经验：远程命令里**尽量不写 `$` 变量**。默认 shell 是 PowerShell 时，外层会先展开一次，`$PSVersionTable` 会被本机替换掉。要复杂逻辑就写成 `.ps1` 用 `-File` 调，别在命令行里堆转义。

再跑一次"写读回路"确认 C2 通：

```bash
echo ok > /tmp/probe.txt
scp -P 2222 /tmp/probe.txt <user>@<host>:C:/ts/probe.txt
ssh -p 2222 <user>@<host> 'powershell -NoProfile -Command "Get-Content C:\ts\probe.txt; (Get-FileHash C:\ts\probe.txt -Algorithm SHA256).Hash"'
```

#### Step 4 · 固化配置（**我做**，产物给你审）

- 沙箱侧 `~/.ssh/config` 建别名 `winbox`（HostName/Port/User/IdentityFile/ServerAliveInterval=30）
- 挂机宝侧 `C:\ts\` 目录结构：`build/ bin/ logs/ scripts/ tests/`
- 一份 `bootstrap.ps1`：目录、防火墙、编码、时间同步、日志轮转，全部幂等

#### Step 5 · 长任务与构建环境（**你确认后我做**）

两条路线，需要你选（见 D2）：

- **路线 1（推荐给最终验证）**：挂机宝装 **VS Build Tools 2022**（`winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools"`），远程 `cmake -G "Visual Studio 17 2022" -A x64` 构建。产物与最终环境完全一致。
- **路线 2（推荐给日常迭代）**：Linux 侧 `mingw-w64` 交叉编译（纯 COM，不用 ATL/WRL），`scp` 上传后 `regsvr32`。迭代 10 秒级，但存在 ABI/头文件差异风险，**最终仍要用路线 1 复验一次**。

#### Step 6 · 桌面会话保持（**关键，见 2.6**）

#### Step 7 · 装会话内 Agent（**我做**，你确认计划任务）

```powershell
# 只在用户登录时运行，保证在 session 1
schtasks /Create /TN TypeStatSessionAgent /TR "C:\ts\bin\SessionAgent.exe" /SC ONLOGON /RL LIMITED /IT /F
schtasks /Run  /TN TypeStatSessionAgent
```

Agent 是**测试夹具**，不是产品：它只做三件事——收命名管道指令、`SendInput` 真按键、截图。生产版本不安装它。

#### 能力自检：五条命令跑通，才算"连接可用"

| 能力 | 沙箱侧执行 | 通过判据 |
|---|---|---|
| 远程编译 | `ssh winbox 'cd C:\ts\build; cmake --build . --config Release'` | 退出码 0 + 产物 mtime 更新 |
| 注册 TSF DLL | `ssh winbox 'regsvr32 /s C:\ts\bin\x64\TypeStat.Tsf.dll'` | `reg query "HKCR\CLSID\{...}"` 有键 |
| 启动 Server | `ssh winbox 'Start-Process C:\ts\bin\TypeStat.Server.exe -WindowStyle Hidden'` | `typestat status --json` 返回 `ready` |
| 执行测试 | `ssh winbox 'C:\ts\bin\TypeStat.Ctl.exe test --case V1 --via session-agent'` | 退出码 0 + 返回 JSON 断言结果 |
| 传产物/日志 | `scp -P 2222 .../TypeStat.Tsf.dll winbox:C:/ts/bin/x64/`；反向拉 `logs\*.log` | 两端 SHA256 一致 |

> 这五条跑通，才叫"连接方案可用"。跑不通就回到 2.8 排障表，不要往下走。

### 2.6 桌面会话怎么保住（这是"Win11 微软拼音上屏验证"的成败点）

三个坑，逐个说：

1. **session 0 隔离**：sshd 是服务，跑在 session 0。`SendInput`/`SetForegroundWindow` 在 session 0 里对用户桌面**无效**（不是权限问题，是窗口站/桌面隔离）。→ 所以必须有 SessionAgent 跑在 session 1，SSH 只负责"触发"它（命名管道跨会话、同用户可通）。
2. **RDP 断开 ≠ 注销**：直接关 RDP 窗口，会话进入 `Disc` 状态，进程继续跑，IME 状态保留。但**不要点"注销"**，也不要用面板的"重启会话"按钮。稳妥做法：
   ```powershell
   query session                 # 找到你的会话 ID
   tscon <ID> /dest:console      # 把会话踢回物理控制台，之后断 RDP 也不影响
   ```
3. **重启后要能自恢复**：挂机宝断电/迁移很常见。需要
   - 自动登录（`Autologon.exe` 存 LSA secret，**不要**把密码明文写 `AutoAdminLogon` 注册表）；
   - 登录后自动拉起 Agent（`ONLOGON` 计划任务）+ 自动切到微软拼音（`Set-WinDefaultInputMethodOverride` 或 `ActivateLanguageProfile`）；
   - 关掉睡眠/休眠/屏保（`powercfg /change standby-timeout-ac 0`）。
   
> **判定标准**：`query session` 里始终有一个 `Active` 或 `Disc` 的 session 1，且 `Get-Process ChsIME` 在该 session 内。这条不满足，后面所有验收都不可信。

### 2.7 安全基线（挂机宝是公网资产，别裸奔）

- SSH：**只密钥**、`PasswordAuthentication no`、非 22 端口、`AllowUsers` 限定、失败锁定（`fail2ban` 不适用 Windows，用防火墙规则+强密钥即可）
- 凭据：私钥只存沙箱 `~/.ssh/`，权限 600；密码只在首连那一次的内存里；**任何文件、日志、仓库里都不出现密码**
- RDP：非必要不开；开则改端口 + 限源 IP + 强密码 + 开 NLA
- 挂机宝侧建议单开一个 `typestat` 测试账户做日常操作，管理员只在注册 TSF 时用（`regsvr32` 必须管理员）
- 所有脚本进 Git，**脚本里不写死 IP/用户/密码**，走参数或环境变量

### 2.8 常见故障速查

| 现象 | 根因 | 处理 |
|---|---|---|
| `Connection timed out` | 端口没映射 / 防火墙拦 / NAT 只放了 3389 | 换 3389 端口试 `nc -vz host 3389`；面板加映射；或走 cloudflared |
| `Connection refused` | sshd 没起 / 端口改错 | 面板 Web 控制台里 `Get-Service sshd`、`netstat -ano \| findstr :22` |
| `Permission denied (publickey)` | 公钥放错文件（管理员必须用 `administrators_authorized_keys`）/ ACL 不对 | 按 Step 2 重设 ACL：只留 Administrators + SYSTEM |
| 登录后是 `cmd`，脚本全乱 | `DefaultShell` 没设 | Step 1 第 3 条 |
| 中文输出乱码 | 控制台代码页 | 脚本开头 `chcp 65001`；`[Console]::OutputEncoding=[Text.Encoding]::UTF8`；文件用 `-Encoding utf8` |
| `regsvr32` 返回 `0x80070005` | 不是管理员 / UAC 提权未生效 | 用管理员账户登录 SSH；或 `schtasks /RU SYSTEM` 里执行 |
| TIP 注册了但输入法列表里没有 | 只写了 `HKCR\CLSID`，没 `AddLanguageProfile`/没 enable | 用 `ITfInputProcessorProfiles::AddLanguageProfile` + `EnableLanguageProfile`；注销重登 |
| 注册成功但打字没反应 | 64/32 位 DLL 不匹配 | 同时编 x64 + x86；`regsvr32` 分别注册 |
| SSH 里 SendInput 没效果 | session 0 隔离 | 用 SessionAgent（见 2.6） |
| RDP 断开后任务全停 | 点的是"注销"不是"断开" | `tscon <ID> /dest:console` |
| 系统提示"输入法不可用" | 兼容模式 / ctfmon 异常 | 关兼容模式；`Get-Process ctfmon`；必要时重启 `TextInputHost` |

### 2.9 我认为有风险 / 前提不满足的方案（明确说）

| 方案 | 问题 | 替代 |
|---|---|---|
| **RDP 作为主控** | 沙箱无 GUI 且装不上客户端；断连即断任务；带宽敏感 | SSH 主控 + RDP 仅旁路 |
| **第三方远控**（ToDesk/向日葵） | 流量过第三方、需要账号、CLI 能力≈0；隐私项目形象上有硬伤 | SSH + cloudflared |
| **WinRM over HTTP** | 非域环境要 `TrustedHosts`，等于关掉身份校验；5985 明文 | SSH；或 WinRM over HTTPS + 自签证书 |
| **SMB 共享传文件** | 445 高危、常被运营商封 | scp |
| **AppInit_DLLs 做注入** | 现代 Windows 默认要求 AppInit DLL 必须签名（`RequireSignedAppInit_DLLs`），未签名 DLL 根本不加载；改了要重启；Defender 重点监控 | 见 §3.4 的加载器选项 |
| **把 3389 长期暴露公网** | 撞库/勒索首选目标 | 改端口 + 限源 IP + 用完即关 |

---

## 3. 任务二：TSF/IME 调研

### 3.1 先讲边界：TSF 到底能不能"旁听"微软拼音

三条硬事实，决定了后面所有设计：

**事实 1：TSF 文本服务是进程内 COM 组件，只在被"激活"时由 TSM 加载进目标进程。**
微软文档原文：*"A text service is implemented as a COM in-proc server that registers itself with TSF… A text service never interacts directly with an application. All communication passes through the TSF manager."*[1] 键盘 TIP 的生命周期是 `ITfTextInputProcessorEx::ActivateEx` → 注册 `ITfKeyEventSink` → 收 `ITfThreadMgrEventSink` → 在 `ITfTextEditSink::OnEndEdit` 里看编辑结果。**这一整套的前提是"你就是当前输入法"**。

**事实 2：能读到文本的接口都挂在 `ITfContext` 上，而 `ITfContext` 只存在于宿主进程内。**
`ITfTextEditSink` 必须用 `ITfSource::AdviseSink` 挂到某个 `ITfContext` 上[2]；`OnEndEdit` 回调里拿到的是一个**只读 cookie**，可以用它 `GetTextAndPropertyUpdates` / `GetRange` / `GetText` 把增量读出来（要**改写**才需要再开 edit session）[3]。跨进程没有等价的订阅点——TSF 没有"全局 commit 广播"这种东西。

**事实 3：现有 IME 的 ETW provider 只记录 UI/命令级事件，不含上屏文本。**
抽样两个（Win11 26100 上抓的 manifest）：`Microsoft-Windows-IME-TCTIP`（`imTcTip.dll`）只有 `EAIME_UI_InvokeCommandStart/End`、`CandUIProcess_Info`；`Microsoft-Windows-IME-CandidateUI`（`mscand20.dll`）只有 `OnKeyDownStart/End`、`MovePageStart/End`[11]。**没有"commit 了哪些字"的字段**。完整 provider 清单要在目标机 `logman query providers` 枚举确认，但从 manifest 语义看，这条路只能当"候选窗活跃"信号，不能当计数源。

> **推论**：一个第三方程序想在**不成为当前输入法**的前提下，拿到微软拼音的 commit 文本，只有三类物理路径：
> ① 进到目标进程里（注入/加载器）；② 读目标进程的 UI（UIA/MSAA）；③ 读输入栈（钩子/驱动/ETW）。
> 约束里排除了 ②③ 作主路径，那就只剩 ①。**这不是选型偏好，是唯一解。**

顺带一个反证：市面上能搜到的"微软拼音字数统计"工具（AHK 脚本、TrafficMonitor 插件那类），实现方式都是**用 UIA 去轮询微软拼音的候选窗**（靠 `ApplicationFrameWindow` 类名找窗口，读候选文本），作者自己都写了"打字太快可能漏字""系统小工具同名窗口会干扰"[15]。这恰好说明：**没有正规 API 可用，大家只能去 UI 层凑**。

### 3.2 开源项目逐个看（架构 / 统计路径 / 隐私 / 许可证）

| 项目（语言 / 许可证） | 进程架构 | 与"统计"相关的实现 | 可借鉴 | 不能碰 |
|---|---|---|---|---|
| **Microsoft SampleIME**[4]<br>C++ / **MIT** | 单 DLL，in-proc TIP | 无统计；但 `_IsKeyboardDisabled`、`OnEndEdit`、compartment 的范式最标准 | **可直接当骨架**（MIT 允许商用/闭源），注册表与生命周期写法最权威 | 无（保留版权声明即可） |
| **水杉 msime**[5]<br>C++ / **GPL-3.0** | `MetasequoiaImeTsf.dll`（in-proc）+ `MetasequoiaImeServer.exe`（out-of-proc，**命名管道**）+ watchdog + D2D 候选窗 + Inno 安装器 | 无专门字数统计；commit 路径完整 | 进程拆分、崩溃隔离、watchdog、IPC 分层、安装器脚本思路 | **代码一行都不能抄**（GPL 传染） |
| **青简 qingjian**[8]<br>Rust / **GPL-3.0** | TSF 前端 + 独立引擎进程 | 有"输入日志只写本机、可关闭可清空"的隐私开关；显式处理 `GUID_COMPARTMENT_KEYBOARD_DISABLED`（注释写明 Chromium 密码框走这条）[10] | 隐私开关的产品化设计、compartment 检查清单 | 代码不能抄 |
| **Nova nova-ime**[9]<br>C++/C# / **MIT** | "TSF 壳 DLL + 独立引擎 + WPF 候选窗"三进程 | 无统计 | **MIT，可复用**；三进程边界划分清晰 | 保留声明 |
| **PIME**[6]<br>C++ / **LGPL-2.1** | `libIME`（TSF 封装）+ `PIMETextService.dll` + 后端进程（Python/Node），命名管道通信 | 无统计 | 教科书级的"薄 DLL + 胖后端"分层；跨语言后端思路 | LGPL：动态链接可，改源码需开源 |
| **小狼毫 Weasel**[7]<br>C++ / **GPL-3.0** | `WeaselTSF.dll` + `WeaselIPC`（命名管道）+ `WeaselServer.exe` + `librime`(BSD-3) | 无统计 | IPC 命令集设计（`START_SESSION` / `PROCESS_KEY_EVENT` / `COMMIT_COMPOSITION`） | 代码不能抄 |

**一个共同点，也是本次调研最重要的发现**：这 6 个项目**全部是"自己就是输入法"**。没有任何一个实现"观察另一个输入法的上屏"。这不是巧合——是 TSF 的设计边界。

**另一个共同点**：除了 SampleIME，**全部采用"薄 DLL + 独立进程"**。原因很直白：TIP DLL 被加载进记事本、Chrome、VS Code、Explorer……任何一次崩溃都会带崩宿主。这条经验我们必须继承。

### 3.3 采集位置对比（4 种，含"能否统计微软拼音"这一列）

| 维度 | **A. DLL 内采集**（TIP 自己算+自己落库） | **B. 独立 Server 聚合**（DLL 只发事件） | **C. 混合**（DLL 采集 + Server 聚合 + 可选旁路） | **D. 进程外观察器**（注入进目标进程，挂 TSF sink） |
|---|---|---|---|---|
| 精度 | 最高（key + composition + commit 全在手） | 同 A（事件源相同） | 高（主路径精确，旁路补盲） | 高（拿到 edit range，但**拿不到按键**，粘贴/程序化写入难区分） |
| 兼容性 | 只在"激活本 TIP"的进程生效 | 同 A | 最广 | 覆盖所有加载到 DLL 的进程；UWP/AppContainer 受限 |
| **能否统计微软拼音** | ×（除非替换它） | × | √（靠 D 作采集点） | √ |
| 崩溃隔离 | × 差（DLL 崩=宿主崩；写库卡顿=打字卡顿） | √ 好（DB/IO 在 Server） | √ 好 | √ 好（DLL 仍要极薄） |
| 开发成本 | 低 | 中（IPC + 生命周期 + 单实例） | 高 | 中高（加载器 + 兼容性矩阵） |
| 资源开销 | 最低（无 IPC） | 极低（一个常驻 ~15MB + 管道） | 低-中 | 低（每进程一个薄 DLL） |
| 隐私风险 | 中（文本在宿主进程内存里流转） | **低（可做到文本不出进程）** | 低 | 中（注入本身敏感；但同样可做到只传长度） |
| 合规/杀软 | 干净 | 干净 | 干净 | 注意：注入/钩子会被 EDR 关注 |

> 注：D 的"精度"看似高，但有个致命细节——**观察者看不到按键**，所以"用户敲的"和"程序塞的/粘贴的"在 TSF 层是同一个 `OnEndEdit`。只能靠启发式（见 3.6）。

### 3.4 推荐架构

**推荐 C：分层混合，"采集/聚合/驱动"三段 + "加载器"可插拔。**

![图 2 · 推荐架构 C](assets/02-tsf-architecture.svg)


**四条不可协商的隐私不变量（写进代码评审 checklist）**：

| 编号 | 不变量 | 实现要点 |
|---|---|---|
| **P1** | **文本永不出采集进程** | DLL 内 `wcslen`/码点计数后立即 `SecureZeroMemory`；IPC 结构体只有 `{uint32 len; uint32 app_hash; int64 ts; uint32 flags}` |
| **P2** | **默认关闭即零足迹** | `HKCU\Software\TypeStat\Enabled=0`（缺省）→ 不加载 DLL、不启 Server、**不创建 DB 文件**、不写日志文件 |
| **P3** | **密码上下文三重排除** | ① `GUID_COMPARTMENT_KEYBOARD_DISABLED` 非 0 → 直接返回；② `GUID_COMPARTMENT_EMPTYCONTEXT` 非 0 → 返回；③ 窗口样式 `ES_PASSWORD` / UIA `IsPassword` 仅作兜底（不具备 TSF 层的强制力） |
| **P4** | **可一键抹除** | `typestat purge --all` 删 DB + WAL + 日志 + 注册表开关，10 秒内完成 |

**为什么是 C 而不是 A/B**：

- 不要 A：把 SQLite 写操作放进 Chrome 的 UI 线程旁边，是拿别人的打字流畅度赌我们的统计。
- 不要纯 B：B 解决不了"微软拼音"这一条（DLL 根本不会被加载）。
- C 的实质是：**B 的工程形态 + D 的加载方式**。B 的部分先做（阶段 2a），D 的部分后加（阶段 2b），两者共用同一套 Server/CLI/DB，切换成本≈0。

**"加载器"三个选项（这是唯一需要你拍板的技术取舍）**：

| 选项 | 做法 | 满足"微软拼音" | 满足"非钩子/UIA 主路径" | 风险 |
|---|---|---|---|---|
| **L-A 自研 TIP** | 注册自己的键盘 TIP 并设为当前输入法 | × | √ 纯 TSF | 用户得换输入法，验收标准要改 |
| **L-B 钩子仅作加载器** | `SetWindowsHookEx(WH_GETMESSAGE)` 把 DLL 送进进程；**统计完全走 TSF edit sink** | √ | 注意：取决于你对"主路径"的解释 | EDR/杀软告警；UIPI 限制（不能 hook 更高完整性进程）；需 x86/x64 双份 |
| **L-C 服务注入** | 从服务 `CreateRemoteThread`/`QueueUserAPC` 注入 | √ | 注意：同上，更"黑" | 更容易被杀软判为注入器 |

> **我的意见**：如果你的验收标准里"微软拼音"是硬的（看起来是），那只能 L-B，并且要在文档里把"**加载器 ≠ 统计路径**"讲清楚：钩子只负责把 200KB 的观察器送进进程，一旦进去就立刻卸载钩子回调，之后所有数据来自 TSF 的 `OnEndEdit`。这句话站得住，但**需要你确认这是你可以接受的解释**（D3）。
> 如果这句话你不能接受，那就走 L-A，同时把验收标准从"微软拼音"改成"任意 TSF 输入法（含自研）"，我按 L-A 交付（D4）。

### 3.5 为什么这套适合"Win11 微软拼音 + CLI 驱动"

1. **CLI 能直接驱动全链路**：`typestat enable` 写开关 → 下次进程启动加载；`typestat status --json` 给机器读；`typestat export --since today` 出 CSV 供我断言。全部无需 GUI。
2. **注册/卸载是纯注册表操作**：TIP 注册（HKLM/HKCR）+ `EnableLanguageProfile`，SSH 里一条命令，失败可回滚。
3. **采集点与验证点分离**：采集在目标进程，验证在 session 1 的 Agent，CLI 在 session 0 拉结果 —— 三者在同一台机器上通过管道串起来，正好对上"Linux 沙箱远程驱动"的形态。
4. **数据量极小**：一次 commit 一条 16 字节记录，一天 5 万字 ≈ 几千条，SQLite 秒级聚合，"今日/历史/趋势"都撑得住。

### 3.6 怎么验证"TSF3 下的上屏事件捕获"（含边界）

**先给结论：验证不能靠"看数字对不对"，要靠"构造可预期的输入序列 + 断言精确增量"。**

测试夹具设计：SessionAgent 用 `SendInput` 发**真实按键**（`wVk` + `MapVirtualKey` 拿扫描码）。
> 注意：**绝对不能用 `KEYEVENTF_UNICODE`/`VK_PACKET`**：那是绕过 IME 直接把字符塞给应用，测不到微软拼音，等于自己骗自己。

验证矩阵：

| # | 场景 | 操作序列 | 期望 | 观察点 |
|---|---|---|---|---|
| V1 | 中文基础 | 记事本输入 `nihao` + 空格 | +2（"你好"） | `OnEndEdit` 一次，range 长度 2 |
| V2 | 候选未上屏 | 输入 `nihao` 后按 `Esc` | **+0** | 只看到 composition 回滚，无 commit |
| V3 | 空输入框 | 空文档里点一下，直接 `Esc`/点别处 | **+0** | 不应产生 edit 记录 |
| V4 | 密码框（网页） | Chrome 打开本地 `type=password` 页面，输入 `nihao`+空格 | **+0** | `KEYBOARD_DISABLED` 非 0 应短路 |
| V5 | 密码框（系统） | `Win+R` → `runas /user:...` 的密码框 | **+0** | 同上 |
| V6 | 直通字符-英文模式 | `Shift` 切英文，输入 `abc123` | 按口径（见 D6），默认 **+6** | 无 composition，只有 edit insert |
| V7 | 直通字符-中文模式数字 | 中文模式下输入 `123` | 默认 +3（若开启"直接上屏"） | 可能走 commit，也可能直通 |
| V8 | 粘贴 | `Ctrl+V` 粘贴 100 字 | **+0**（默认） | edit range 大 + `GetLastInputInfo` 无按键 → 过滤 |
| V9 | 程序化写入 | 脚本 `SendMessage(WM_SETTEXT)` | **+0** | 无按键活性 → 过滤 |
| V10 | 中英混排 | `nihao` 空格 `abc` 回车 | +2 +3 | 两条记录，app 相同 |
| V11 | 应用区分 | 记事本打 10，Chrome 打 20 | 记事本 10 / Chrome 20 | `app_id` 取进程映像路径 hash（非窗口标题） |
| V12 | 重启保留 | 关 Server → 重启 → `status` | 数字不变 | SQLite 落盘 + WAL checkpoint |
| V13 | 默认关闭 | 全新用户，不 enable，打 100 字 | DB 文件**不存在** | `Test-Path` 断言 |
| V14 | 长文本/富文本 | Word/VS Code 里打 500 字 | 误差 0 | 分片 commit 的合并逻辑 |
| V15 | 快速连打 | 100 字/分钟连打 1 分钟 | 误差 ≤1% | 队列不丢、不阻塞 UI |

**"直通字符"为什么是最难的**：英文模式下字母根本不进 IME，是应用自己插入的；中文模式下半角数字/标点可能直通也可能走 commit。所以**口径必须先定**（D6），代码才知道怎么算。

**过滤粘贴/程序化写入的启发式**（观察器模式下唯一可行的手段）：
1. `GetLastInputInfo()` 的 tick 与 `OnEndEdit` 时间差 < 300ms → 视为"有输入活性"；
2. 单次 edit 的字符数 > 20 且无活性 → 判为粘贴；
3. `ITfEditRecord::GetTextAndPropertyUpdates(TF_GTP_INCL_TEXT)` 拿到精确 range，避免把整段文档当增量；
4. 记录 `flags` 位（`FROM_KEYBOARD` / `FROM_PASTE_SUSPECT` / `IN_PASSWORD_CTX`），出问题时可回溯口径。

> 这套是**启发式，不是判定**。产品上要说清楚："统计的是'经键盘产生的上屏字符数'，存在极小概率把程序化输入计入"。要不要接受这个误差，是产品决策（D6 附带）。

### 3.7 计数口径（必须你定，否则代码没法写）

| 问题 | 选项 | 影响 |
|---|---|---|
| 中文按什么算 | ① Unicode 码点 ② 汉字数（不含标点）③ "词"数 | 直接影响数字大小与用户预期 |
| 标点/空格/换行 | 计 / 不计 | 中文标点算不算"字" |
| 英文单词 | 按字母 / 按单词 | 与系统"输入洞察"口径对齐与否 |
| Emoji / 生僻字（代理对） | 按码点 / 按字形 | 影响 `len` 计算 |
| 删除/撤销 | 不回退（只增） / 净增 | "累计"语义 |
| 直通字符 | 计 / 不计 | 见 D6 |

### 3.8 许可证建议

| 用途 | 可以做 | 不能做 |
|---|---|---|
| **骨架代码** | 用 **SampleIME（MIT）** 直接改；用 **Nova（MIT）** 的进程划分 | — |
| **架构借鉴** | 读 **水杉 / PIME / 小狼毫 / 青简** 的分层、IPC 命令集、watchdog 设计，**用自己的话重写** | 复制任何 GPL-3.0 代码（水杉/小狼毫/青简）；GPL 会传染整个衍生作品 |
| **LGPL（PIME）** | 动态链接其二进制；参考其接口设计 | 静态链接或修改其源码后闭源分发 |
| **引擎** | 需要拼音引擎时用 **librime（BSD-3）** | 把 GPL 前端当库链进来 |
| **交付物** | 自研代码 + MIT 骨架 → 可闭源、可商用；`THIRD_PARTY_NOTICES` 列全 | 不写声明就用别人的代码 |

> 一句话：**架构可以学 GPL 项目，代码只能从 MIT 项目拿。** 本项目建议 SampleIME 做骨架，水杉做架构参照，PIME 做 IPC 参照。

### 3.9 风险清单

| ID | 风险 | 影响 | 概率 | 缓解 |
|---|---|---|---|---|
| **R1** | TSF 无法旁路 → 必须注入/钩子 | 与"纯 TSF"约束冲突，可能推翻方案 | 高（确定） | 提前拍板 D3/D4；L-B 只作加载器并留证 |
| **R2** | Win11 **记事本已 WinUI/打包化** | 注入可能被 AppContainer/打包策略挡住，验收第一项就挂 | 中 | 先用 `Get-Process notepad \| select Path,SessionId` 确认；备选：经典 `notepad.exe`（System32 下的旧版）或 `cmd`/`mspaint` 对照 |
| **R3** | Chrome 的 TSF 在 **browser 进程**，commit 经 IPC 到 renderer | 注入点选错就抓不到 | 中 | 原型期用 `Process Explorer` 看 `chrome.exe` 哪个进程加载 `msctf.dll` 且 CPU 有 IME 活动；只注入该进程 |
| **R4** | 杀软/EDR 把钩子/注入判为恶意 | 挂机宝上直接被杀 | 中高 | 只在测试机开；代码签名；提供"无注入模式"（L-A）降级；文档写明行为 |
| **R5** | 微软拼音版本差异（22H2/23H2/24H2/25H2） | 某些版本 commit 行为不同 | 中 | 锁定一个 build 做基线，其它版本只做 smoke |
| **R6** | 高频输入下 IPC/落库拖慢宿主 | 用户体感卡顿 | 中 | DLL 侧无锁环形队列 + 批量 flush；Server 侧批量事务；压测 V15 |
| **R7** | 多用户/快速切换用户 | Server 单实例串号 | 低 | 管道名带 SID；每用户一个 Server |
| **R8** | "今日"边界/时区/夏令时 | 跨天数字错 | 中 | 存 UTC 毫秒 + 写入时记本地 offset；查询按本地日切 |
| **R9** | 崩溃转储/ETW/事件日志泄露文本 | 违反隐私底线 | 低 | 关 WER 本地转储；不启用含文本的 ETW；异常处理里不清空缓冲要 review |
| **R10** | GPL 污染 | 商业/闭源交付受限 | 中 | 3.8 的清单进 CI 检查（`license-checker`） |

---

## 4. 需要你确认的决策点

> 这些我不替你决定，每条都给了选项和我的倾向。

| ID | 问题 | 选项 | 我的倾向 |
|---|---|---|---|
| **D1** | 挂机宝网络形态？ | N1 公网可加端口 / N2 只有 RDP / N3 无入站 / N4 只有 Web 控制台 | 先做 Step 0 体检再定；N2 居多，倾向 cloudflared |
| **D2** | 构建放哪？ | ① 挂机宝装 VS Build Tools（一致性好）② Linux mingw 交叉编译（快）③ 两者都做 | ③：日常 ②，验收前 ① 复验 |
| **D3** | **"钩子仅作加载器、统计走 TSF"这个解释你接受吗？** | 接受 → 走 L-B，能统计微软拼音 / 不接受 → 走 L-A，改验收标准 | 若"微软拼音"是硬指标，只能接受 |
| **D4** | 若 D3 不接受，验收标准是否可改为"任意 TSF 输入法（含自研）"？ | 可改 / 不可改 | 可改则风险最低 |
| **D5** | 计数口径（中文/标点/英文/Emoji/删除） | 见 3.7 六问 | 中文按码点、标点计、英文按字母、删除不回退 |
| **D6** | 直通字符（英文模式字母、半角数字）计不计？ | 计 / 不计 / 分开配置 | 计（否则"打字统计"名不副实） |
| **D7** | "今日"边界 | 本地 0 点 / 4 点（熬夜党）/ UTC | 本地 0 点 |
| **D8** | 数据保留与导出 | 永久 / 90 天 / 可配置；CSV / JSON | 永久 + CSV 导出 |
| **D9** | 是否需要多用户/多账户 | 单用户 / 全家桶 | 单用户（先） |
| **D10** | 首连方式 | A 我给你公钥你贴 / B 你给我密码我用 paramiko 投放 | A（更符合隐私基线） |

---

## 5. 我做的假设（若不成立请纠正）

1. "TSF3"我理解为 **Win11 新版微软拼音（TSF 文本服务实现，非 IMM32 兼容模式）**，不是一个具体版本号。
2. 挂机宝是 **Windows 11 专业版/企业版**（家庭版没有 RDP Server，会影响 Step 6）。
3. 你有**管理员权限**，且挂机宝**允许安装系统可选功能/服务**（否则 TSF 注册这一步根本做不了，项目不成立）。
4. 挂机宝**可以出站访问互联网**（装 Build Tools、cloudflared 需要）。
5. 你可以接受"测试期间在挂机宝上跑一个测试夹具 Agent"（仅测试用，不进生产）。
6. 验收用的 Chrome 是**桌面版**（不是 Edge WebView2 或 UWP 容器）。

---

## 6. 下一步（等你确认后我再动）

**阶段 2a（零注入，1-2 天）**：SampleIME 骨架 → 剥掉候选逻辑 → 只保留 commit 计数 → 接 Server/CLI → 跑通 V1/V2/V3/V11/V12/V13。这一跳交付的是"整条管道的正确性"，与微软拼音无关。
**阶段 2b（微软拼音，1-2 天）**：换加载器为 L-B，在记事本/Chrome 上跑 V1-V10。这一跳才是真正回答"能不能统计微软拼音"。
**阶段 3**：趋势图、速度（字/分）、热力图、导出。

我会在阶段 2 给出：改动文件清单、每个文件的职责、构建命令、注册/卸载脚本、验收脚本。**在 D1-D4 有答案之前，不动手写代码。**

---

## 参考

[1] Text Services Framework Architecture — https://learn.microsoft.com/en-us/windows/win32/tsf/architecture
[2] ITfTextEditSink interface — https://learn.microsoft.com/en-us/windows/win32/api/msctf/nn-msctf-itftexteditsink
[3] ITfTextEditSink::OnEndEdit — https://learn.microsoft.com/en-us/windows/win32/api/msctf/nf-msctf-itftexteditsink-onendedit
[4] Microsoft SampleIME (MIT) — https://github.com/microsoft/Windows-classic-samples/tree/main/Samples/IME/cpp/SampleIME
[5] 水杉输入法 msime-windows (GPL-3.0) — https://github.com/metasequoiaime/msime-windows
[6] PIME (LGPL-2.1) — https://github.com/EasyIME/PIME
[7] Weasel IPC 设计 — https://deepwiki.com/rime/weasel/4.2-inter-process-communication
[8] 青简 qingjian (GPL-3.0) — https://github.com/qingjian-team/qingjian
[9] Nova nova-ime (MIT) — https://github.com/fuxingliang/nova-ime
[10] 青简关于 `GUID_COMPARTMENT_KEYBOARD_DISABLED` 与 Chromium 密码框的提交说明 — https://github.com/Yukaii/qingjian/commit/5aff7ae03fa7b1cb0df1b656e1c022de09d420f2
[11] IME ETW provider 抽样（Microsoft-Windows-IME-TCTIP / CandidateUI）— https://detection.wiki/microsoft-windows-ime-tctip
[12] Microsoft 简体中文输入法（含"兼容性/以前版本"设置）— https://support.microsoft.com/zh-cn/windows/hardware/input-devices/microsoft-simplified-chinese-ime
[13] OpenSSH for Windows 安装 — https://learn.microsoft.com/en-us/windows-server/administration/openssh/openssh_install_firstuse
[14] predefined compartments（含 KEYBOARD_DISABLED/EMPTYCONTEXT）— https://learn.microsoft.com/en-us/windows/win32/tsf/predefined-compartments
[15] 现有"微软拼音字数统计"脚本的 UIA 轮询实现与其已知缺陷（漏字/窗口误判）— http://mp.weixin.qq.com/s?__biz=MzI1NjY2ODMxNw==&mid=2247483936&idx=1&sn=70b26195875fd42570866a0e5937b19c
