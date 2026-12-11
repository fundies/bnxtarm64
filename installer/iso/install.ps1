# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 Greg Williamson
#
# Interactive / unattended installer included at the root of the bnxtarm64 driver ISO.

param(
    [switch]$TrustTestCert
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Error "Please run this script from an elevated (Administrator) PowerShell prompt."
    exit 1
}

$certPath = Join-Path $root 'certs\test-signing.cer'
if ($TrustTestCert -and (Test-Path $certPath)) {
    Write-Host "Importing test-signing public certificate into LocalMachine\Root and TrustedPublisher..."
    Import-Certificate -FilePath $certPath -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
    Import-Certificate -FilePath $certPath -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null
}

$inf = Join-Path $root 'driver\bnxtarm64.inf'
if (-not (Test-Path $inf)) {
    throw "Driver INF not found: $inf"
}

Write-Host "Installing bnxtarm64 from $inf..."
$proc = Start-Process -FilePath 'pnputil.exe' -ArgumentList @('/add-driver', "`"$inf`"", '/install') -Wait -PassThru -NoNewWindow
Write-Host "  pnputil exit code: $($proc.ExitCode)"
if ($proc.ExitCode -notin @(0, 259, 3010)) {
    throw "pnputil failed for bnxtarm64 with exit code $($proc.ExitCode)"
}

Write-Host "`nActive Ethernet adapters:"
Get-NetAdapter | Sort-Object Name | Format-Table Name, Status, LinkSpeed, DriverVersion, InterfaceDescription -AutoSize
