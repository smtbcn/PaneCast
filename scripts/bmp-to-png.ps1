param($src, $dst)
Add-Type -AssemblyName System.Drawing
$b = [System.Drawing.Bitmap]::FromFile((Resolve-Path $src).Path)
$b.Save($dst, [System.Drawing.Imaging.ImageFormat]::Png)
$b.Dispose()
Write-Host "Saved $dst"
