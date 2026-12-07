[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$SourceRoot,
    [Parameter(Mandatory)]
    [string]$OutputRoot,
    [string]$BinsListPath
)

$ErrorActionPreference = 'Stop'

# If this script (Windows PowerShell 5.1, launched via -File) ends up running as a
# grandchild of a PowerShell 7+ (pwsh) session -- e.g. someone runs build.cmd from
# a pwsh terminal, which spawns cmd.exe, which spawns this -- it inherits pwsh's own
# PSModulePath entries. Those list pwsh's Core-edition copy of Microsoft.PowerShell.Utility
# ahead of 5.1's own, so auto-loading Import-PowerShellDataFile below picks the
# edition-incompatible one and fails with "term ... is not recognized". Resetting to the
# OS-registered machine/user module path (never mutated by a parent pwsh session) avoids
# that regardless of what shell this got launched from.
$env:PSModulePath = @(
    [System.Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')
    [System.Environment]::GetEnvironmentVariable('PSModulePath', 'User')
) -join ';'

if ([string]::IsNullOrWhiteSpace($BinsListPath)) {
    $BinsListPath = Join-Path $PSScriptRoot 'bins.txt'
}

function Test-IsElevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-RequiredProperty {
    param(
        [hashtable]$Tool,
        [string]$Property,
        [string]$ManifestPath
    )

    $value = $Tool[$Property]
    if ($null -eq $value -or [string]::IsNullOrWhiteSpace([string]$value)) {
        throw "Tool entry in $ManifestPath is missing the required '$Property' property."
    }
    return [string]$value
}

# bins.txt: one tool name per line (# comments allowed), e.g. "ffmpeg". A single name is
# tried against all three package managers -- see the priority-order comment above
# Install-PortableBin below for exactly how. An optional "bucket/" prefix (Scoop's syntax for
# a package outside its `main` bucket, e.g. "extras/mkvtoolnix") is still accepted, since only
# Scoop needs it -- winget/Chocolatey lookups always use just the part after the last "/".
function Get-PackageNamesFromList {
    param([string]$ListPath)

    $packages = [System.Collections.Generic.List[string]]::new()
    if (-not (Test-Path -LiteralPath $ListPath -PathType Leaf)) {
        return $packages
    }

    foreach ($line in Get-Content -LiteralPath $ListPath) {
        $package = $line.Trim()
        if ([string]::IsNullOrWhiteSpace($package) -or $package.StartsWith('#')) {
            continue
        }
        if ($package -notmatch '^(?:[A-Za-z0-9._-]+/)?[A-Za-z0-9._+-]+$') {
            throw "Invalid package name in ${ListPath}: $package"
        }
        if (-not $packages.Contains($package)) {
            $packages.Add($package)
        }
    }
    return $packages
}

function Copy-ToolFilesToBin {
    param(
        [string]$InstallLocation,
        [string]$BinName
    )

    $sourceDirectories = @(Get-ChildItem -Path $InstallLocation -Filter '*.exe' -File -Recurse |
        ForEach-Object DirectoryName |
        Sort-Object -Unique)
    if ($sourceDirectories.Count -eq 0) {
        throw "No executable files found under: $InstallLocation"
    }

    $toolBin = Join-Path (Join-Path $OutputRoot 'bin') $BinName
    New-Item -ItemType Directory -Force -Path $toolBin | Out-Null
    foreach ($sourceDirectory in $sourceDirectories) {
        Copy-Item -Path (Join-Path $sourceDirectory '*') -Destination $toolBin -Recurse -Force
    }
}

function Invoke-Scoop {
    param([string[]]$Arguments)

    & scoop @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Scoop command failed: scoop $($Arguments -join ' ')"
    }
}

function Ensure-ScoopBucket {
    param([string]$Package)

    if ($Package -notmatch '/') {
        return
    }

    $bucket = $Package.Split('/')[0]
    $knownBuckets = & scoop bucket list
    if ($LASTEXITCODE -ne 0) {
        throw 'Unable to list configured Scoop buckets.'
    }
    if ($knownBuckets -notmatch "(?m)^\s*$([regex]::Escape($bucket))\s+") {
        Invoke-Scoop @('bucket', 'add', $bucket)
    }
}

# Scoop always installs under a predictable scoop\apps\<name>\current\ that `scoop prefix`
# can just report -- used both to detect an already-installed package and, after a fresh
# install, to find where it landed. For a package that isn't installed, `scoop prefix` writes
# its "Could not find app path" message straight to the host (not the success stream) and
# exits non-zero, so `& scoop prefix` itself returns $null in that case -- check for that
# before calling .Trim() on it, rather than assuming it's always a non-empty string.
function Get-ScoopInstallLocation {
    param([string]$PackageName)

    $plainName = $PackageName.Split('/')[-1]
    $packageRoot = & scoop prefix $plainName
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace([string]$packageRoot)) {
        return $null
    }
    $packageRoot = ([string]$packageRoot).Trim()
    if (-not (Test-Path -LiteralPath $packageRoot -PathType Container)) {
        return $null
    }
    return $packageRoot
}

function Install-ScoopPackage {
    param([string]$Package)

    Ensure-ScoopBucket $Package
    Invoke-Scoop @('install', $Package)
}

function Invoke-Winget {
    param(
        [string[]]$Arguments,
        [int[]]$AllowedExitCodes = @()
    )

    & winget @Arguments
    if ($LASTEXITCODE -ne 0 -and $AllowedExitCodes -notcontains $LASTEXITCODE) {
        throw "Winget command failed: winget $($Arguments -join ' ')"
    }
}

# winget treats `install` on an already-installed package as an implicit upgrade attempt and
# fails with this specific code when there's nothing newer to upgrade to ("No applicable
# update found") -- the package is still present and perfectly usable, so this is not a real
# failure to tolerate on the install call below. In practice this fires rarely now, since an
# already-installed package is normally caught by the detection pass before an install is ever
# attempted -- but a package some *other* process already installed at a version winget still
# considers current could still hit it.
$Script:WingetNoApplicableUpdate = -1978335189

# winget has no structured (JSON) output for `search`/`list`, only a column-aligned text table
# -- the Id/Version column boundaries are located from the header text (data rows are padded
# to the same column widths as the header), and the first data row is taken (search is called
# with -n 1 to guarantee that; list can return more than one match for a loose query, so this
# takes the first/top-ranked one there too -- same "ambiguous -> take the top result" policy
# used throughout this file).
function Get-WingetIdFromTable {
    param([string[]]$Lines)

    $headerIndex = -1
    $idStart = -1
    $idEnd = -1
    for ($i = 0; $i -lt $Lines.Count; $i++) {
        $idMatch = [regex]::Match([string]$Lines[$i], '\bId\b')
        $versionMatch = [regex]::Match([string]$Lines[$i], '\bVersion\b')
        if ($idMatch.Success -and $versionMatch.Success) {
            $headerIndex = $i
            $idStart = $idMatch.Index
            $idEnd = $versionMatch.Index
            break
        }
    }
    # Header line, then a "----" divider, then the one data row.
    $dataIndex = $headerIndex + 2
    if ($headerIndex -lt 0 -or $dataIndex -ge $Lines.Count) {
        return $null
    }

    $dataLine = [string]$Lines[$dataIndex]
    if ($dataLine.Length -lt $idEnd) {
        return $null
    }
    $packageId = $dataLine.Substring($idStart, $idEnd - $idStart).Trim()
    if ([string]::IsNullOrWhiteSpace($packageId)) {
        return $null
    }
    return $packageId
}

# bins.txt entries are queries (e.g. "ffmpeg"), not exact winget package Ids -- `--id ... -e`
# only matches the literal Id column, and a plain `winget install <query>` refuses to install
# at all when the query matches more than one package ("Multiple packages found ... Please
# refine the input"). To make that never fail the build, the top match is resolved explicitly
# first and installed by its exact Id.
function Resolve-WingetPackageId {
    param([string]$Query)

    $lines = @(& winget search $Query -n 1 --disable-interactivity --accept-source-agreements 2>&1)
    $packageId = Get-WingetIdFromTable -Lines $lines
    if ($null -eq $packageId) {
        throw "No winget package found matching: $Query"
    }
    return $packageId
}

function Test-WingetPackageInstalled {
    param([string]$Query)

    $lines = @(& winget list $Query --disable-interactivity --accept-source-agreements 2>&1)
    return Get-WingetIdFromTable -Lines $lines
}

function Get-UninstallRegistrySnapshot {
    $keyPaths = @(
        'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*',
        'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*',
        'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*'
    )
    $snapshot = @{}
    foreach ($entry in (Get-ItemProperty -Path $keyPaths -ErrorAction SilentlyContinue)) {
        $snapshot[$entry.PSPath] = $entry
    }
    return $snapshot
}

function Get-UninstallEntryLocation {
    param($Entry)

    if ($Entry.InstallLocation -and (Test-Path -LiteralPath $Entry.InstallLocation -PathType Container)) {
        return $Entry.InstallLocation
    }
    if ($Entry.DisplayIcon) {
        $iconPath = $Entry.DisplayIcon -replace ',-?\d+$', ''
        $iconDirectory = Split-Path -Path $iconPath -Parent
        if ($iconDirectory -and (Test-Path -LiteralPath $iconDirectory -PathType Container)) {
            return $iconDirectory
        }
    }
    return $null
}

# Unlike Scoop/Chocolatey (which always install under one predictable root a simple query can
# report), winget has no equivalent "where did this land" query -- installers it drives are
# far more varied (MSI, EXE, MSIX/Store) and don't all land somewhere copyable at all. A
# package winget wraps itself (a zip/portable-type install, rather than a self-registering
# installer) always gets an ARP (registry Uninstall) entry keyed "<Id>_<Source>", e.g.
# "Gyan.FFmpeg_Microsoft.Winget.Source_8wekyb3d8bbwe" -- matching that prefix finds the right
# entry directly, whether the package was just installed or was already present before this
# run. Traditional self-registering installers (MSI/EXE) use an arbitrary GUID-style key name
# instead, so those can only be found by diffing the registry before/after a fresh install --
# pass $BeforeSnapshot for that (omit it, i.e. pass $null, when only detecting an
# already-installed package, since there's no "before" to diff against in that case). An
# MSIX/Store package (sandboxed under WindowsApps, no free-standing install directory) isn't
# portable-copyable by either method.
function Get-WingetInstallLocation {
    param(
        [string]$ResolvedId,
        [hashtable]$BeforeSnapshot
    )

    $after = Get-UninstallRegistrySnapshot
    $nativeEntry = $after.Values | Where-Object {
        (Split-Path -Path $_.PSPath -Leaf) -like "$ResolvedId*"
    } | Select-Object -First 1
    if ($null -ne $nativeEntry) {
        $location = Get-UninstallEntryLocation -Entry $nativeEntry
        if ($null -ne $location) {
            return $location
        }
    }

    if ($null -eq $BeforeSnapshot) {
        return $null
    }
    foreach ($key in $after.Keys) {
        if ($BeforeSnapshot.ContainsKey($key)) {
            continue
        }
        $location = Get-UninstallEntryLocation -Entry $after[$key]
        if ($null -ne $location) {
            return $location
        }
    }
    return $null
}

function Install-WingetPackage {
    param([string]$ResolvedId)

    $before = Get-UninstallRegistrySnapshot
    Invoke-Winget @('install', '--id', $ResolvedId, '-e', '--silent', '--accept-package-agreements', '--accept-source-agreements') -AllowedExitCodes @($Script:WingetNoApplicableUpdate)
    $location = Get-WingetInstallLocation -ResolvedId $ResolvedId -BeforeSnapshot $before
    if ($null -eq $location) {
        throw "Unable to determine install location for winget package: $ResolvedId (no registry Uninstall entry with a usable InstallLocation/DisplayIcon -- MSIX/Store packages aren't supported)"
    }
    return $location
}

function Invoke-Choco {
    param([string[]]$Arguments)

    & choco @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Chocolatey command failed: choco $($Arguments -join ' ')"
    }
}

function Get-ChocolateyInstallRoot {
    if ([string]::IsNullOrWhiteSpace($env:ChocolateyInstall)) {
        return 'C:\ProgramData\chocolatey'
    }
    return $env:ChocolateyInstall
}

# Chocolatey always extracts a package's own files under one predictable root,
# $env:ChocolateyInstall\lib\<packageId>\, so a query is just a Test-Path -- used both to
# detect an already-installed package and, after a fresh install, to find where it landed.
# This only works for packages that ship their own binaries as a "portable" package under
# lib\<packageId>\ (e.g. Chocolatey's `ffmpeg` package extracts a zip straight into its own
# tools\ folder); a package that just wraps a separate installer (MSI/EXE) has nothing
# copyable there.
function Get-ChocoInstallLocation {
    param([string]$PackageName)

    $packageRoot = Join-Path (Join-Path (Get-ChocolateyInstallRoot) 'lib') $PackageName
    if (-not (Test-Path -LiteralPath $packageRoot -PathType Container)) {
        return $null
    }
    return $packageRoot
}

# Chocolatey's default install root (C:\ProgramData\chocolatey) needs an elevated process to
# write to it -- unlike scoop/winget, which install per-user and never need this. Which
# package manager ends up installing a given bins.txt entry is only known once winget and
# Scoop have already been tried (see Install-PortableBin below), so elevation can't be decided
# upfront from the list alone -- it's requested lazily, the moment a Chocolatey install
# actually turns out to be necessary. The relaunch re-runs this entire script rather than just
# the one choco call, so scoop/winget/choco all keep resolving against one consistent
# PATH/environment; entries already handled by the non-elevated pass are simply detected as
# already-installed again in the elevated re-run (cheap and idempotent) rather than
# reinstalled.
function Invoke-SelfElevatedRelaunch {
    Write-Host 'A Chocolatey install is required and needs administrator rights -- relaunching this script as Administrator...'
    $relaunchArguments = @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $PSCommandPath,
        '-SourceRoot', $SourceRoot,
        '-OutputRoot', $OutputRoot,
        '-BinsListPath', $BinsListPath
    )
    $argumentLine = ($relaunchArguments | ForEach-Object { '"' + $_ + '"' }) -join ' '
    try {
        $elevatedProcess = Start-Process -FilePath 'powershell.exe' -ArgumentList $argumentLine -Verb RunAs -Wait -PassThru
    }
    catch {
        Write-Error "Elevation was required to install a Chocolatey package but was not granted: $($_.Exception.Message)"
        exit 1
    }
    exit $elevatedProcess.ExitCode
}

# For each bins.txt entry: first, check whether it's already installed -- winget, then Scoop,
# then Chocolatey, in that order -- and if so, just copy it into bin\ as it stands, without
# reinstalling or upgrading anything. Only when it isn't found anywhere does this fall through
# to actually installing it, trying the same three package managers in the same order and
# stopping at whichever one turns out to actually have it.
function Install-PortableBin {
    param([string]$Entry)

    $plainName = $Entry.Split('/')[-1]
    $hasWinget = $null -ne (Get-Command winget -ErrorAction SilentlyContinue)
    $hasScoop = $null -ne (Get-Command scoop -ErrorAction SilentlyContinue)
    $hasChoco = $null -ne (Get-Command choco -ErrorAction SilentlyContinue)

    $location = $null
    $source = $null
    $wingetId = $null

    if ($hasWinget) {
        $installedId = Test-WingetPackageInstalled -Query $plainName
        if ($null -ne $installedId) {
            $found = Get-WingetInstallLocation -ResolvedId $installedId -BeforeSnapshot $null
            if ($null -ne $found) {
                $location = $found
                $source = 'winget'
                $wingetId = $installedId
            }
        }
    }
    if ($null -eq $location -and $hasScoop) {
        $found = Get-ScoopInstallLocation -PackageName $Entry
        if ($null -ne $found) {
            $location = $found
            $source = 'scoop'
        }
    }
    if ($null -eq $location -and $hasChoco) {
        $found = Get-ChocoInstallLocation -PackageName $plainName
        if ($null -ne $found) {
            $location = $found
            $source = 'choco'
        }
    }

    if ($null -eq $location) {
        if ($hasWinget) {
            try {
                $resolvedId = Resolve-WingetPackageId -Query $plainName
                $location = Install-WingetPackage -ResolvedId $resolvedId
                $source = 'winget'
                $wingetId = $resolvedId
            }
            catch {
                Write-Host "  winget: $($_.Exception.Message)"
            }
        }
        if ($null -eq $location -and $hasScoop) {
            try {
                Install-ScoopPackage -Package $Entry
                $found = Get-ScoopInstallLocation -PackageName $Entry
                if ($null -eq $found) {
                    throw "Unable to locate installed Scoop package: $Entry"
                }
                $location = $found
                $source = 'scoop'
            }
            catch {
                Write-Host "  scoop: $($_.Exception.Message)"
            }
        }
        if ($null -eq $location -and $hasChoco) {
            if (-not (Test-IsElevated)) {
                Invoke-SelfElevatedRelaunch
            }
            try {
                Invoke-Choco @('install', $plainName, '-y', '--no-progress', '--limit-output')
                $found = Get-ChocoInstallLocation -PackageName $plainName
                if ($null -eq $found) {
                    throw "Unable to locate installed Chocolatey package: $plainName"
                }
                $location = $found
                $source = 'choco'
            }
            catch {
                Write-Host "  choco: $($_.Exception.Message)"
            }
        }
    }

    if ($null -eq $location) {
        throw "Package '$Entry' was not found already installed, and could not be installed, via winget, Scoop, or Chocolatey."
    }

    Copy-ToolFilesToBin -InstallLocation $location -BinName $plainName
    $viaSuffix = if ($wingetId -and $wingetId -ne $plainName) { " (winget: $wingetId)" } else { '' }
    Write-Host "Added $source package to portable bin: $Entry$viaSuffix -> bin\$plainName"
}

function Install-PortableModule {
    param(
        [hashtable]$Module,
        [string]$ManifestPath
    )

    $name = Get-RequiredProperty $Module 'Name' $ManifestPath
    $version = if ($null -eq $Module.Version) { '' } else { [string]$Module.Version }
    $modulesRoot = Join-Path $OutputRoot 'modules'
    $moduleRoot = Join-Path $modulesRoot $name
    $moduleManifest = $null
    if (-not [string]::IsNullOrWhiteSpace($version)) {
        $versionManifest = Join-Path $moduleRoot "$version\$name.psd1"
        if (Test-Path -LiteralPath $versionManifest -PathType Leaf) {
            $moduleManifest = Get-Item -LiteralPath $versionManifest
        }
    }
    elseif (Test-Path -LiteralPath $moduleRoot -PathType Container) {
        Get-ChildItem -Path $moduleRoot -Filter "$name.psd1" -File -Recurse | Select-Object -First 1
    }
    if ($null -ne $moduleManifest) {
        Write-Host "Portable PowerShell module already available: $name"
        return
    }

    if ($null -eq (Get-Command Save-Module -ErrorAction SilentlyContinue)) {
        throw 'Save-Module is unavailable. Install or update PowerShellGet before building the portable release.'
    }

    # Windows PowerShell 5.1 can otherwise negotiate an obsolete TLS protocol with the Gallery.
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    New-Item -ItemType Directory -Force -Path $modulesRoot | Out-Null
    $saveModuleParameters = @{
        Name          = $name
        Repository    = 'PSGallery'
        Path          = $modulesRoot
        Force         = $true
        AcceptLicense = $true
    }
    if (-not [string]::IsNullOrWhiteSpace($version)) {
        $saveModuleParameters.RequiredVersion = $version
    }
    $versionLabel = if ([string]::IsNullOrWhiteSpace($version)) { 'latest' } else { $version }
    Write-Host "Saving portable PowerShell module: $name $versionLabel"
    Save-Module @saveModuleParameters

    $moduleManifest = Get-ChildItem -Path $moduleRoot -Filter "$name.psd1" -File -Recurse | Select-Object -First 1
    if ($null -eq $moduleManifest) {
        throw "Portable module was not installed under: $moduleRoot"
    }
}

# ps_scripts/ and bins.txt are both optional per project -- a missing ps_scripts folder just
# means this project ships no PowerShell scripts (and so no requirements.psd1 module
# manifests to read either), same as an empty/missing bins.txt meaning no external CLI tools
# to fetch. Neither is a build error.
$binEntries = Get-PackageNamesFromList -ListPath $BinsListPath

foreach ($entry in $binEntries) {
    # A bins.txt entry can legitimately go stale (removed/renamed everywhere, a typo, or just
    # not present on any of the three package managers) without that being worth failing the
    # whole build over -- warn and move on to the next entry instead. This also covers the
    # case where none of winget/Scoop/Chocolatey are installed on this machine at all: every
    # entry just warns and is skipped rather than the build failing outright.
    try {
        Install-PortableBin -Entry $entry
    }
    catch {
        Write-Warning "Skipping package '$entry': $($_.Exception.Message)"
    }
}

if (Test-Path -LiteralPath $SourceRoot -PathType Container) {
    $manifestFiles = Get-ChildItem -Path $SourceRoot -Filter 'requirements.psd1' -File -Recurse
    foreach ($manifestFile in $manifestFiles) {
        $manifest = Import-PowerShellDataFile -LiteralPath $manifestFile.FullName
        if ($null -eq $manifest.Modules) {
            throw "Manifest $($manifestFile.FullName) must define a Modules array."
        }
        if ($null -ne $manifest.Modules) {
            foreach ($module in $manifest.Modules) {
                if ($module -isnot [hashtable]) {
                    throw "Each entry in $($manifestFile.FullName)\Modules must be a hashtable."
                }
                Install-PortableModule $module $manifestFile.FullName
            }
        }
    }
}
