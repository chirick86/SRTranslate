[CmdletBinding()]
param(
	[string]$PythonExe = "py",
	[string]$SourceRoot,
	[string]$OutputRoot
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($SourceRoot)) {
	# Fallback for ad-hoc standalone testing only -- build.cmd always passes
	# -SourceRoot explicitly (src\.<project>\py_scripts; see the project .cpp's FindScriptsRoot()),
	# since it's the one place that already knows the current project's name.
	$SourceRoot = Join-Path $PSScriptRoot "src\.main\py_scripts"
}
if ([string]::IsNullOrWhiteSpace($OutputRoot)) {
	# Parent of the py_scripts folder this script produces -- e.g.
	# builds\main\resources, not builds\main\resources\py_scripts.
	# PyInstaller's COLLECT(name='py_scripts') below appends that folder name itself
	# (COLLECT's "name" always nests one level under --distpath).
	$OutputRoot = Join-Path $PSScriptRoot "builds\main\resources"
}

function Invoke-Checked {
	param([string[]]$Command)

	& $Command[0] $Command[1..($Command.Count - 1)]
	if ($LASTEXITCODE -ne 0) {
		throw "Command failed with exit code ${LASTEXITCODE}: $($Command -join ' ')"
	}
}

function Get-ProjectRoot {
	param([System.IO.DirectoryInfo]$Directory, [string]$RootPath)

	$current = $Directory
	while ($null -ne $current -and $current.FullName.StartsWith($RootPath, [System.StringComparison]::OrdinalIgnoreCase)) {
		if (Test-Path (Join-Path $current.FullName "pyproject.toml")) {
			return $current
		}
		$current = $current.Parent
	}
	return $null
}

# Spec-file literal for a Windows path: a Python raw string, single-quote-escaped. Raw
# strings can't end in an odd number of backslashes, but these are always file paths (never
# bare directory paths), so that can't happen here.
function ConvertTo-PySpecPathLiteral {
	param([string]$Path)
	return "r'" + ($Path -replace "'", "\'") + "'"
}

if (-not (Test-Path $SourceRoot)) {
	Write-Host "Python scripts folder not found: $SourceRoot -- nothing to build."
	exit 0
}

$sourceRootPath = (Resolve-Path $SourceRoot).Path
$workRoot = Join-Path $PSScriptRoot ".cforms-build"
$venvPath = Join-Path $workRoot "venv"
$venvPython = Join-Path $venvPath "Scripts\python.exe"
$utf8Manifest = Join-Path $PSScriptRoot "python-app.manifest"
if (-not (Test-Path $utf8Manifest)) {
	throw "UTF-8 app manifest not found: $utf8Manifest"
}
$unbufferedHook = Join-Path $PSScriptRoot "python-app-unbuffered-stdio.py"
if (-not (Test-Path $unbufferedHook)) {
	throw "Unbuffered-stdio runtime hook not found: $unbufferedHook"
}

if (-not (Test-Path $venvPython)) {
	Invoke-Checked @($PythonExe, "-m", "venv", $venvPath)
}

Invoke-Checked @($venvPython, "-m", "pip", "install", "--upgrade", "pip", "pyinstaller")
New-Item -ItemType Directory -Force -Path $OutputRoot | Out-Null

$scriptFiles = Get-ChildItem -Path $sourceRootPath -Filter "*.py" -File -Recurse |
Where-Object { $_.DirectoryName -notmatch "[\\/]__pycache__(?:[\\/]|$)" -and $_.BaseName -ne "__init__" }

# Every discovered script becomes one Analysis+EXE block in one shared spec file instead of
# its own separate PyInstaller invocation, so the final COLLECT below bundles all of them
# into a single py_scripts\ folder with one shared _internal\ (PyInstaller's own documented
# "multipackage bundle" pattern) rather than N folders each duplicating the same
# dependencies. Each script still keeps whatever other scripts it can see via a plain Python
# import (e.g. Countflix.py importing compactVO.py/CountSrt.py, both sitting next to it in
# py_scripts\count\) exactly as before -- that's resolved by PyInstaller's own static
# analysis of each entry script from its original location, unaffected by how the outputs
# get collected afterwards.
$builtProjects = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
$usedNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
$specBlocks = New-Object System.Collections.Generic.List[string]
$collectEntries = New-Object System.Collections.Generic.List[string]

function Add-Bundle {
	param([string]$EntryScriptPath, [string]$ApplicationName, [string[]]$PathEx)

	if (-not $usedNames.Add($ApplicationName)) {
		throw "Two Python scripts would both produce '$ApplicationName.exe' (from $EntryScriptPath). " +
			"Every script under $sourceRootPath needs a unique filename now that they all build flat " +
			"into one py_scripts\ folder -- rename one of them."
	}

	# Spec identifiers can't contain characters PyInstaller's own name validation (or Python
	# syntax) would reject; the exe's actual on-disk name still comes from EXE(name=...) below.
	$safeId = $ApplicationName -replace '[^A-Za-z0-9_]', '_'
	$pathexLiteral = ($PathEx | ForEach-Object { ConvertTo-PySpecPathLiteral $_ }) -join ', '

	$specBlocks.Add(@"
a_$safeId = Analysis(
    [$(ConvertTo-PySpecPathLiteral $EntryScriptPath)],
    pathex=[$pathexLiteral],
    runtime_hooks=[$(ConvertTo-PySpecPathLiteral $unbufferedHook)],
)
pyz_$safeId = PYZ(a_$safeId.pure)
exe_$safeId = EXE(
    pyz_$safeId,
    a_$safeId.scripts,
    [],
    exclude_binaries=True,
    name='$ApplicationName',
    console=True,
    manifest=$(ConvertTo-PySpecPathLiteral $utf8Manifest),
)
"@)
	$collectEntries.Add("exe_$safeId, a_$safeId.binaries, a_$safeId.zipfiles, a_$safeId.datas")
}

foreach ($script in $scriptFiles) {
	$projectRoot = Get-ProjectRoot -Directory $script.Directory -RootPath $sourceRootPath
	$isPackageEntry = $script.BaseName -eq "__main__" -and $null -ne $projectRoot

	if ($null -ne $projectRoot -and -not $isPackageEntry) {
		continue
	}
	if ($script.BaseName -eq "__main__" -and -not $isPackageEntry) {
		continue
	}

	$requirementsPath = if ($null -ne $projectRoot) {
		Join-Path $projectRoot.FullName "requirements.txt"
	}
 else {
		Join-Path $script.DirectoryName "requirements.txt"
	}
	if (Test-Path $requirementsPath) {
		Write-Host "Installing requirements: $requirementsPath"
		Invoke-Checked @($venvPython, "-m", "pip", "install", "-r", $requirementsPath)
	}
 else {
		Write-Host "No requirements.txt: $($script.FullName)"
	}

	if ($isPackageEntry) {
		if (-not $builtProjects.Add($projectRoot.FullName)) {
			continue
		}

		$packageName = $script.Directory.Name
		Invoke-Checked @($venvPython, "-m", "pip", "install", $projectRoot.FullName)
		$entryPath = Join-Path $workRoot "$($projectRoot.Name)-launcher.py"
		@"
from $packageName.cli import main

main()
"@ | Set-Content -Path $entryPath -Encoding utf8
		Add-Bundle -EntryScriptPath $entryPath -ApplicationName $projectRoot.Name -PathEx @($projectRoot.FullName)
		continue
	}

	Add-Bundle -EntryScriptPath $script.FullName -ApplicationName $script.BaseName -PathEx @()
}

if ($specBlocks.Count -eq 0) {
	Write-Host "No Python scripts found under $sourceRootPath -- nothing to build."
	exit 0
}

$specPath = Join-Path $workRoot "py_scripts.spec"
$specContent = @"
# Auto-generated by build-python-apps.ps1 on every build -- do not edit by hand.
# -*- mode: python ; coding: utf-8 -*-

$($specBlocks -join "`n")
coll = COLLECT(
    $($collectEntries -join ",`n    "),
    strip=False,
    upx=False,
    name='py_scripts',
)
"@
Set-Content -Path $specPath -Value $specContent -Encoding utf8

Invoke-Checked @($venvPython, "-m", "PyInstaller", "--noconfirm", "--clean", "--distpath", $OutputRoot, "--workpath", (Join-Path $workRoot "pyinstaller"), $specPath)
