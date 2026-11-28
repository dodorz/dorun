$ErrorActionPreference = 'Stop'
$appsDir = 'C:\~\Scoop\apps'
$folder = 'C:\~\AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Scoop Apps'

# Refuse to run while a scoop/scoopx write could still be in flight: that is what
# wiped the folder twice (concurrent installs moving it aside).
$running = @(Get-CimInstance Win32_Process -Filter "name='pwsh.exe' or name='powershell.exe'" |
    Where-Object { $_.CommandLine -match 'scoop\s+(install|update|reset|uninstall)' })
if ($running.Count -gt 0) {
    "ABORT: a scoop install/update/reset is still running:"
    $running | ForEach-Object { "  {0}  {1}" -f $_.ProcessId, $_.CommandLine.Substring(0, [Math]::Min(90, $_.CommandLine.Length)) }
    exit 1
}

if (-not (Test-Path -LiteralPath $folder)) { New-Item -ItemType Directory -Path $folder -Force | Out-Null }
$item = Get-Item -LiteralPath $folder -Force
if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
    "ABORT: '$folder' is still a junction -> $($item.Target -join ',')"
    exit 1
}

$shell = New-Object -ComObject WScript.Shell
$created = 0
$skipped = 0

function Get-QualifiedStrings([string]$text) {
    $result = @()
    $i = 0
    while ($i -lt $text.Length) {
        if ($text[$i] -eq [char]'"') {
            $i++
            $sb = New-Object System.Text.StringBuilder
            while ($i -lt $text.Length) {
                $c = $text[$i]
                if ($c -eq [char]'\' -and ($i + 1) -lt $text.Length) {
                    $n = $text[$i + 1]
                    if ($n -eq [char]'"' -or $n -eq [char]'\' -or $n -eq [char]'/') { [void]$sb.Append($n); $i += 2; continue }
                    if ($n -eq [char]'t') { [void]$sb.Append("`t"); $i += 2; continue }
                    if ($n -eq [char]'n') { [void]$sb.Append("`n"); $i += 2; continue }
                    if ($n -eq [char]'r') { [void]$sb.Append("`r"); $i += 2; continue }
                    [void]$sb.Append($c); $i++; continue
                }
                if ($c -eq [char]'"') { $i++; break }
                [void]$sb.Append($c); $i++
            }
            $result += $sb.ToString()
            continue
        }
        $i++
    }
    return $result
}

Get-ChildItem -LiteralPath $appsDir -Directory | Sort-Object Name | ForEach-Object {
    $app = $_.Name
    if ($app -eq 'scoop') { return }
    $manifestPath = Join-Path $appsDir ("$app\current\manifest.json")
    if (-not (Test-Path -LiteralPath $manifestPath)) { return }

    $raw = Get-Content -LiteralPath $manifestPath -Raw
    $start = $raw.IndexOf('"shortcuts"')
    if ($start -lt 0) { return }
    $open = $raw.IndexOf('[', $start)
    if ($open -lt 0) { return }

    $depth = 0
    $entryStart = -1
    $entries = @()
    for ($i = $open; $i -lt $raw.Length; $i++) {
        $c = $raw[$i]
        if ($c -eq [char]'[') {
            $depth++
            if ($depth -eq 2) { $entryStart = $i }
            continue
        }
        if ($c -eq [char]']') {
            if ($depth -eq 2 -and $entryStart -ge 0) {
                $entries += $raw.Substring($entryStart, $i - $entryStart + 1)
                $entryStart = -1
            }
            $depth--
            if ($depth -eq 0) { break }
        }
    }

    foreach ($entry in $entries) {
        $parts = Get-QualifiedStrings $entry
        if ($parts.Count -lt 2) { continue }
        $targetRel = $parts[0]
        $name = $parts[1]
        $target = Join-Path $appsDir ("$app\current\$targetRel")
        if (-not (Test-Path -LiteralPath $target)) {
            "  skip {0} ({1}): target missing" -f $name, $app
            $script:skipped++
            continue
        }
        $lnkPath = Join-Path $folder ("$name.lnk")
        $parent = Split-Path -Parent $lnkPath
        if (-not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Path $parent -Force | Out-Null }

        $link = $shell.CreateShortcut($lnkPath)
        $link.TargetPath = $target
        $link.WorkingDirectory = Split-Path -Parent $target
        if ($parts.Count -ge 3 -and $parts[2]) { $link.Arguments = $parts[2] }
        if ($parts.Count -ge 4 -and $parts[3]) {
            $icon = Join-Path $appsDir ("$app\current\$($parts[3])")
            if (Test-Path -LiteralPath $icon) { $link.IconLocation = $icon }
        }
        $link.Save()
        $script:created++
    }
}

"created=$created skipped=$skipped"
"total .lnk now: " + (@(Get-ChildItem -LiteralPath $folder -Recurse -Filter *.lnk -Force).Count)
