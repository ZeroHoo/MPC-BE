@echo off
setlocal
chcp 65001 >nul
set "MPCVR_DIR=%~dp0"
set "MPCVR_SELF=%~f0"
set "MPCVR_NOPAUSE=0"
if /i "%~1"=="--nopause" set "MPCVR_NOPAUSE=1"

powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -Command "$lines = [System.IO.File]::ReadAllLines($env:MPCVR_SELF); $idx = [Array]::IndexOf($lines, '# === PS_START ==='); if ($idx -lt 0) { exit 2 }; $code = ($lines[($idx+1)..($lines.Length-1)] -join \"`r`n\"); Invoke-Expression $code"
set "RC=%ERRORLEVEL%"
if "%MPCVR_NOPAUSE%"=="0" (
  echo.
  pause
)
exit /b %RC%

# === PS_START ===
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

function U([string]$s) {
    return [System.Text.RegularExpressions.Regex]::Replace($s, '\\u([0-9A-Fa-f]{4})', { param($m) [string][char][Convert]::ToInt32($m.Groups[1].Value, 16) })
}

function Get-AxFileVersion([string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { return $null }
    try {
        $vi = (Get-Item -LiteralPath $path).VersionInfo
        if ($vi.FileVersion) { return $vi.FileVersion.Trim() }
        if ($vi.ProductVersion) { return $vi.ProductVersion.Trim() }
    } catch {}
    return 'unknown'
}

function Test-ValidAx([string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { return $false }
    $info = Get-Item -LiteralPath $path
    if ($info.Length -lt 102400) { return $false }
    $fs = [System.IO.File]::OpenRead($path)
    try {
        $b0 = $fs.ReadByte()
        $b1 = $fs.ReadByte()
        return ($b0 -eq 0x4D -and $b1 -eq 0x5A)
    } finally {
        $fs.Close()
    }
}

function Test-FileLocked([string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { return $false }
    try {
        $fs = [System.IO.File]::Open($path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
        $fs.Close()
        return $false
    } catch {
        return $true
    }
}

$filterDir = $env:MPCVR_DIR.TrimEnd('\', '/')
$parentDir = Split-Path -Parent $filterDir

if ((Test-Path -LiteralPath (Join-Path $filterDir 'MpcVideoRenderer64.ax')) -or (Test-Path -LiteralPath (Join-Path $parentDir 'mpc-be64.exe'))) {
    $axName = 'MpcVideoRenderer64.ax'
} elseif ((Test-Path -LiteralPath (Join-Path $filterDir 'MpcVideoRenderer.ax')) -or (Test-Path -LiteralPath (Join-Path $parentDir 'mpc-be.exe'))) {
    $axName = 'MpcVideoRenderer.ax'
} elseif ([Environment]::Is64BitOperatingSystem) {
    $axName = 'MpcVideoRenderer64.ax'
} else {
    $axName = 'MpcVideoRenderer.ax'
}

$targetAx = Join-Path $filterDir $axName
$oldVer = Get-AxFileVersion $targetAx

Write-Host '================================================'
Write-Host (U '  MPC Video Renderer \u4E0A\u6E38\u66F4\u65B0\u5DE5\u5177')
Write-Host '================================================'
Write-Host ((U '\u76EE\u6807\u6587\u4EF6: ') + $targetAx)
if ($oldVer) {
    Write-Host ((U '\u5F53\u524D\u7248\u672C: ') + $oldVer)
} else {
    Write-Host (U '\u5F53\u524D\u7248\u672C: (\u672A\u68C0\u6D4B\u5230\u672C\u5730\u6587\u4EF6)')
}

if (Test-FileLocked $targetAx) {
    Write-Host ''
    Write-Host (U '[\u9519\u8BEF] \u6587\u4EF6\u6B63\u88AB\u5360\u7528\uFF0C\u8BF7\u5148\u5173\u95ED MPC-BE \u540E\u518D\u8FD0\u884C\u672C\u811A\u672C\u3002') -ForegroundColor Red
    exit 1
}

$tmpRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('mpcvr_update_' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmpRoot | Out-Null

try {
    $downloadedAx = $null
    $sourceLabel = ''
    $headers = @{ 'User-Agent' = 'MPC-BE-MPCVR-Updater' }

    try {
        Write-Host ''
        Write-Host (U '[1/2] \u6B63\u5728\u67E5\u8BE2 Aleksoid1978/VideoRenderer \u6700\u65B0\u6B63\u5F0F\u7248...')
        $apiUrl = 'https://api.github.com/repos/Aleksoid1978/VideoRenderer/releases/latest'
        $rel = Invoke-RestMethod -Uri $apiUrl -Headers $headers -TimeoutSec 20
        $zipAsset = $rel.assets | Where-Object { $_.name -match '\.zip$' } | Select-Object -First 1
        if ($zipAsset -and $zipAsset.browser_download_url) {
            $zipPath = Join-Path $tmpRoot $zipAsset.name
            $extractDir = Join-Path $tmpRoot 'extracted'
            Write-Host ((U '\u6B63\u5728\u4E0B\u8F7D: ') + $zipAsset.name + ' (' + $rel.tag_name + ')')
            Invoke-WebRequest -Uri $zipAsset.browser_download_url -Headers $headers -OutFile $zipPath -UseBasicParsing -TimeoutSec 120
            Expand-Archive -LiteralPath $zipPath -DestinationPath $extractDir -Force
            $found = Get-ChildItem -Path $extractDir -Recurse -File -Filter $axName | Select-Object -First 1
            if ($found -and (Test-ValidAx $found.FullName)) {
                $downloadedAx = $found.FullName
                $sourceLabel = 'VideoRenderer Releases (' + $rel.tag_name + ')'
            }
        }
    } catch {
        Write-Host ((U '[\u63D0\u793A] Releases API \u67E5\u8BE2\u6216\u4E0B\u8F7D\u5931\u8D25: ') + $_.Exception.Message) -ForegroundColor Yellow
    }

    if (-not $downloadedAx) {
        Write-Host ''
        Write-Host (U '[2/2] \u5C1D\u8BD5\u4ECE Aleksoid1978/MPC_components \u56DE\u9000\u4E0B\u8F7D...')
        $rawUrl = 'https://github.com/Aleksoid1978/MPC_components/raw/HEAD/MpcVideoRenderer/' + $axName
        $rawOut = Join-Path $tmpRoot $axName
        Invoke-WebRequest -Uri $rawUrl -Headers $headers -OutFile $rawOut -UseBasicParsing -TimeoutSec 120
        if (Test-ValidAx $rawOut) {
            $downloadedAx = $rawOut
            $sourceLabel = 'MPC_components HEAD'
        } else {
            throw (U '\u4E0B\u8F7D\u7684\u6587\u4EF6\u65E0\u6548\uFF08\u975E\u6709\u6548 PE \u6A21\u5757\u6216\u4F53\u79EF\u5F02\u5E38\uFF09')
        }
    }

    $newVer = Get-AxFileVersion $downloadedAx
    $newHash = (Get-FileHash -LiteralPath $downloadedAx -Algorithm SHA256).Hash
    $oldHash = if (Test-Path -LiteralPath $targetAx) { (Get-FileHash -LiteralPath $targetAx -Algorithm SHA256).Hash } else { '' }

    if ($oldHash -and $oldHash -eq $newHash) {
        Write-Host ''
        Write-Host ((U '[\u5B8C\u6210] \u5F53\u524D\u5DF2\u662F\u6700\u65B0\u7248\u672C: ') + $oldVer + (U ' (\u6765\u6E90: ') + $sourceLabel + ')') -ForegroundColor Green
        exit 0
    }

    Copy-Item -LiteralPath $downloadedAx -Destination $targetAx -Force
    Write-Host ''
    Write-Host ((U '[\u6210\u529F] \u5DF2\u66F4\u65B0 MPC Video Renderer: ') + $(if ($oldVer) { $oldVer } else { 'none' }) + ' -> ' + $newVer) -ForegroundColor Green
    Write-Host ((U '\u6765\u6E90: ') + $sourceLabel)
    Write-Host ((U '\u8BF4\u660E: \u672C\u7248\u672C MPC-BE \u4F1A\u76F4\u63A5\u514D\u6CE8\u518C\u52A0\u8F7D Filters\') + $axName + (U '\uFF0C\u65E0\u9700\u8FD0\u884C regsvr32\u3002'))
    Write-Host (U '\u8BF7\u5728\u64AD\u653E\u5668\u300C\u9009\u9879 -> \u89C6\u9891 -> \u89C6\u9891\u6E32\u67D3\u5668\u300D\u4E2D\u9009\u62E9\u300CMPC \u89C6\u9891\u6E32\u67D3\u5668\u300D\u3002')
} catch {
    Write-Host ''
    Write-Host ((U '[\u9519\u8BEF] \u66F4\u65B0\u5931\u8D25: ') + $_.Exception.Message) -ForegroundColor Red
    exit 1
} finally {
    if (Test-Path -LiteralPath $tmpRoot) {
        Remove-Item -LiteralPath $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
