#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

& sc.exe start ForkGuard
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 1056) {
    throw "Failed to start the ForkGuard driver (sc.exe exit code $LASTEXITCODE)."
}
& sc.exe query ForkGuard
