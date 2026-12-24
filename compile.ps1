[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$VmName,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$VmPackagePath,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$CredentialPath,

    [string]$PackagePath
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$ProjectRoot = [System.IO.Path]::GetFullPath($PSScriptRoot)
$SolutionPath = Join-Path $ProjectRoot 'ForkGuard.sln'
$SeedPackage = Join-Path $ProjectRoot 'Ready'
if ([string]::IsNullOrWhiteSpace($PackagePath)) {
    $PackagePath = Join-Path $ProjectRoot 'out\package'
} else {
    $PackagePath = [System.IO.Path]::GetFullPath($PackagePath)
}
$VsWherePath = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'

if (-not (Test-Path -LiteralPath $SolutionPath -PathType Leaf)) {
    throw "Solution file was not found: $SolutionPath"
}
if (-not (Test-Path -LiteralPath $SeedPackage -PathType Container)) {
    throw "Package seed directory was not found: $SeedPackage"
}
$RequiredPackageAssets = @(
    'ForkGuard.cer',
    'Install-ForkGuard.ps1',
    'Start-ForkGuard.ps1',
    'Stop-ForkGuard.ps1',
    'Uninstall-ForkGuard.ps1',
    'INSTRUCTIONS.txt',
    'vcruntime140_1.dll'
)
foreach ($AssetName in $RequiredPackageAssets) {
    $AssetPath = Join-Path $SeedPackage $AssetName
    if (-not (Test-Path -LiteralPath $AssetPath -PathType Leaf)) {
        throw "Required package asset is missing: $AssetPath"
    }
}
if (-not (Test-Path -LiteralPath $CredentialPath -PathType Leaf)) {
    throw "VM credential file was not found: $CredentialPath. Run this script as the Windows account that created the DPAPI credential."
}

# Use the VS 2022 MSBuild installation required by the v143 project toolset.
$MsBuildCandidates = @(
    (Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe'),
    (Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\MSBuild.exe'),
    (Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\MSBuild.exe'),
    (Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe')
)
$MsBuildPath = $MsBuildCandidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (-not $MsBuildPath -and (Test-Path -LiteralPath $VsWherePath -PathType Leaf)) {
    $FoundMsBuild = & $VsWherePath -latest -products '*' -version '[17.0,18.0)' -find 'MSBuild\Current\Bin\MSBuild.exe' 2>$null
    $MsBuildPath = $FoundMsBuild | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
}
if (-not $MsBuildPath) {
    throw 'Visual Studio 2022 MSBuild was not found. Install the VS 2022 C++ toolchain and WDK integration.'
}

# Fail early if the VM cannot receive the package after the build completes.
$Vm = Get-VM -Name $VmName -ErrorAction Stop
if ($Vm.State -ne 'Running') {
    throw "VM '$VmName' is $($Vm.State). Start it before running compile.ps1."
}
$Credential = Import-Clixml -LiteralPath $CredentialPath

Write-Host "Building $SolutionPath (Debug|x64)..."
$BuildArguments = @(
    $SolutionPath,
    '/m',
    '/p:Configuration=Debug',
    '/p:Platform=x64',
    '/p:SpectreMitigation=false',
    '/v:minimal'
)
Push-Location $ProjectRoot
try {
    & $MsBuildPath @BuildArguments
    if ($LASTEXITCODE -ne 0) {
        throw "MSBuild failed with exit code $LASTEXITCODE. The package was not synchronized."
    }
}
finally {
    Pop-Location
}

$BuildArtifacts = @(
    @{ Source = (Join-Path $ProjectRoot 'out\ForkGuard\Debug\ForkGuard.sys'); Destination = 'ForkGuard.sys' },
    @{ Source = (Join-Path $ProjectRoot 'out\ForkGuard\Debug\ForkGuard.pdb'); Destination = 'ForkGuard-driver.pdb' },
    @{ Source = (Join-Path $ProjectRoot 'out\ForkGuardCtl\Debug\forkguard.exe'); Destination = 'forkguard.exe' },
    @{ Source = (Join-Path $ProjectRoot 'out\ForkGuardCtl\Debug\forkguard.pdb'); Destination = 'forkguard-app.pdb' }
)
foreach ($Artifact in $BuildArtifacts) {
    if (-not (Test-Path -LiteralPath $Artifact.Source -PathType Leaf)) {
        throw "Expected build artifact is missing: $($Artifact.Source)"
    }
}

# Refuse to package a driver signed by a certificate other than the one shipped.
$DriverSignature = Get-AuthenticodeSignature -FilePath $BuildArtifacts[0].Source
$PackageCertificatePath = Join-Path $SeedPackage 'ForkGuard.cer'
if (-not $DriverSignature.SignerCertificate -or -not (Test-Path -LiteralPath $PackageCertificatePath -PathType Leaf)) {
    throw 'The built driver signature or the package certificate is missing.'
}
$PackageCertificate = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($PackageCertificatePath)
if ($DriverSignature.SignerCertificate.Thumbprint -ne $PackageCertificate.Thumbprint) {
    throw 'The built driver is not signed with the certificate included in Ready. Package transfer was skipped.'
}

New-Item -ItemType Directory -Path $PackagePath -Force | Out-Null
# Merge the runtime/support files from Ready. Existing files are overwritten by
# the current build; unrelated files in the package folder are left untouched.
Copy-Item -Path (Join-Path $SeedPackage '*') -Destination $PackagePath -Recurse -Force
foreach ($Artifact in $BuildArtifacts) {
    Copy-Item -LiteralPath $Artifact.Source -Destination (Join-Path $PackagePath $Artifact.Destination) -Force
}

$PackageManifest = @(
    Get-ChildItem -LiteralPath $PackagePath -File -Recurse | ForEach-Object {
        $RelativePath = $_.FullName.Substring($PackagePath.TrimEnd('\').Length + 1)
        [pscustomobject]@{
            RelativePath = $RelativePath
            Hash = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash
        }
    }
)
if ($PackageManifest.Count -eq 0) {
    throw "No files were found in package folder: $PackagePath"
}

$Session = $null
try {
    Write-Host "Connecting to $VmName over PowerShell Direct..."
    $Session = New-PSSession -VMName $VmName -Credential $Credential -ErrorAction Stop
    Invoke-Command -Session $Session -ArgumentList $VmPackagePath -ScriptBlock {
        param($DestinationPath)
        New-Item -ItemType Directory -Path $DestinationPath -Force | Out-Null
    } | Out-Null

    Copy-Item -Path (Join-Path $PackagePath '*') -Destination $VmPackagePath `
        -ToSession $Session -Recurse -Force -ErrorAction Stop

    $GuestManifest = Invoke-Command -Session $Session -ArgumentList $VmPackagePath, (,$PackageManifest) -ScriptBlock {
        param($DestinationPath, $Manifest)
        foreach ($Entry in $Manifest) {
            $GuestFile = Join-Path $DestinationPath $Entry.RelativePath
            if (-not (Test-Path -LiteralPath $GuestFile -PathType Leaf)) {
                throw "Transferred package file is missing: $GuestFile"
            }
            [pscustomobject]@{
                RelativePath = $Entry.RelativePath
                Hash = (Get-FileHash -LiteralPath $GuestFile -Algorithm SHA256).Hash
            }
        }
    }

    foreach ($Entry in $PackageManifest) {
        $GuestEntry = $GuestManifest | Where-Object { $_.RelativePath -eq $Entry.RelativePath } | Select-Object -First 1
        if (-not $GuestEntry -or $GuestEntry.Hash -ne $Entry.Hash) {
            throw "Package verification failed for '$($Entry.RelativePath)' on $VmName."
        }
    }
}
finally {
    if ($Session) {
        Remove-PSSession -Session $Session
    }
}

Write-Host "Build succeeded. Package: $PackagePath"
Write-Host "Transferred and SHA-256 verified $($PackageManifest.Count) files to ${VmName}:$VmPackagePath"
Write-Host 'The script updates the package only; it does not install/restart the driver or launch a workload.'
