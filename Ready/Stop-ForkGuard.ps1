#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$service = Get-Service -Name 'ForkGuard' -ErrorAction SilentlyContinue
if (-not $service) {
    Write-Output 'The ForkGuard service is not registered.'
    exit 0
}

if ($service.Status -eq 'Running') {
    Stop-Service -Name 'ForkGuard' -Force
    (Get-Service -Name 'ForkGuard').WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20))
}

& sc.exe query ForkGuard
