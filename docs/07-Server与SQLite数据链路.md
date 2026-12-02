# 07 · v0.2：Server + SQLite，今日 / 历史 / 按应用

> 阶段：业务代码第二轮，承接 06，补齐服务端聚合与持久化
> 环境：Windows 11 22H2 **22624.1680（Insider Beta，正式版验收待补）** · 64 位
> 输入法：微软拼音（TSF3）· 宿主：记事本（WinUI3）

---

## 0. 结论

| 验收项 | 结果 |
|---|---|
| 独立聚合服务 `TypeStatServer.exe` | **通过**，随加载器启动、随加载器退出 |
| SQLite 持久化 | **通过**，`stats.db` 20 KB，WAL 模式，重启后数据不变 |
| 今日 / 昨日 / 7 天 / 全量 | **通过**，跨天用例逐项对上 |
| 按应用 / 按天 | **通过**，`notepad.exe`、`chrome.exe` 分列 |
| 增量入库幂等 | **通过**，同一文件连续导入两次：4 → 0 |
| 真实输入对账 | **通过**，服务端 = 原始事件 = 文档 27 字 |
| HTTP API | **通过**，`/api/summary` 与 CLI 输出一致 |
| 停止 | **通过**，217 ms 双进程退出，命名对象与 `server.json` 无残留 |

一句话：**v0.1 的"未交付"里，Server 侧聚合与 SQLite 持久化这一块已经补上；托盘 UI 仍是下一轮。**

---

## 1. 为什么把聚合拆成独立进程

DLL 注入在 Chrome、Word、记事本里，它只做两件事：采集事件、按 40 字节追加写 `events.dat`。SQLite 放在 Server 里，理由：

| 考虑 | 放在 DLL | 放在 Server |
|---|---|---|
| 体积 | 每个宿主多背 ~1 MB sqlite3 | 宿主零负担 |
| 写并发 | 每个宿主一个写连接，锁竞争/损坏风险 | 单写者 |
| 崩溃隔离 | 数据库异常会拖垮宿主 | 只影响服务进程 |
| 升级 | 要换 DLL、重启宿主 | 换 exe 即可 |

所以链路是"**DLL 只追加、Server 单写库**"，不是每个宿主各写各的。

## 2. 数据链路

![数据链路](assets/07-data-path.svg)
## 3. 数据模型

### 3.1 为什么是"小时桶"而不是逐条事件

记事本 27 个字的用例产生了 **54 条事件**（其中 40 条是 NOOP）。如果逐条入库：

- 重用户一天 1 万字符，按同样比例约 2 万条/天，一年 700 万行；
- 而"今日/历史/按应用"根本不需要单条事件，只需要可加总的桶。

因此按 `(hour_utc, app, kind)` 预聚合：

```sql
CREATE TABLE buckets(
  hour_utc INTEGER NOT NULL,   -- Unix 小时
  day      TEXT    NOT NULL,   -- 本地日期 YYYY-MM-DD（入库时计算）
  app      TEXT    NOT NULL,
  kind     INTEGER NOT NULL,
  chars    INTEGER NOT NULL,   -- 字符数累加
  cnt      INTEGER NOT NULL,   -- 事件条数累加
  PRIMARY KEY(hour_utc, app, kind)
) WITHOUT ROWID;
```

一天最多 `24 × 应用数 × 6 类事件` 行，实际远小于逐条事件。代价是**不能下钻到单次编辑**——目前不需要，若以后要"每分钟曲线"，把 `hour_utc` 换成 `minute_utc` 即可。

### 3.2 日期归属

`day` 在入库时按**本地时间**计算（`FileTimeToSystemTime` → `SystemTimeToTzSpecificLocalTime`），不是查询时算。这样历史数据不会因为以后改时区而整体漂移；代价是跨时区迁移的那一天会归到旧时区。列为已知边界。

保留期 365 天，服务启动时清一次：

```sql
DELETE FROM buckets WHERE day < strftime('%Y-%m-%d','now','localtime','-365 day');
```

### 3.3 入库游标

`meta` 表存 `ingest_offset`。每轮：

1. 取文件大小；若小于 offset（被 `--reset` 截断过）→ offset 归零；
2. 只读整数条 40 字节记录（末尾半条留到下一轮）；
3. 事务内 UPSERT，提交后推进 offset；
4. magic 不对的记录跳过，但 offset 照常前进，避免坏记录卡死。

同一文件连续导入两次：`added 4` → `added 0`，幂等。

## 4. API

服务只监听 `127.0.0.1`，端口随机，启动后写 `%ProgramData%\TypeStat\server.json`：

```json
{"pid":5944,"port":49349,
 "token":"<32 位十六进制>",
 "started":"2026-12-02T07:11:31","version":"0.2.0"}
```

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/summary?range=today` | 默认 today；可选 `yesterday` `7d` `30d` `all` |
| GET | `/api/health` | pid、uptime、ingest_offset、last_ingest |
| POST | `/api/reset` | 需 `X-TypeStat-Token`，清库 + 清 `events.dat` |
| POST | `/api/shutdown` | 需 token，测试用 |

返回结构：

```json
{"range":"today",
 "from":"2026-12-02","to":"2026-12-02",
 "totals":{"chars":27,"commit":15,"passthru":6,
  "bulk":6,"cancel":1,"pwd_skip":0,
  "noop":40,"events":54},
 "apps":[{"app":"notepad.exe","chars":27,...}],
 "days":[{"day":"2026-12-02","chars":27,...}]}
```

口径：

- `chars` = `commit + passthru`，即"打字量"；**粘贴（`bulk`）不计入**（v0.3 起，见 S12）：
  粘贴不是打字行为，混进来会让"今天打了多少字"失真。`bulk` 字段仍保留，供 UI 单独展示"粘贴 N 字"；
- `cancel` / `pwd_skip` / `noop` / `events` 是**条数**，不是字符数；
- `events` 含控制事件（如停止事件），所以会比"有效输入事件"多。

README 里会写清楚：UI 的"今日字数"取 `chars`，不要把 `events` 当字数。

## 5. 生命周期

```
TypeStatLoader.exe
  └─ CreateProcess("TypeStatServer.exe --parent <loaderPid>")
       └─ OpenProcess(SYNCHRONIZE, loaderPid)
            └─ WaitForMultipleObjects(parent, stop)
```

- 加载器正常退出 / `--stop`：置位 `Local\TypeStat.ServerStop`，服务 ≤ 200 ms 退出；
- 加载器被强杀：父进程句柄 signaled，服务同样退出；
- 服务端退出前删除 `server.json`、关闭数据库。

`--stop` 会同时置位 `Local\TypeStat.Stop` 与 `Local\TypeStat.ServerStop`，所以一条命令停整栈。

## 6. 验证

### 6.1 离线用例（合成事件，验证跨天）

构造 4 条记录：今天 10 上屏 + 5 直通 + 2 粘贴（notepad.exe），昨天 7 上屏（chrome.exe），共 160 字节。

| 检查 | 期望 | 实测 |
|---|---|---|
| 首次入库 | added 4 | `{"added":4,"offset":160}` |
| 二次入库 | added 0 | `{"added":0,"offset":160}` |
| today | commit 10 / passthru 5 / bulk 2 / chars 17 | 全部一致 |
| yesterday | commit 7 | 7 |
| all | chars 24 / apps 2 / days 2 | 24 / 2 / 2 |
| 7d | 含昨日 24 | 24 |
| SQLite 文件头 | `SQLite format 3` | 一致 |
| `--reset` | 今日 0，events.dat 0 字节 | 一致 |

### 6.2 真实输入（记事本 27 字）

| 来源 | commit | passthru | bulk | cancel | chars |
|---|---|---|---|---|---|
| `events.dat` 原始聚合 | 15 | 6 | 6 | 1 | **27** |
| SQLite / API | 15 | 6 | 6 | 1 | **27** |

`commit` 15 = 首轮上屏 8 + 焦点结算 5 + 切回后 2；与 06 报告的 27 字一致。

- `server.json` 在加载器启动后 **350 ms** 生成；
- HTTP `/api/summary` 与 CLI `--query` 输出逐字段一致；
- 服务端进程重启后（pid 5944 → 8020）再查，commit/passthru/bulk 不变；
- `events` 从 54 变 55：多出的是停止时 DLL 记的 `TK_STOP` 控制事件，`chars` 不受影响。

### 6.3 停止与残留

| 检查 | 实测 |
|---|---|
| `--stop` 到双进程退出 | **217 ms** |
| `TypeStatLoader.exe` | 已退出 |
| `TypeStatServer.exe` | 已退出 |
| `Local\TypeStat.Stop` | 已销毁 |
| `Local\TypeStat.ServerStop` | 已销毁 |
| `server.json` | 已删除 |
| `stats.db` / `events.dat` | 保留（数据，不是残留） |

---

## 7. 这一层的边界与决策点

### 已按默认实现（可改）

| 编号 | 事项 | 当前选择 | 理由 |
|---|---|---|---|
| S1 | 聚合粒度 | 小时桶 | 满足今日/历史/按应用，行数可控 |
| S2 | 保留期 | 365 天 | 一年足够看趋势；启动时清理 |
| S3 | 服务形态 | 加载器子进程 | 不开机自启、不注册 Windows 服务，符合"默认关闭时零存在感" |
| S4 | 端口 | 随机 + `server.json` | 避免固定端口冲突；UI 读文件即可 |
| S5 | 写接口鉴权 | 随机 token | GET 仅回环可读；写操作要 token，防网页 CSRF |
| S6 | 时区 | 入库时定日期 | 历史不随之后改时区漂移 |

### 需要你确认

| 编号 | 事项 | 选项 | 我的建议 |
|---|---|---|---|
| S7 | 保留期是否 365 天 | 180 / 365 / 永久 | 365；后续在设置里可调 |
| S8 | `events.dat` 体积 | 本用例 27 字产生 54 条事件、2160 B（约 80 B/字，其中 40 条是 NOOP）；重用户 1 万字/天 ≈ 0.8 MB/天 | Release 版关闭 NOOP 落盘（只留计数事件），可降 70%+；保留 `-v` 调试开关 |
| S9 | 托盘 UI 形态 | A. Server 同源网页（托盘打开默认浏览器）· B. 原生 Win32 窗口 · C. WebView2 | 先 A（零依赖、当天可出）；要"托盘弹窗"体验再上 C |
| S10 | 开机自启 | 不注册 / 计划任务 / Run 键 | 不默认；安装时让用户勾选 |
| S11 | GET 是否也要 token | 否（仅 loopback）/ 是 | 否；本机进程能读的只是数字，没有内容 |

---

## 8. 下一步

1. **托盘 UI（③）**：按 S9-A 做一版本地页面，读 `/api/summary`，托盘菜单"打开统计"；
2. **E3 签名链路（②，可与 UI 并行）**：测试证书先把"签名 → 加载 → 启动"跑通；SAC 强制模式需要另一台可回滚的机器/快照；
3. **正式版 Win11 补三样本对账（④）**；
4. **送测 Defender / 火绒 / 360（⑤）**，作为发版门禁。

---

## 附：本轮新增/修改

| 文件 | 说明 |
|---|---|
| `src/TypeStatServer.cpp` | 新增：增量入库、SQLite、HTTP API |
| `src/sqlite3.c` / `sqlite3.h` | SQLite 3.46.0 合并源码 |
| `src/common.h` | 新增数据库/服务命名常量 |
| `src/TypeStatLoader.cpp` | 启动/停止服务子进程；32 位宿主失败缓存 |
| `src/build.sh` | 增加 sqlite3.o 与 Server 链接 |
| `tests/t_server.ps1` | 五阶段数据链路测试 |
| `docs/assets/07-data-path.svg` | 数据链路图 |
