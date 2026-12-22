# One picture (a file, or the clipboard) as two base64 lines: the JPEG to send, a PNG preview.
# Exit 3: the clipboard holds no picture. MNR_SHOT_PASTE: Ctrl+V, where text is typing, not a picture.
$ErrorActionPreference='Stop'
Add-Type -AssemblyName System.Windows.Forms,System.Drawing
$path=$env:MNR_SHOT_SOURCE
if(!$path) {
    if($env:MNR_SHOT_PASTE -and [Windows.Forms.Clipboard]::ContainsText()) {exit 3}
    $image=[Windows.Forms.Clipboard]::GetImage()
    if(!$image) {
        $files=[Windows.Forms.Clipboard]::GetFileDropList()
        if(!$files.Count) {exit 3}
        $path=$files[0]
    }
}
if($path) {$image=[Drawing.Image]::FromFile($path)}
function Resize($width,$height) {
    $scale=[Math]::Min(1.0,[Math]::Min($width/$image.Width,$height/$image.Height))
    $w=[Math]::Max(1,[int]($image.Width*$scale));$h=[Math]::Max(1,[int]($image.Height*$scale))
    $bitmap=New-Object Drawing.Bitmap $w,$h,([Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g=[Drawing.Graphics]::FromImage($bitmap)
    $g.Clear([Drawing.Color]::White)
    $g.InterpolationMode=[Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode=[Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.DrawImage($image,0,0,$w,$h);$g.Dispose()
    return $bitmap
}
$jpeg=[Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object MimeType -eq 'image/jpeg'
$full=Resize 1920 1200
foreach($quality in 90,75,55,35,34) {
    if($quality -eq 34) {$full=Resize 1280 800} # last resort for a picture of pure detail
    $options=New-Object Drawing.Imaging.EncoderParameters 1
    $options.Param[0]=New-Object Drawing.Imaging.EncoderParameter ([Drawing.Imaging.Encoder]::Quality),([long]$quality)
    $out=New-Object IO.MemoryStream;$full.Save($out,$jpeg,$options)
    if($out.Length -le 1000000) {break}
}
$small=New-Object IO.MemoryStream;(Resize 256 144).Save($small,[Drawing.Imaging.ImageFormat]::Png)
[Console]::Out.WriteLine([Convert]::ToBase64String($out.ToArray()))
[Console]::Out.WriteLine([Convert]::ToBase64String($small.ToArray()))
