param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][string]$SigningDirectory,
    [switch]$VerifyAndOverlay
)

$ErrorActionPreference = 'Stop'
$package = (Resolve-Path -LiteralPath $PackageDirectory).ProviderPath
# Promotion replaces these with the original OBS Project signed files.
$gameCapture = @(
    'data/obs-plugins/win-capture/get-graphics-offsets32.exe'
    'data/obs-plugins/win-capture/get-graphics-offsets64.exe'
    'data/obs-plugins/win-capture/graphics-hook32.dll'
    'data/obs-plugins/win-capture/graphics-hook64.dll'
    'data/obs-plugins/win-capture/inject-helper32.exe'
    'data/obs-plugins/win-capture/inject-helper64.exe'
)

function Assert-WindowsBinary([string]$Path) {
    $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($Path))
    try {
        if ($reader.BaseStream.Length -lt 64 -or $reader.ReadUInt16() -ne 0x5a4d) {
            throw "Expected a Windows PE binary: $Path"
        }
        $reader.BaseStream.Position = 0x3c
        $header = $reader.ReadUInt32()
        if ($header -gt $reader.BaseStream.Length - 4) {
            throw "Missing PE header: $Path"
        }
        $reader.BaseStream.Position = $header
        if ($reader.ReadUInt32() -ne 0x4550) {
            throw "Invalid PE signature: $Path"
        }
    } finally {
        $reader.Dispose()
    }
}

function Test-ReleaseSignature([string]$Path, [string]$PinnedInputPath) {
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($signature.Status -ne 'Valid' -or $signature.SignatureType -ne 'Authenticode') {
        return $false
    }
    $publisher = $signature.SignerCertificate.GetNameInfo('SimpleName', $false)
    if ($publisher -ceq 'Logitech Inc') { return $null -ne $signature.TimeStamperCertificate }
    # Only digest-pinned libobs inputs can retain CEF's vendor signatures.
    # Every file returned from the signing runner must still be signed by Logitech.
    return ($publisher -ceq 'Microsoft Corporation' -and $PinnedInputPath -cin @(
        'obs-plugins/64bit/d3dcompiler_47.dll'
        'obs-plugins/64bit/dxil.dll'
    ))
}

$relativePaths = @(
    Get-ChildItem -LiteralPath $package -File -Recurse | ForEach-Object {
        if ($_.Extension -in '.dll', '.exe', '.node') {
            $relative = [IO.Path]::GetRelativePath($package, $_.FullName).Replace('\', '/')
            if ($relative -notin $gameCapture) {
                Assert-WindowsBinary $_.FullName
                $relative
            }
        }
    } | Sort-Object
)

foreach ($required in 'obs_studio_client.node', 'obs64.exe', 'osn-crashpad-bridge.dll') {
    if ($required -notin $relativePaths) {
        throw "Missing OSN release binary: $required"
    }
}

# Preserve valid input signatures when the Windows libobs archive was pinned by digest.
# The hosted build and publish jobs derive the same signing list from the same tree.
if ($env:SignedLibOBSWindowsSHA256) {
    if ($env:SignedLibOBSWindowsSHA256 -notmatch '^[a-f0-9]{64}$') {
        throw 'SignedLibOBSWindowsSHA256 must be a SHA-256 digest'
    }
    $relativePaths = @($relativePaths | Where-Object {
        -not (Test-ReleaseSignature (Join-Path $package $_) -PinnedInputPath $_)
    })
}

if ($VerifyAndOverlay) {
    . "$PSScriptRoot/Assert-SignedPeMatchesSource.ps1"
    $signedRoot = (Resolve-Path -LiteralPath $SigningDirectory).ProviderPath
    $signedFiles = @(Get-ChildItem -LiteralPath $signedRoot -File -Recurse)
    if ($signedFiles.Count -ne $relativePaths.Count) {
        throw "Expected $($relativePaths.Count) signed files, found $($signedFiles.Count)"
    }
    foreach ($relative in $relativePaths) {
        $file = Join-Path $signedRoot $relative
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
            throw "Missing signed file: $relative"
        }
        if (-not (Test-ReleaseSignature $file)) {
            throw "Expected a valid timestamped embedded Logitech Inc signature on $relative"
        }
        Assert-SignedPeMatchesSource -Source (Join-Path $package $relative) -Signed $file
    }
    foreach ($relative in $relativePaths) {
        Copy-Item -LiteralPath (Join-Path $signedRoot $relative) -Destination (Join-Path $package $relative)
    }
} else {
    foreach ($relative in $relativePaths) {
        $destination = Join-Path $SigningDirectory $relative
        New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $package $relative) -Destination $destination
    }
}

Write-Host "$($relativePaths.Count) Windows release binaries"
