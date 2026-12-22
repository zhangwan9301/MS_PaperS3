<#
.SYNOPSIS
    轮询监控 GitHub Actions (weread-v2) 编译状态，编译成功后自动拉取最新固件到 firmware/ 并自动烧录到 PaperS3。
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tools\watch_and_flash.ps1
    powershell -ExecutionPolicy Bypass -File tools\watch_and_flash.ps1 -IntervalSec 30 -Port COM6
#>
param(
    [int]$IntervalSec = 30,          # 轮询间隔（秒），默认 30 秒（避免触发 GitHub API 限流）
    [string]$TargetSha = "",         # 目标 commit SHA（默认取本地 git HEAD）
    [string]$Port = "",              # 手动指定 COM 口（留空则自动检测 ESP32-S3 USB 串口）
    [switch]$FlashOnly               # 跳过等待，直接烧录本地 firmware\papers3-weread-v2-full.bin
)

$ErrorActionPreference = "Stop"
$Repo = "zhangwan9301/MS_PaperS3"
$Branch = "weread-v2"
$OutDir = Join-Path (Get-Location) "firmware"
$FullBin = Join-Path $OutDir "papers3-weread-v2-full.bin"
$AppBin  = Join-Path $OutDir "firmware.bin"
$Headers = @{ "User-Agent" = "PaperS3-AutoFlash" }

function Find-Esptool {
    $pioPy = Join-Path $env:USERPROFILE ".platformio\penv\Scripts\python.exe"
    $pioEsptool = Get-ChildItem (Join-Path $env:USERPROFILE ".platformio\packages\tool-esptoolpy*\esptool.py") -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($pioPy -and (Test-Path $pioPy) -and $pioEsptool) {
        return @{ Py = $pioPy; Args = @($pioEsptool.FullName) }
    }
    $py = (Get-Command python -ErrorAction SilentlyContinue).Source
    if ($py) {
        & $py -m esptool version *> $null
        if ($LASTEXITCODE -eq 0) {
            return @{ Py = $py; Args = @("-m", "esptool") }
        }
    }
    return $null
}

function Find-PaperS3Port {
    if ($Port) { return $Port }
    $devs = Get-PnpDevice -Class Ports -Status OK -ErrorAction SilentlyContinue | Where-Object {
        $_.FriendlyName -notmatch "蓝牙|Bluetooth" -and $_.FriendlyName -match "\(COM(\d+)\)"
    }
    foreach ($d in $devs) {
        if ($d.FriendlyName -match "\(COM(\d+)\)") {
            return "COM$($Matches[1])"
        }
    }
    return ""
}

if (-not $FlashOnly) {
    if (-not $TargetSha) {
        $TargetSha = (git rev-parse HEAD 2>$null).Trim()
    }
    Write-Host "[监控] 仓库: $Repo ($Branch) | 目标提交: $($TargetSha.Substring(0, [Math]::Min(7, $TargetSha.Length))) | 轮询间隔: ${IntervalSec}s" -ForegroundColor Cyan

    while ($true) {
        $now = Get-Date -Format "HH:mm:ss"
        try {
            $resp = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/actions/runs?branch=$Branch&per_page=5" -Headers $Headers
            $run = $resp.workflow_runs | Where-Object { -not $TargetSha -or $_.head_sha -eq $TargetSha } | Select-Object -First 1
            if (-not $run) {
                Write-Host "[$now] 尚未检测到对应提交的构建任务，${IntervalSec}s 后重试..." -ForegroundColor Yellow
            } elseif ($run.status -ne "completed") {
                Write-Host "[$now] 编译进行中 (run=$($run.id), status=$($run.status))，${IntervalSec}s 后再次检查..." -ForegroundColor Gray
            } elseif ($run.conclusion -eq "success") {
                Write-Host "[$now] 编译成功！(run=$($run.id), sha=$($run.head_sha.Substring(0,7)))" -ForegroundColor Green
                break
            } else {
                Write-Host "[$now] 编译失败！conclusion=$($run.conclusion)，请检查 GitHub Actions: $($run.html_url)" -ForegroundColor Red
                exit 1
            }
        } catch {
            Write-Host "[$now] 查询 GitHub API 异常: $($_.Exception.Message)，${IntervalSec}s 后重试..." -ForegroundColor Yellow
        }
        Start-Sleep -Seconds $IntervalSec
    }

    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    Write-Host "[下载] 正在拉取最新固件到 $OutDir ..." -ForegroundColor Cyan
    Invoke-WebRequest -Uri "https://github.com/$Repo/releases/download/weread-v2-latest/papers3-weread-v2-full.bin" -OutFile $FullBin
    Invoke-WebRequest -Uri "https://github.com/$Repo/releases/download/weread-v2-latest/firmware.bin" -OutFile $AppBin
    $fi = Get-Item $FullBin
    Write-Host "[下载] 完成: $($fi.Name) ($($fi.Length) bytes)" -ForegroundColor Green
}

if (-not (Test-Path $FullBin)) {
    Write-Host "[错误] 未找到固件文件: $FullBin" -ForegroundColor Red
    exit 1
}

$tool = Find-Esptool
if (-not $tool) {
    Write-Host "[错误] 未找到 esptool，请先运行: pip install esptool" -ForegroundColor Red
    exit 1
}

$com = Find-PaperS3Port
while (-not $com) {
    Write-Host "[烧录] 未检测到 PaperS3 USB 串口，请用 USB 数据线连接设备（每 3 秒检测一次，Ctrl+C 取消）..." -ForegroundColor Yellow
    Start-Sleep -Seconds 3
    $com = Find-PaperS3Port
}

Write-Host "[烧录] 检测到设备串口 $com，开始烧录 $FullBin 到 0x0 ..." -ForegroundColor Cyan
$flashArgs = @() + $tool.Args + @(
    "--chip", "esp32s3",
    "--port", $com,
    "--baud", "921600",
    "--before", "default_reset",
    "--after", "hard_reset",
    "write_flash", "-z",
    "--flash_mode", "dio",
    "--flash_freq", "80m",
    "--flash_size", "16MB",
    "0x0", $FullBin
)
& $tool.Py @flashArgs
if ($LASTEXITCODE -eq 0) {
    Write-Host "[烧录] 全部完成！PaperS3 已自动重启。" -ForegroundColor Green
} else {
    Write-Host "[烧录] 烧录失败 (exit=$LASTEXITCODE)，可尝试按住侧键插拔 USB 进入下载模式后重试。" -ForegroundColor Red
    exit $LASTEXITCODE
}
