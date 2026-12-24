#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$service = Get-Service -Name 'ForkGuard' -ErrorAction SilentlyContinue
if ($service -and $service.Status -eq 'Running') {
    Stop-Service -Name 'ForkGuard' -Force
    (Get-Service -Name 'ForkGuard').WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20))
}

if (Get-Service -Name 'ForkGuard' -ErrorAction SilentlyContinue) {
    & sc.exe delete ForkGuard
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to delete the ForkGuard service (sc.exe exit code $LASTEXITCODE)."
    }
}

$driverDestination = Join-Path $env:SystemRoot 'System32\drivers\ForkGuard.sys'
Remove-Item -LiteralPath $driverDestination -Force -ErrorAction SilentlyContinue
Write-Output 'The service and driver file have been removed. The test certificate remains in the trusted stores.'
