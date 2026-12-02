Add-Type -AssemblyName System.Windows.Forms
$sid = (Get-Process -Id $PID).SessionId
$b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
$line = "$sid|$($b.Width)x$($b.Height)"
[IO.File]::WriteAllText("C:\Windows\Temp\.sess", $line, (New-Object Text.UTF8Encoding $false))
