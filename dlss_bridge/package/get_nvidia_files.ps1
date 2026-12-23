# Downloads the DLSS files from NVIDIA's own release page into the "dlss" folder.
$ErrorActionPreference = 'Stop'
$url = 'https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip'
$files = @{
  'nvngx_dlssg.dll'   = '8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7'
  'sl.common.dll'     = '38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75'
  'sl.dlss_g.dll'     = '3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f'
  'sl.interposer.dll' = 'b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf'
  'sl.pcl.dll'        = '5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770'
  'sl.reflex.dll'     = '443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122'
}
$target = Join-Path $PSScriptRoot 'dlss'
$zip = Join-Path $env:TEMP "streamline-sdk-$([guid]::NewGuid()).zip"
'These files belong to NVIDIA and are covered by NVIDIA''s licence:'
'https://github.com/NVIDIA-RTX/Streamline/blob/main/external/ngx-sdk/license.txt'
if ((Read-Host 'Download them from NVIDIA (263 MB) and accept that licence? (y/n)') -notmatch '^[yYeE]') { 'Nothing was downloaded.'; exit 1 }
try {
  & "$env:SystemRoot\System32\curl.exe" -L --fail -o $zip $url
  if ($LASTEXITCODE) { throw "download failed (curl $LASTEXITCODE)" }
  $null = New-Item -ItemType Directory -Force $target
  Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
  $archive = [IO.Compression.ZipFile]::OpenRead($zip)
  try {
    foreach ($name in $files.Keys) {
      $found = $false
      foreach ($entry in $archive.Entries | Where-Object Name -eq $name) {
        $out = Join-Path $target $name
        [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $out, $true)
        if ((Get-FileHash $out -Algorithm SHA256).Hash -eq $files[$name]) { $found = $true; break }
        Remove-Item $out
      }
      if (-not $found) { throw "$name was not found or is not the expected file" }
      "ok  $name"
    }
  } finally { $archive.Dispose() }
  ''; 'Done. Start shadPS4 as usual.'
} catch { "FAILED: $_"; exit 1 }
finally { Remove-Item $zip -ErrorAction SilentlyContinue }
