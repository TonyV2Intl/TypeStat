# TypeStat v0.5.2（内测版）

> 发布日期：2026-12-07 · 未签名 · 仅 Windows x64
> 修 26H2 反馈的「设置页缩放后显示不全」和「检查更新全部失败」。

## 修了什么

### 1. 高 DPI 下设置页显示不全

0.5.1 修好了窗口尺寸，但设置页仍是单列：200% 缩放时逻辑空间只有约 901×559，七张卡片要滚动三百多像素才看得全。

0.5.2 把设置页改成**自适应两列**：

- 内容宽度 ≥ 700 逻辑像素时：左列「软件更新 / 网络代理 / 数据保留期 / 新应用处理」，右列「统计开关 / 开机自启 / 统计的应用」。
- 200%（1920×1200，逻辑 960×600）实测：七张卡片**一屏全部显示**，无滚动条。
- 更窄的窗口（如 1024×768 @150%，逻辑 683×512）退回单列，右侧滚动条加宽到 6px，滚轮步长从 60 调到 90。
- 卡片高度整体压缩：软件更新 156→150、网络代理 94→90、单行卡片 72→68。
- 文案缩短，避免在两列窄卡片里被截断。

### 2. 检查更新全部失败

26H2 的日志里三条通道全挂：

```
manifest via jsDelivr failed: 连接被重置或中断 (12030)
manifest via GitHub  failed: 超时 (12002)
manifest via 镜像    failed: 超时 (12002)
```

两个根因：

1. **没有使用系统代理**。Clash / v2ray 开启「系统代理」后写的是用户级 IE 设置，而 WinHTTP 的 `DEFAULT_PROXY` 读的是机器级 `WinHttpSettings`，两者不互通。所以即使代理开着，更新请求仍然直连被墙。
2. **通道太少且有一个已停服**。`ghproxy.com` 早已停止服务，`cdn.jsdelivr.net` 在国内大面积被 RST。

修复：

| 改动 | 说明 |
|---|---|
| 自动读取系统代理 | `WinHttpGetIEProxyConfigForCurrentUser`，兼容 `host:port` 与 `http=host:port;https=...` 两种写法；手动填写的代理优先 |
| 清单通道扩到 8 条 | ghfast → gh-proxy → ghproxy.net → gh.llkk → raw.gitmirror → jsDelivr → fastly.jsdelivr → raw.githubusercontent |
| 下载镜像扩到 5 个 | ghfast / gh-proxy / ghproxy.net / gh.llkk / hub.gitmirror；直连 + 5 次镜像，每次都校验 size + SHA-256 |
| 错误汇总 | 不再只显示最后一个通道的错误，改为「更新通道均不可用（最后一个：…）」 |
| 失败提示 | 没填代理时提示去「网络代理」填 Clash 的 HTTP 端口；填了代理则提示清空重试或打开发布页 |

**注意**：0.5.1 及更早版本的检查更新走的是旧通道，在你当前网络下全部不可达，所以**这一次需要手动下载 0.5.2 覆盖安装**；从 0.5.2 起后续版本才能正常应用内更新。

## 验证

在 Windows 11 22624（1024×768）上，用「客户区固定为 901×559 / 683×512」模拟 200% / 150% 的逻辑空间：

| 项 | 结果 |
|---|---|
| 901×559（≈1920×1200 @200%） | 两列布局，七张卡片一屏显示，按钮文字完整，无滚动条 |
| 683×512（≈1024×768 @150%） | 单列 + 右侧滚动条，滚轮可滚到「统计的应用」与输入框 |
| 系统代理读取 | 注册表写入假代理 `127.0.0.1:9`，日志出现 `using system proxy: 127.0.0.1:9`，所有通道返回 12029，证明代理已生效 |
| 真实检查更新 | 测试机直连网络下成功读到清单，显示「已是最新版本 · 当前 v0.5.2」 |
| 通道可达性 | gh-proxy.com 0.6s、raw.githubusercontent 0.7s、jsDelivr 0.8s、fastly 4.1s、ghproxy.net 8.1s |

## 升级

- **0.5.1 用户**：这一次必须手动下载 zip，解压后运行 `install.ps1` 覆盖安装（旧版通道失效，应用内更新可能连不上）。
- 0.5.2 之后：设置页「检查更新」→「立即更新」即可。
- 数据目录 `C:\ProgramData\TypeStat` 不动，统计不丢。

手动下载（国内网络可加镜像前缀）：

- GitHub：`https://github.com/TonyV2Intl/TypeStat/releases/download/v0.5.2/TypeStat-0.5.2-win64.zip`
- 镜像：`https://gh-proxy.com/https://github.com/TonyV2Intl/TypeStat/releases/download/v0.5.2/TypeStat-0.5.2-win64.zip`

## 校验

`TypeStat-0.5.2-win64.zip` SHA-256：

```
2c564512ede59c5280eb3a515796845f4a2427555e5ceaf40894cec96eff87c1
```

大小：`1704616` 字节

Payload 内五个二进制的 SHA-256：

| 文件 | SHA-256 |
|---|---|
| `TypeStatLoader.exe` | `2866e8ae89c26a1ed6a4d651a567c79293774fa5057e4a210d7884cc83e3dded` |
| `TypeStatServer.exe` | `63834956c22bd7b35e5341ee3f277796aa29a423ff6e8b09d3eb76d530e5dae2` |
| `TypeStatUI.exe` | `f60735925bf936f908e98e62d8ae24bcf0ffbda0a37f0e74dfac53f8423c3e49` |
| `TypeStatCore.dll` | `7b1086001aaef5d6eeca7d5357ebccc13bd049ef1a60ee34a2665edfe7a9c8ef` |
| `TypeStatUpdater.exe` | `7a3d16bee78e9470c7a66af507ecd2472f054cca88676c5940b0d8494ec41d05` |
