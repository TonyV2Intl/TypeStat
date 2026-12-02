$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\start_loader.out"
$lines = New-Object System.Collections.Generic.List[string]

Get-Process TypeStatLoader -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 400

# 清掉上一轮的计数，保证每次实验从 0 开始
Start-Process -FilePath "C:\ProgramData\TypeStat\TypeStatLoader.exe" -ArgumentList "--stats","--reset" -Wait -WindowStyle Hidden -RedirectStandardOutput "C:\Windows\Temp\reset.out"

Start-Process -FilePath "C:\ProgramData\TypeStat\TypeStatLoader.exe" -WindowStyle Hidden
Start-Sleep -Milliseconds 1800

$p = Get-Process TypeStatLoader -ErrorAction SilentlyContinue
if ($p) {
    $lines.Add("RUNNING pid=$($p.Id) session=$($p.SessionId)")
} else {
    $lines.Add("NOT RUNNING")
}
if (Test-Path "C:\ProgramData\TypeStat\loader.log") {
    $lines.Add("--- loader.log ---")
    $lines.AddRange([IO.File]::ReadAllLines("C:\ProgramData\TypeStat\loader.log"))
} else {
    $lines.Add("no loader.log")
}

[IO.File]::WriteAllLines($out, $lines, [Text.Encoding]::UTF8)
