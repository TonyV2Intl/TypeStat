$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_smoke.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }
try {
    Get-Process notepad -EA SilentlyContinue | Stop-Process -Force
    & "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats --reset 2>$null | Out-Null
    Start-Sleep -Milliseconds 700
    $p = Start-Process notepad.exe -PassThru
    Start-Sleep -Milliseconds 2200
    $p.Refresh()
    $e = [Ime4]::FindWindowExW($p.MainWindowHandle, [IntPtr]::Zero, "RichEditD2DPT", $null)
    if ($e -ne [IntPtr]::Zero) { [Ime4]::Force($p.MainWindowHandle); [Ime4]::SetFocus($e) | Out-Null }
    Start-Sleep -Milliseconds 500
    foreach ($k in 0x41,0x42,0x43,0x44,0x45) { [Ime4]::Key([uint16]$k) }
    Start-Sleep -Milliseconds 1200
    $doc = [Ime4]::GetTextOf($e)
    $st = (& "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats 2>$null | Out-String).Trim()
    L ("doc=[" + $doc + "] len=" + $doc.Length)
    L ("stats=" + $st)
    L ("PASS=" + (($st -match '"chars":5') -and ($doc.Length -eq 5)))
} catch { L ("EXCEPTION: " + $_.Exception.Message) } finally {
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
