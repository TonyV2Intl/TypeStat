#!/usr/bin/env bash
# 连接自检：一条命令确认「Linux 沙箱 → Win11 挂机宝」链路仍然可用。
# 用法: ./bootstrap.sh
set -uo pipefail
export PATH="$(dirname "$0"):$PATH"

pass=0; fail=0
ok()   { printf "  \033[32m[OK]\033[0m   %s\n" "$1"; pass=$((pass+1)); }
bad()  { printf "  \033[31m[FAIL]\033[0m %s\n" "$1"; fail=$((fail+1)); }
info() { printf "  \033[36m[--]\033[0m   %s\n" "$1"; }

echo "=============================================="
echo " 连接自检 $(date '+%Y-%m-%d %H:%M:%S')"
echo "=============================================="

echo "[1/6] SSH 免密"
t0=$(date +%s%3N)
if id=$(timeout 25 ssh -o BatchMode=yes -o ConnectTimeout=15 winbox 'whoami' 2>&1); then
    t1=$(date +%s%3N)
    ok "免密登录成功 (${id//$'\r'/}, $((t1-t0)) ms)"
else
    bad "SSH 失败: $id"; echo; exit 1
fi

echo "[2/6] 主机与会话"
out=$(winrun ps '
"host   : " + $env:COMPUTERNAME
"os     : " + (Get-CimInstance Win32_OperatingSystem).Caption + " " + [Environment]::OSVersion.Version
"sess   : " + ((query session) -join " | ")
' 2>/dev/null)
if echo "$out" | grep -q "host"; then
    echo "$out" | sed 's/^/         /'
    if echo "$out" | grep -qE "console.*Active"; then ok "Session 1 桌面会话在线"
    else bad "未检测到活动的 console 会话（桌面可能已注销）"; fi
else bad "取主机信息失败"; fi

echo "[3/6] 时区与时钟偏差"
out=$(winrun ps '
$w = (Get-Date).ToUniversalTime()
$r = Invoke-WebRequest -Uri "https://www.baidu.com" -Method Head -UseBasicParsing -TimeoutSec 10
$s = $r.Headers["Date"].ToString().Trim()
$u = [DateTime]::ParseExact($s, "ddd, dd MMM yyyy HH:mm:ss \G\M\T", [Globalization.CultureInfo]::InvariantCulture,
      [Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal)
[math]::Round(($w - $u).TotalSeconds, 0)
' 2>/dev/null | tr -d '\r' | grep -E '^-?[0-9]+$' | tail -1)
if [[ "$out" =~ ^-?[0-9]+$ ]]; then
    abs=${out#-}
    if [ "$abs" -le 120 ]; then ok "时钟偏差 ${out}s（在 2 分钟内）"
    else bad "时钟偏差 ${out}s，建议重新校时"; fi
else bad "无法测时钟偏差: $out"; fi

echo "[4/6] 微软拼音 TSF3"
out=$(winrun ps '
$p = "HKCU:\Software\Microsoft\InputMethod\Settings\CHS"
$c = (Get-ItemProperty $p -ErrorAction SilentlyContinue).EnableCompatibilityMode
"compat : " + $(if ($null -eq $c) { "unset(=0 TSF3)" } else { $c })
"procs  : " + ((Get-Process ChsIME,ctfmon,TextInputHost -ErrorAction SilentlyContinue | ForEach-Object { $_.ProcessName + "@" + $_.SessionId }) -join ", ")
' 2>/dev/null)
echo "$out" | sed 's/^/         /'
if echo "$out" | grep -q "compat : unset"; then ok "非兼容模式（TSF3）"
elif echo "$out" | grep -q "compat : 0"; then ok "非兼容模式（TSF3）"
else bad "疑似处于兼容模式，验收前提不成立"; fi

echo "[5/6] 文件传输"
tmp=$(mktemp); echo "probe-$(date +%s)" > "$tmp"
lh=$(sha256sum "$tmp" | awk '{print $1}')
scp -q -o BatchMode=yes -o ConnectTimeout=15 "$tmp" winbox:C:/Windows/Temp/.probe.txt
rh=$(winrun ps '(Get-FileHash C:\Windows\Temp\.probe.txt -Algorithm SHA256).Hash.ToLower()' 2>/dev/null | tr -d '\r' | grep -oE '^[0-9a-f]{64}')
rm -f "$tmp"
if [ "$lh" = "$rh" ]; then ok "上下行 SHA256 一致"
else bad "SHA256 不一致 (local=$lh remote=$rh)"; fi

# 计划任务需要账户口令（/it 交互式任务的限制）。口令不写进脚本，从 600 权限的凭据文件读。
CRED="$HOME/.winbox_cred"
if [ -r "$CRED" ]; then
    WB_PASS="$(cat "$CRED")"
else
    printf "  需要计划任务口令，请先执行:  printf '%%s' '<你的密码>' > ~/.winbox_cred && chmod 600 ~/.winbox_cred\n"
    bad "缺少凭据文件 $CRED"; echo; exit 1
fi

echo "[6/6] Session 1 交互能力"
DIR="$(cd "$(dirname "$0")" && pwd)"
scp -q -o BatchMode=yes "$DIR/session_probe.ps1" winbox:C:/Windows/Temp/session_probe.ps1
out=$(winrun ps '
Remove-Item "C:\Windows\Temp\.sess" -ErrorAction SilentlyContinue
$t = "TypeStatBoot"
schtasks /delete /tn $t /f 2>$null | Out-Null
schtasks /create /tn $t /tr "powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\Windows\Temp\session_probe.ps1" /sc once /st 23:59 /ru Administrator /rp "'"$WB_PASS"'" /it /f 2>&1 | Out-Null
schtasks /run /tn $t 2>&1 | Out-Null
for ($i=0; $i -lt 30; $i++) { Start-Sleep -Milliseconds 400; if (Test-Path "C:\Windows\Temp\.sess") { break } }
Start-Sleep -Milliseconds 300
$v = if (Test-Path "C:\Windows\Temp\.sess") { [IO.File]::ReadAllText("C:\Windows\Temp\.sess") } else { "" }
schtasks /delete /tn $t /f 2>$null | Out-Null
Remove-Item "C:\Windows\Temp\.sess" -Force -ErrorAction SilentlyContinue
$v
' 2>/dev/null | tr -d '\r' | grep -E '^[0-9]+\|' | tail -1)
if [[ "$out" == 1* ]]; then ok "可在 Session 1 执行，桌面 $out"
else bad "Session 1 交互失败: [$out]"; fi

echo "----------------------------------------------"
printf " 通过 %d 项" "$pass"
[ "$fail" -gt 0 ] && printf "，\033[31m失败 %d 项\033[0m" "$fail" || printf "，全部正常"
echo
echo "=============================================="
[ "$fail" -eq 0 ] || exit 1
