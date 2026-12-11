# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 Greg Williamson
#
# Elevated driver install/uninstall helper invoked by the WiX MSI custom actions.
# Treats pnputil exit codes 0 (success), 259 (staged, no matching device present),
# and 3010 (success, reboot required) as successful so offline/pre-staging works cleanly.

param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Install', 'Uninstall')]
    [string]$Action,

    [Parameter(Mandatory = $true)]
    [string]$DriverName,

    [string]$InfPath = ''
)

$ErrorActionPreference = 'Stop'
$pnputil = Join-Path $env:SystemRoot 'System32\pnputil.exe'

if ($Action -eq 'Install') {
    if (-not (Test-Path $InfPath)) {
        throw "INF file not found: $InfPath"
    }
    $proc = Start-Process -FilePath $pnputil -ArgumentList @('/add-driver', "`"$InfPath`"", '/install') -Wait -PassThru -NoNewWindow
    if ($proc.ExitCode -in @(0, 259, 3010)) {
        exit 0
    }
    exit $proc.ExitCode
}

if ($Action -eq 'Uninstall') {
    $targetInf = "$DriverName.inf"
    $enumOut = & $pnputil /enum-drivers 2>&1
    $currentOem = $null
    $toDelete = @()
    foreach ($line in $enumOut) {
        if ($line -match 'Published Name:\s+(oem\d+\.inf)') {
            $currentOem = $Matches[1]
        } elseif ($currentOem -and $line -match "Original Name:\s+$([regex]::Escape($targetInf))\s*$") {
            $toDelete += $currentOem
            $currentOem = $null
        }
    }
    foreach ($oem in $toDelete) {
        & $pnputil /delete-driver $oem /uninstall /force | Out-Null
    }
    exit 0
}
