$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_prompt.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

try {
    $before = (Get-Content "C:\ProgramData\TypeStat\loader.log" -ErrorAction SilentlyContinue | Measure-Object).Count
    Start-Process mspaint.exe | Out-Null
    Start-Sleep -Milliseconds 3500
    Shot "C:\Windows\Temp\prompt.png"
    Start-Sleep -Milliseconds 500
    $after = Get-Content "C:\ProgramData\TypeStat\loader.log"
    L "--- loader.log 新增 ---"
    for ($i = $before; $i -lt $after.Count; $i++) { L ("  | " + $after[$i]) }
    $fg = Get-Process mspaint -ErrorAction SilentlyContinue
    L ("mspaint running: " + [bool]$fg)
} catch { L ("EXCEPTION: " + $_.Exception.Message) } finally {
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
