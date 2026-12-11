# TypeStat 0.5.15

## 修了什么

### 打开应用后头几个字符偶尔少计

消息通道原来有一道看门狗：

```cpp
static bool TsfActive(ThreadState* ts) {
    return ts->state == 2 && ts->tsfCounted && (GetTickCount() - ts->lastTsfChar) < 30000;
}
...
if (TsfActive(ts)) return;      // TSF 报过字符，消息通道闭嘴 30 秒
```

它的假设是「TSF 一旦能工作，就整条会话都交给它」。但真机日志说明这个假设不成立：

```
flush#1 app=notepad.exe n=1 tsf=2
```

打开记事本后立刻连打 2 个字符：

1. 第一个字符落在 TSF context 建立**之前** → TSF 没计到，但消息通道收到了它的 `WM_CHAR`（n=1）；
2. TSF 这时计到了字符，看门狗立即把消息通道压住；
3. 后一个字符只由 TSF 计到（tsf 累计 2）；
4. 200ms 后对账：`tsfDelta(2) >= n(1)`，判定「TSF 已经计满」，不补；
5. 结果总数 2 —— 但其中 TSF 的 2 个和消息通道的 1 个**不是同一批字符**，第一个字符永远补不回来。

两条通道各自覆盖了不同的时间窗，看门狗让它们错位了。

**改法**：

- 删掉 `TsfActive` 这道拦截，所有字符一律进 200ms 待确认队列；
- `ThreadState` 增加 `tsfChars`（TSF 累计字符数）与 `pendingTsfChars`（入队快照）；
- 到点按 `pendingChars - (tsfChars - pendingTsfChars)` 补差额，而不是「整批丢弃 / 整批保留」；
- 新增 `flush#1 app=... n=... tsf=...` 诊断行，可直接看出每批两条通道各贡献多少。

## 真机验证

| 场景 | 编辑器实际字符 | 统计 |
| --- | --- | --- |
| 记事本，逐字符输入（间隔 120ms） | 10 | 10 |
| 记事本，连续输入 5 个（紧接着上一批） | 累计 15 | 累计 15 |
| Edge 文本框，连续输入 10 个 | 10（页面标题 `TS-TEST-10`） | 10 |

Edge 那轮的日志是 `flush#1 n=10 tsf=10`：两条通道读到完全相同的 10 个字符，差额 0，不补，也没有重复计数。

记事本连续输入那轮 `n=2 tsf=2`，同样对得上。

## 说明

`TsfActive` 的看门狗语义（TSF 沉默 30 秒后把消息通道放回来）不再需要：消息通道现在始终在工作，只是按差额补足，TSF 沉默时 `tsfDelta = 0`，全部由消息通道补上，效果等价且更精确。
