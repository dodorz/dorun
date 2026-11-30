<#
.SYNOPSIS
    Checks that scoopx exposes the cache in the shape DoRun imports.

.DESCRIPTION
    DoRun does not walk %LOCALAPPDATA%\scoopx\cache itself; it asks scoopx for
    one document and maps it. This script verifies that side of the contract
    without building DoRun, so a scoopx change that breaks the import is caught
    before the launcher silently loses entries.

    It checks, in order:

      1. `scoopx --version` answers (an older build treats --version as a
         package name and tries to install it) and is 1.11.0 or newer, where
         `cache export` was added.
      2. `cache export --json --compress` exits 0 and prints one JSON document.
      3. The document has version 1, tool 'scoopx', and an entries array.
      4. Every entry DoRun would import has what MakeScoopxItem needs:
         a package name, a status it accepts, and at least one entry point.
      5. Every entry point has a label and an absolute path that exists; args
         are an array; env_set values are strings; env_add_path directories are
         absolute and exist.
      6. The exit code of a filter that matches nothing is 1, not 0.

    It also prints the launcher rows DoRun would create, so a human can spot a
    wrong label or a path pointing into the wrong cache root.

.PARAMETER ScoopxBin
    The scoopx command to test. Default: 'scoopx' from PATH.

.PARAMETER DataDir
    Passed to scoopx as --data-dir, for a cache root elsewhere.

.PARAMETER MinVersion
    Minimum acceptable scoopx version. Default: 1.11.0.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts\verify-scoopx-import.ps1

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File scripts\verify-scoopx-import.ps1 `
        -ScoopxBin 'C:\~\.\Tools\Script\scoopx.bat' -DataDir 'D:\scoopx'
#>
[CmdletBinding()]
param(
    [string]$ScoopxBin = 'scoopx',
    [string]$DataDir = '',
    [string]$MinVersion = '1.11.0'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$script:Failures = 0
$script:Checks = 0

function Report {
    param([string]$Id, [bool]$Ok, [string]$Detail = '')
    $script:Checks++
    if (-not $Ok) { $script:Failures++ }
    $verdict = if ($Ok) { 'PASS' } else { 'FAIL' }
    if ($Detail) {
        Write-Host ("RESULT | {0,-4} | {1,-28} | {2}" -f $verdict, $Id, $Detail)
    } else {
        Write-Host ("RESULT | {0,-4} | {1}" -f $verdict, $Id)
    }
}

function Invoke-Scoopx {
    param([string[]]$Arguments, [string]$OutputPath)
    $common = @()
    if ($DataDir) { $common += @('--data-dir', $DataDir) }
    if ($OutputPath) {
        & $ScoopxBin @($common + $Arguments) 2>$null |
            Out-File -FilePath $OutputPath -Encoding utf8
        return $LASTEXITCODE
    }
    $output = & $ScoopxBin @($common + $Arguments) 2>$null
    $script:LastOutput = $output
    return $LASTEXITCODE
}

function Test-AbsolutePath {
    param([string]$Path)
    if (-not $Path) { return $false }
    if ($Path -notmatch '^[A-Za-z]:[\\/]') { return $false }
    return Test-Path -LiteralPath $Path
}

Write-Host "scoopx : $ScoopxBin"
if ($DataDir) { Write-Host "data   : $DataDir" }
Write-Host ''

# ---------------------------------------------------------------- 1. version
$versionExit = Invoke-Scoopx -Arguments @('--version')
$versionText = ($script:LastOutput | Out-String).Trim()
Report -Id 'version/exits' -Ok ($versionExit -eq 0) -Detail "exit $versionExit, '$versionText'"

$versionMatch = [regex]::Match($versionText, '^scoopx\s+(\d+)\.(\d+)\.(\d+)')
Report -Id 'version/parses' -Ok $versionMatch.Success -Detail $versionText
if ($versionMatch.Success) {
    $found = '{0}.{1}.{2}' -f $versionMatch.Groups[1].Value, $versionMatch.Groups[2].Value, $versionMatch.Groups[3].Value
    $ok = ([version]$found -ge [version]$MinVersion)
    Report -Id 'version/minimum' -Ok $ok -Detail "$found (need $MinVersion for 'cache export')"
}

# ----------------------------------------------------------------- 2. export
$tempFile = Join-Path ([IO.Path]::GetTempPath()) ("scoopx-export-{0}.json" -f $PID)
try {
    $exportExit = Invoke-Scoopx -Arguments @('cache', 'export', '--json', '--compress') -OutputPath $tempFile
    Report -Id 'export/exits' -Ok ($exportExit -eq 0) -Detail "exit $exportExit"

    $raw = ''
    if (Test-Path -LiteralPath $tempFile) { $raw = Get-Content -LiteralPath $tempFile -Raw -Encoding UTF8 }
    Report -Id 'export/writes-file' -Ok ([bool]$raw) -Detail "$([int]$raw.Length) bytes"

    $document = $null
    try { $document = $raw | ConvertFrom-Json } catch { $document = $null }
    Report -Id 'export/valid-json' -Ok ($null -ne $document)
    if ($null -eq $document) {
        throw 'The export did not produce parseable JSON; the checks below need it.'
    }

    # --------------------------------------------------------------- 3. shape
    Report -Id 'doc/version' -Ok ($document.version -eq 1) -Detail "version=$($document.version)"
    Report -Id 'doc/tool' -Ok ($document.tool -eq 'scoopx') -Detail "tool=$($document.tool)"
    $entries = @($document.entries)
    Report -Id 'doc/entries-array' -Ok ($document.entries -is [System.Array] -or @($entries).Count -eq 0) `
        -Detail "$(@($entries).Count) entries"

    # ------------------------------------------------- 4/5. entries and points
    $importable = @($entries | Where-Object { $_.status -in @('cached', 'unindexed') })
    $badStatus = @($entries | Where-Object { $_.status -notin @('cached', 'unindexed', 'incomplete', 'no-entry-point') })
    Report -Id 'entries/status-values' -Ok ($badStatus.Count -eq 0) `
        -Detail (($badStatus | ForEach-Object { "$($_.package)=$($_.status)" }) -join ', ')

    $badEntry = @()
    $badPoint = @()
    $badEnv = @()
    $rows = @()
    foreach ($entry in $importable) {
        if (-not $entry.package) { $badEntry += "key $($entry.key): no package name"; continue }
        if (-not $entry.app_dir -or -not (Test-AbsolutePath $entry.app_dir)) {
            $badEntry += "$($entry.package): app_dir is not an absolute existing path ($($entry.app_dir))"
        }
        $points = @($entry.entry_points)
        if ($points.Count -eq 0) { $badEntry += "$($entry.package): no entry_points"; continue }

        foreach ($path in @($entry.env_add_path)) {
            if (-not (Test-AbsolutePath $path)) {
                $badEnv += "$($entry.package): env_add_path '$path' is not an absolute existing path"
            }
        }
        if ($entry.env_set) {
            foreach ($prop in $entry.env_set.PSObject.Properties) {
                if ($prop.Value -isnot [string]) {
                    $badEnv += "$($entry.package): env_set.$($prop.Name) is not a string"
                }
            }
        }

        $usedNames = @{}
        foreach ($point in $points) {
            if (-not $point.label) { $badPoint += "$($entry.package): entry point without a label"; continue }
            if ($point.kind -notin @('bin', 'shortcut', 'shim')) {
                $badPoint += "$($entry.package)/$($point.label): kind '$($point.kind)'"
            }
            if (-not (Test-AbsolutePath $point.path)) {
                $badPoint += "$($entry.package)/$($point.label): path is not an absolute existing file ($($point.path))"
                continue
            }
            if ($point.args -and $point.args -isnot [System.Array]) {
                $badPoint += "$($entry.package)/$($point.label): args is not an array"
            }

            # Mirror MakeScoopxItem: backslashes become spaces, and a second
            # entry point with the same label is renamed after its executable.
            $name = ($point.label -replace '[\\/]', ' ').Trim()
            if ($usedNames.ContainsKey($name.ToLowerInvariant())) {
                $stem = [IO.Path]::GetFileNameWithoutExtension($point.path)
                if ($stem -and -not $usedNames.ContainsKey($stem.ToLowerInvariant())) { $name = $stem }
            }
            $usedNames[$name.ToLowerInvariant()] = $true

            $argumentText = ''
            foreach ($argument in @($point.args)) { if ($argument) { $argumentText += ' "' + $argument + '"' } }
            $rows += [PSCustomObject]@{
                Name = $name
                Kind = $point.kind
                Command = '"' + $point.path + '"' + $argumentText
                Cwd = $entry.app_dir
                Env = if (@($entry.env_add_path).Count + @($entry.env_set.PSObject.Properties).Count) { 'yes' } else { '' }
            }
        }
    }
    Report -Id 'entries/importable' -Ok ($badEntry.Count -eq 0) -Detail (($badEntry | Select-Object -First 4) -join ' ; ')
    Report -Id 'points/complete' -Ok ($badPoint.Count -eq 0) -Detail (($badPoint | Select-Object -First 4) -join ' ; ')
    Report -Id 'env/usable' -Ok ($badEnv.Count -eq 0) -Detail (($badEnv | Select-Object -First 4) -join ' ; ')

    $counted = [int]$document.counts.entry_points
    Report -Id 'counts/entry_points' -Ok ($counted -eq @($rows).Count) -Detail "document=$counted mapped=$(@($rows).Count)"

    # ----------------------------------------------------- 6. exit-code rules
    $missExit = Invoke-Scoopx -Arguments @('cache', 'list', '--json', 'no-such-package-xyzzy')
    Report -Id 'list/json-miss-exit' -Ok ($missExit -eq 1) -Detail "exit $missExit (expected 1)"

    Write-Host ''
    Write-Host "Launcher rows DoRun would build ($(@($rows).Count)):"
    $rows | Sort-Object Name | Format-Table -AutoSize -Property Name, Kind, Env, Cwd | Out-String -Width 200 | Write-Host
    Write-Host 'Sample command lines:'
    $rows | Sort-Object Name | Select-Object -First 8 | ForEach-Object { Write-Host ("  {0,-24} {1}" -f $_.Name, $_.Command) }
}
finally {
    if (Test-Path -LiteralPath $tempFile) { Remove-Item -LiteralPath $tempFile -Force -ErrorAction SilentlyContinue }
}

Write-Host ''
Write-Host ("Result: {0} checks, {1} failed" -f $script:Checks, $script:Failures)
if ($script:Failures -gt 0) { exit 1 }
exit 0
