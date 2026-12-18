param(
    [string]$Release = "latest",
    [string]$Destination = (Join-Path $PSScriptRoot "..\third_party\mpv"),
    [string]$Proxy = $env:LWP_HTTP_PROXY
)

# 下载 mpv Windows 构建（shinchiro/mpv-winbuild-cmake release）到 third_party\mpv（不入库）。
# - 默认取最新 release 里的 mpv-x86_64-*.7z（普通 x86_64，非 v3）
# - 需要固定版本时传 -Release <tag>，例如 -Release 20261210
# - 可用环境变量 LWP_HTTP_PROXY 或 -Proxy 指定代理
# - 解压依赖 Windows 11 自带的 bsdtar（%SystemRoot%\System32\tar.exe），或 PATH 里的 7z

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$dest = [System.IO.Path]::GetFullPath($Destination)
$exe = Join-Path $dest "mpv.exe"
if (Test-Path $exe) {
    Write-Host "[fetch_mpv] mpv 已存在：$dest"
    exit 0
}

$apiUrl = if ($Release -eq "latest") {
    "https://api.github.com/repos/shinchiro/mpv-winbuild-cmake/releases/latest"
} else {
    "https://api.github.com/repos/shinchiro/mpv-winbuild-cmake/releases/tags/$Release"
}

$invokeArgs = @{ UseBasicParsing = $true; Headers = @{ "User-Agent" = "LivaPaperCore-fetch-mpv" } }
if ($Proxy) { $invokeArgs["Proxy"] = $Proxy }

Write-Host "[fetch_mpv] 查询 release：$apiUrl"
$release = Invoke-RestMethod -Uri $apiUrl @invokeArgs
$asset = $release.assets | Where-Object { $_.name -match '^mpv-x86_64-\d+.*\.7z$' } | Select-Object -First 1
if (-not $asset) {
    throw "[fetch_mpv] release $($release.tag_name) 中没有找到 mpv-x86_64-*.7z 资产"
}

$archive = Join-Path $env:TEMP $asset.name
Write-Host "[fetch_mpv] 下载 $($asset.browser_download_url)（$([math]::Round($asset.size / 1MB, 1)) MB）"
$downloadArgs = @{ Uri = $asset.browser_download_url; OutFile = $archive; UseBasicParsing = $true }
if ($Proxy) { $downloadArgs["Proxy"] = $Proxy }
Invoke-WebRequest @downloadArgs

if (Test-Path $dest) {
    Remove-Item $dest -Recurse -Force
}
New-Item -ItemType Directory -Path $dest -Force | Out-Null

$systemTar = Join-Path $env:SystemRoot "System32\tar.exe"
if (Test-Path $systemTar) {
    Write-Host "[fetch_mpv] 解压（bsdtar）：$archive"
    & $systemTar -xf $archive -C $dest
    if ($LASTEXITCODE -ne 0) { throw "[fetch_mpv] 解压失败：tar 退出码 $LASTEXITCODE" }
} else {
    $sevenZip = Get-Command 7z -ErrorAction SilentlyContinue
    if (-not $sevenZip) {
        throw "[fetch_mpv] 找不到解压工具：需要 Windows 11 自带的 tar.exe 或已安装的 7z"
    }
    Write-Host "[fetch_mpv] 解压（7z）：$archive"
    & $sevenZip.Source x -y "-o$dest" $archive | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "[fetch_mpv] 解压失败：7z 退出码 $LASTEXITCODE" }
}
Remove-Item $archive -Force -ErrorAction SilentlyContinue

if (-not (Test-Path $exe)) {
    throw "[fetch_mpv] 解压后未找到 $exe"
}
Write-Host "[fetch_mpv] 完成：$dest（版本 $($release.tag_name)）"
