#requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$driverSource = Join-Path $PSScriptRoot 'ForkGuard.sys'
$certificatePath = Join-Path $PSScriptRoot 'ForkGuard.cer'
$serviceName = 'ForkGuard'
$driverDestination = Join-Path $env:SystemRoot 'System32\drivers\ForkGuard.sys'

foreach ($requiredFile in @($driverSource, $certificatePath)) {
    if (-not (Test-Path -LiteralPath $requiredFile -PathType Leaf)) {
        throw "Required file is missing: $requiredFile"
    }
}

foreach ($storeName in @('Root', 'TrustedPublisher')) {
    & certutil.exe -addstore -f $storeName $certificatePath
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to add the certificate to the $storeName store (certutil exit code $LASTEXITCODE)."
    }
}

$service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
if ($service -and $service.Status -eq 'Running') {
    $sourceHash = (Get-FileHash -LiteralPath $driverSource -Algorithm SHA256).Hash
    if (Test-Path -LiteralPath $driverDestination) {
        $installedHash = (Get-FileHash -LiteralPath $driverDestination -Algorithm SHA256).Hash
        if ($sourceHash -eq $installedHash) {
            Write-Output 'The same version of ForkGuard is already installed and running.'
            & sc.exe query $serviceName
            return
        }
    }
    throw 'ForkGuard is running, but the SYS file differs from the package. This service cannot be stopped; restart the VM before updating.'
}

if ($service -and $service.Status -ne 'Stopped') {
    throw "The ForkGuard service is $($service.Status); the driver file will not be replaced."
}

Copy-Item -LiteralPath $driverSource -Destination $driverDestination -Force

if (Get-Service -Name $serviceName -ErrorAction SilentlyContinue) {
    & sc.exe config $serviceName type= kernel start= demand binPath= $driverDestination
} else {
    & sc.exe create $serviceName type= kernel start= demand binPath= $driverDestination
}
if ($LASTEXITCODE -ne 0) {
    throw "Failed to register the ForkGuard driver service (sc.exe exit code $LASTEXITCODE)."
}

& sc.exe start $serviceName
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 1056) {
    throw "Failed to start the ForkGuard driver (sc.exe exit code $LASTEXITCODE). Check test signing and certificate trust."
}

& sc.exe query $serviceName
