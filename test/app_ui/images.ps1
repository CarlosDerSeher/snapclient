# Makes the pictures in doc/img from scene.html with Microsoft Edge (Windows).
#   pwsh -NoProfile -File test/app_ui/images.ps1
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$target = (New-Item -ItemType Directory -Force (Join-Path $PSScriptRoot '../../doc/img')).FullName
$tmp = Join-Path ([IO.Path]::GetTempPath()) "app_ui_$PID"
New-Item -ItemType Directory $tmp | Out-Null
$edge = "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe"
$jpg = [Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object MimeType -eq 'image/jpeg'
$opt = [Drawing.Imaging.EncoderParameters]::new(1)
$opt.Param[0] = [Drawing.Imaging.EncoderParameter]::new([Drawing.Imaging.Encoder]::Quality, [long]88)
$mock = Start-Process pwsh -ArgumentList '-NoProfile', '-File', "`"$PSScriptRoot/mock.ps1`"" -PassThru -WindowStyle Hidden
try {
    Start-Sleep 2
    foreach ($k in 'hero', 'dropouts', 'sound', 'monitor') {
        $png = Join-Path $tmp "$k.png"
        Start-Process $edge -Wait -ArgumentList '--headless=new', '--disable-gpu', '--hide-scrollbars', '--lang=en-US', '--accept-lang=en-US',
            "--user-data-dir=`"$tmp\edge`"", '--window-size=1920,1080', '--virtual-time-budget=6000', "--screenshot=`"$png`"", "http://localhost:8099/scene?k=$k"
        $img = [Drawing.Image]::FromFile($png)
        $b = [Drawing.Bitmap]::new($img, 1600, 900)
        $b.Save((Join-Path $target "app-ui-$k.jpg"), $jpg, $opt)
        $b.Dispose(); $img.Dispose()
        Write-Host "app-ui-$k.jpg"
    }
} finally {
    Stop-Process -Id $mock.Id
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}
