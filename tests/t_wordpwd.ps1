$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_wordpwd.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

try {
    Get-Process WINWORD -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq 1 } | Stop-Process -Force
    Start-Sleep -Milliseconds 900
    $pwdDoc = "C:\Windows\Temp\ts_pwd.docx"
    Remove-Item $pwdDoc -ErrorAction SilentlyContinue

    $wa = New-Object -ComObject Word.Application
    $wa.Visible = $false
    $wa.DisplayAlerts = 0
    $d = $wa.Documents.Add()
    $d.Content.Text = "protected"
    # SaveAs2(FileName, FileFormat, LockComments, Password, AddToRecentFiles, WritePassword)
    $d.SaveAs2($pwdDoc, 16, $false, "test123", $false, "test123")
    $d.Close(0); $wa.Quit()
    [void][Runtime.InteropServices.Marshal]::ReleaseComObject($wa)
    L ("pwd docx created: " + (Test-Path $pwdDoc))

    Remove-Item "C:\ProgramData\TypeStat\core.log" -ErrorAction SilentlyContinue
    $env:TYPESTAT_DEBUG = "1"
    ResetStats
    $before = Snap "before"

    Start-Process -FilePath "C:\Program Files\Microsoft Office\root\Office16\WINWORD.EXE" -ArgumentList @("`"$pwdDoc`"") | Out-Null
    Start-Sleep -Milliseconds 5000
    Shot "C:\Windows\Temp\wordpwd_dialog.png"

    $fg = [Ime4]::GetForegroundWindow()
    L ("foreground=0x" + $fg.ToInt64().ToString("X"))

    # 在密码框里输入 test123（英文，7 字符）+ 回车
    foreach ($vk in 0x54,0x45,0x53,0x54,0x31,0x32,0x33) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 800
    $mid = Snap "after-typing"
    D $before $mid "PWD_DIALOG_7KEYS"

    [Ime4]::Tap(0x0D, 40, 1200)
    Start-Sleep -Milliseconds 2500
    Shot "C:\Windows\Temp\wordpwd_after.png"
    $after = Snap "after-enter"
    D $mid $after "AFTER_ENTER"
    L ("FULLSTATS " + ((& "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats 2>$null | Out-String).Trim()))
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
} finally {
    if (Test-Path "C:\ProgramData\TypeStat\core.log") {
        L "--- core.log ---"
        foreach ($ln in [IO.File]::ReadAllLines("C:\ProgramData\TypeStat\core.log")) { L ("  | " + $ln) }
    }
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
