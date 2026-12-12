param(
    [string]$CaxaDir = ""
)

$ErrorActionPreference = "Stop"
$ScriptRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$DllPath = Join-Path $ScriptRoot "bridge\build\CaxaMcpBridge.dll"
$InfoSrc = Join-Path $ScriptRoot "bridge\CaxaMcpBridge.info"
$Clsid   = "{A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}"

if (-not (Test-Path $DllPath)) {
    throw "未找到 $DllPath，请先运行 bridge\build.bat 编译插件。"
}

# 1. 自动查找 CAXA CAPP 2026 安装路径
if ([string]::IsNullOrWhiteSpace($CaxaDir)) {
    $regPath = "HKLM:\SOFTWARE\CAXA\CAXA CAPP\26.0"
    if (Test-Path $regPath) {
        $CaxaDir = (Get-ItemProperty $regPath).InstallDir
    }
}
if ([string]::IsNullOrWhiteSpace($CaxaDir) -or -not (Test-Path $CaxaDir)) {
    throw "无法自动定位 CAXA CAPP 2026 安装目录，请通过 -CaxaDir 参数手动指定。"
}
$ModulesDir = Join-Path $CaxaDir "Modules"
if (-not (Test-Path $ModulesDir)) {
    throw "未找到 CAXA Modules 目录: $ModulesDir"
}

Write-Host "[1/3] 注册 COM 插件到当前用户注册表 (HKCU)..." -ForegroundColor Cyan
$clsidKey = "HKCU:\Software\Classes\CLSID\$Clsid"
$inprocKey = "$clsidKey\InprocServer32"
New-Item -Path $inprocKey -Force | Out-Null
Set-ItemProperty -Path $clsidKey -Name "(Default)" -Value "CAXA CAPP 2026 MCP Bridge"
Set-ItemProperty -Path $inprocKey -Name "(Default)" -Value $DllPath
Set-ItemProperty -Path $inprocKey -Name "ThreadingModel" -Value "Apartment"

Write-Host "[2/3] 部署模块声明文件到 $ModulesDir ..." -ForegroundColor Cyan
$InfoDst = Join-Path $ModulesDir "CaxaMcpBridge.info"
Copy-Item -Path $InfoSrc -Destination $InfoDst -Force

Write-Host "[3/3] 校验部署结果..." -ForegroundColor Cyan
$regDll = (Get-ItemProperty $inprocKey)."(Default)"
Write-Host "  - CAXA 安装目录 : $CaxaDir"
Write-Host "  - COM DLL 路径  : $regDll"
Write-Host "  - 模块清单文件  : $InfoDst (存在: $(Test-Path $InfoDst))"
Write-Host "`n部署成功！重新启动 CAXA CAPP 2026 后插件将自动加载。" -ForegroundColor Green
