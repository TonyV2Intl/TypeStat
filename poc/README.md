# PoC 源码说明

本目录是"加载方式 + 上屏判定"两个 PoC 的全部源码。**不含业务代码**。

## 文件

| 文件 | 作用 | 状态 |
|---|---|---|
| `tsfprobe.cpp` | TSF 探针 DLL。挂 `ITfTextEditSink`，用 `GUID_PROP_COMPOSING` 状态机判定上屏，`GUID_COMPARTMENT_KEYBOARD_DISABLED` 判密码框 | 现行 |
| `hookldr.cpp` | **全局**窗口钩子加载器（`dwThreadId=0`） | 仅作对照，产品不用 |
| `hookldr2.cpp` | **线程级**窗口钩子加载器（按 PID 逐线程） | 推荐的加载方式 |
| `injector.cpp` | 远程线程注入（`CreateRemoteThread`） | 已作废，仅留档 |
| `tsfprobe_v1_字符启发式.cpp.bak` | 第一版：用字符类别（ASCII/CJK）猜上屏 | 已作废 |

## 编译（Linux 沙箱，zig 自带 mingw-w64 头文件）

```bash
ZIG=~/.local/bin/zig   # 或 pip 安装的 ziglang 包内路径

# 探针 DLL
$ZIG c++ -target x86_64-windows-gnu -shared -O2 -o tsfprobe.dll tsfprobe.cpp \
    -lole32 -loleaut32 -luuid -luser32 -lkernel32 -ladvapi32

# 加载器
$ZIG c++ -target x86_64-windows-gnu -O2 -municode -o hookldr.exe  hookldr.cpp
$ZIG c++ -target x86_64-windows-gnu -O2 -municode -o hookldr2.exe hookldr2.cpp -ladvapi32
```

## 运行

```powershell
# 线程级（推荐）：只 hook 指定 PID
hookldr2.exe C:\ts\poc\tsfprobe.dll <目标PID> 120

# 全局（对照）：会注入所有同桌面 GUI 进程
hookldr.exe C:\ts\poc\tsfprobe.dll 120
```

日志：`C:\ProgramData\TypeStat\tsfprobe.log`（DLL 侧，只含计数）、`hookldr2.log`（加载器侧）。

## 两个必须知道的实现坑

1. **`TF_PROPERTYVAL` 的 mingw 定义是过时的**（`GUID guidId` 而非 `VARIANT varId`），直接传会被系统写越界。本代码自己定义了 `TF_PROPERTYVAL2`。
2. **`GUID_PROP_ATTRIBUTE` / `GUID_PROP_COMPOSING` / `GUID_COMPARTMENT_*` 在 mingw 头里只有声明没有实体**，链接会 undefined。本代码在文件头按 SDK 的 `msctf.idl` 值自行定义。

## 已验证的结论（详见 `docs/05-加载方式与上屏判定报告.md`）

- 钩子能加载进记事本与 Chrome；全局钩子会波及 14 个进程，线程级钩子可控。
- `UnhookWindowsHookEx` 不释放已映射的 DLL。
- 微软拼音**不使用**标准 `TF_DA_ATTR_INFO`（返回 `attr=30`），`TF_ATTR_INPUT` 判据无效。
- `GUID_PROP_COMPOSING` 判据有效，计数与文本长度精确对账。
- `GUID_COMPARTMENT_KEYBOARD_DISABLED` 在 Chrome/Edge 密码框上 100% 置位。
