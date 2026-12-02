#!/usr/bin/env bash
# run_task.sh —— 在 Win11 挂机宝的 Session 1（真实桌面）执行一个 PowerShell 脚本
#
# 为什么需要它：sshd 跑在 Session 0，SendInput/窗口操作到不了用户桌面。
# 必须通过「交互式计划任务」(/it) 落到 Session 1。
#
# 用法：
#   run_task.sh <任务名> <远端ps1路径> <输出文件名> [超时秒数] [附加参数]
# 例：
#   run_task.sh TypeStatPoc 'C:\Windows\Temp\poc_run.ps1' poc.out 120
#
# 依赖：~/.ssh/config 里的 winbox 别名；~/.winbox_cred 存放账户口令（600 权限）。
set -uo pipefail

TASK="${1:?需要任务名}"
PS1="${2:?需要远端 ps1 路径}"
OUT="${3:?需要输出文件名}"
WAIT="${4:-150}"
EXTRA="${5:-}"

CRED="$HOME/.winbox_cred"
if [ ! -r "$CRED" ]; then
    echo "缺少凭据文件 $CRED" >&2
    exit 2
fi
WB_PASS="$(cat "$CRED")"

read -r -d '' BODY <<'PSEOF' || true
$ErrorActionPreference = "Continue"
$task = "__TASK__"
$out  = "C:\Windows\Temp\__OUT__"

Remove-Item $out -ErrorAction SilentlyContinue
schtasks /delete /tn $task /f 2>$null | Out-Null

$tr = "__PS1__"
if ($tr -notmatch "powershell") { $tr = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File " + $tr }
$r = schtasks /create /tn $task /tr $tr /sc once /st 23:59 /ru Administrator /rp "__PASS__" /it /f 2>&1
if ($LASTEXITCODE -ne 0) { "CREATE_FAIL: " + ($r | Out-String).Trim(); exit 1 }
$r = schtasks /run /tn $task 2>&1
if ($LASTEXITCODE -ne 0) { "RUN_FAIL: " + ($r | Out-String).Trim(); exit 1 }

$limit = __WAIT__ * 2
for ($i = 0; $i -lt $limit; $i++) {
    Start-Sleep -Milliseconds 500
    if (Test-Path $out) { break }
}
Start-Sleep -Milliseconds 700

if (Test-Path $out) {
    [IO.File]::ReadAllText($out, [Text.Encoding]::UTF8)
} else {
    "!! 无输出文件，任务状态："
    schtasks /query /tn $task /fo LIST /v 2>&1 | Select-String "Status|状态|Last Result|上次结果" | ForEach-Object { $_.Line }
}
schtasks /delete /tn $task /f 2>$null | Out-Null
PSEOF

BODY="${BODY//__TASK__/$TASK}"
BODY="${BODY//__PS1__/$PS1}"
BODY="${BODY//__OUT__/$OUT}"
BODY="${BODY//__WAIT__/$WAIT}"
BODY="${BODY//__PASS__/$WB_PASS}"

exec /workspace/tools/winrun ps "$BODY"
