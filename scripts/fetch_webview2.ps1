param(
    [string]$Version = "1.0.4402.50",
    [string]$Destination = (Join-Path $PSScriptRoot "..\third_party\webview2"),
    [string]$Proxy = $env:LWP_HTTP_PROXY
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$dest = [System.IO.Path]::GetFullPath($Destination)
$header = Join-Path $dest "build\native\include\WebView2.h"
$lib = Join-Path $dest "build\native\x64\WebView2LoaderStatic.lib"
if ((Test-Path $header) -and (Test-Path $lib)) {
    Write-Host "[fetch_webview2] SDK 已存在：$dest"
    exit 0
}

$url = "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/$Version/microsoft.web.webview2.$Version.nupkg"
$tmpZip = Join-Path $env:TEMP "microsoft.web.webview2.$Version.zip"
Write-Host "[fetch_webview2] 下载 $url"
if ($Proxy) {
    Invoke-WebRequest -Uri $url -OutFile $tmpZip -UseBasicParsing -Proxy $Proxy
} else {
    Invoke-WebRequest -Uri $url -OutFile $tmpZip -UseBasicParsing
}

if (Test-Path $dest) {
    Remove-Item $dest -Recurse -Force
}
New-Item -ItemType Directory -Path $dest -Force | Out-Null
Expand-Archive -Path $tmpZip -DestinationPath $dest -Force
Remove-Item $tmpZip -Force
Write-Host "[fetch_webview2] 完成：$dest"
