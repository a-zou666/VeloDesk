param([switch]$RequireComplete)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$outputDir = Join-Path $projectRoot 'output'
$version = (Get-Content -LiteralPath (Join-Path $projectRoot 'apps/windows-rust/VERSION') -Raw).Trim()
if ($version -notmatch '^\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?$') { throw 'Invalid Windows release version' }
$androidSource = Get-Content -LiteralPath (Join-Path $projectRoot 'apps/android/app/build.gradle') -Raw
$androidMatch = [regex]::Match($androidSource, '(?m)^\s*versionName\s+([''"])([^''"\r\n]+)\1\s*$')
if (-not $androidMatch.Success) { throw 'Cannot read Android release version' }
$androidVersion = $androidMatch.Groups[2].Value -replace '-alpha$', ''

# Rebuild the inventory from explicit current-version outputs, so separate platform
# builds retain each other's packages without importing stale manifest entries.
$definitions = @(
    foreach ($arch in @('x64', 'arm64')) {
        $suffix = if ($arch -eq 'arm64') { '-arm64' } else { '' }
        foreach ($kind in @('Setup.exe', 'portable.zip')) {
            [pscustomobject]@{ platform = 'Windows'; version = $version; architecture = $arch; packageType = $(if ($kind -eq 'Setup.exe') { 'installer' } else { 'portable' }); file = "output/VeloDesk-Windows-$version$suffix-$kind" }
        }
    }
    [pscustomobject]@{ platform = 'Android'; version = $androidVersion; architecture = 'universal'; packageType = 'release-apk'; file = "output/android/VeloDesk-Android-$androidVersion.apk" }
    foreach ($arch in @('amd64', 'arm64')) {
        [pscustomobject]@{ platform = 'Linux'; version = $version; architecture = $arch; packageType = 'server-binary'; file = "output/linux-server/velodesk-server-linux-$arch" }
        [pscustomobject]@{ platform = 'Linux'; version = $version; architecture = $arch; packageType = 'server-archive'; file = "output/linux-server/velodesk-server-linux-$arch-$version.tar.gz" }
    }
)
$packages = @(foreach ($item in $definitions) {
    $path = Join-Path $projectRoot $item.file
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        if ($RequireComplete) { throw "Missing release package $($item.file)" }
        continue
    }
    $size = (Get-Item -LiteralPath $path).Length
    if ($size -eq 0) { throw "Empty release package $($item.file)" }
    $item | Add-Member -NotePropertyName sizeBytes -NotePropertyValue $size
    $item | Add-Member -NotePropertyName sha256 -NotePropertyValue (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    $item
})
if ($packages.Count -eq 0) { throw 'No current release packages found' }
$manifest = [pscustomobject]@{ product = 'VeloDesk'; generatedAtUtc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ'); packages = $packages }
$instructions = @(
    '# VeloDesk manual installation packages'
    ''
    'Choose the package for your device. SHA256.json and SHA256SUMS.txt cover every listed package.'
    ''
    foreach ($item in $packages) { "- $($item.platform) $($item.architecture) $($item.packageType) — $([IO.Path]::GetFileName($item.file))" }
    ''
    'Windows setup installs VeloDesk. Android APKs use the existing development signing key for manual installation.'
    'Linux packages provide signaling and relay servers. Extract the archive before following deploy/install-server.sh.'
)
$sums = @($packages | ForEach-Object { "$($_.sha256)  $([IO.Path]::GetFileName($_.file))" })
$utf8 = [Text.UTF8Encoding]::new($false)
[IO.File]::WriteAllText((Join-Path $outputDir 'SHA256.json'), ($manifest | ConvertTo-Json -Depth 5) + "`n", $utf8)
[IO.File]::WriteAllText((Join-Path $outputDir 'SHA256SUMS.txt'), ($sums -join "`n") + "`n", [Text.Encoding]::ASCII)
[IO.File]::WriteAllText((Join-Path $outputDir 'INSTALL-MANUALLY.txt'), ($instructions -join "`n") + "`n", $utf8)
Write-Output "Verified $($packages.Count) release packages in $outputDir/SHA256.json"
