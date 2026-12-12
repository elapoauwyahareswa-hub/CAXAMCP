param(
    [string]$CaxaDir = ""
)

$ErrorActionPreference = "SilentlyContinue"
$Clsid = "{A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}"

if ([string]::IsNullOrWhiteSpace($CaxaDir)) {
    $regPath = "HKLM:\SOFTWARE\CAXA\CAXA CAPP\26.0"
    if (Test-Path $regPath) {
        $CaxaDir = (Get-ItemProperty $regPath).InstallDir
    }
}

Remove-Item -Path "HKCU:\Software\Classes\CLSID\$Clsid" -Recurse -Force
if ($CaxaDir) {
    $infoDst = Join-Path $CaxaDir "Modules\CaxaMcpBridge.info"
    if (Test-Path $infoDst) { Remove-Item $infoDst -Force }
}
Write-Host "CAXA MCP Bridge 已卸载清理完成。" -ForegroundColor Green
