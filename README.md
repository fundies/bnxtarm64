# `bnxtarm64` — Broadcom NetXtreme-E 25GbE Driver for Windows 11 ARM64

Open-source **KMDF + NetAdapterCx 2.2** Universal Windows Driver bringing native **25GbE** networking on Broadcom NetXtreme-E adapters to bare-metal **Windows 11 ARM64** systems (including AmpereOne / Ampere Altra / ARM64 workstations and servers).

> Looking for Intel Ethernet E810 ARM64 support? See the companion repository [`fundies/icearm64`](https://github.com/fundies/icearm64).

---

## Supported Hardware

| Hardware Family | PCI Hardware IDs | Link Speeds |
|---|---|---|
| Broadcom NetXtreme-E BCM57414 (25GbE SFP28) | `PCI\VEN_14E4&DEV_16D7` | 1 / 10 / 25 GbE |
| Broadcom NetXtreme-E BCM57412 (10GbE SFP+) | `PCI\VEN_14E4&DEV_16D6` | 1 / 10 GbE |
| Broadcom NetXtreme-E BCM57416 (10GBASE-T) | `PCI\VEN_14E4&DEV_16D8` | 1 / 10 GbE |

## Features (`v0.4.1`)

- **Multi-Queue Toeplitz RSS:** Up to **8 RX / 8 TX hardware queues** with per-queue MSI-X vectors and 128-entry hardware indirection table
- **Hardware RSC (BCM57414 P4 TPA):** Hardware TCP segment coalescing (`HWRM_VNIC_TPA_CFG`) using per-queue **RX Aggregation Rings** and a lock-free **Driver-Managed zero-copy RX** buffer pool (`NET_PACKET_RSC`)
- **Hardware Offloads:** TX/RX IPv4, TCP, and UDP checksum offloads + TX **TCP LSOv2 / TSO** (IPv4 and IPv6)
- **Hardware Interrupt Coalescing:** Tuned HWRM completion-ring moderation (`HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS`)
- **Universal Driver Compliance:** `DriverTargetPlatform=Universal`, `DIRID 13` (Run-from-DriverStore), `PnpLockdown=1`, passing `InfVerif /v /u`, `InfVerif /v /w`, and `ApiValidator -StrictCompliance:true`

---

## Measured Bare-Metal 25GbE Performance

Measured point-to-point over 25GbE SFP28 on bare-metal Windows 11 Pro ARM64 (AmpereOne, 8 RSS cores, `MaxNumRssCpus=8`):

| Test (`bnxtarm64`) | v0.2 (1Q Safe Mode) | v0.3.1 (2-core RSS + LSOv2) | v0.4.1 (8-core RSS + HW RSC/TPA) |
|---|---|---|---|
| **1-stream TCP RX** | 0.97 Gbps | 1.82 Gbps | **15.83 Gbps** (16.3x) |
| **4-stream TCP RX** | — | — | **22.97 Gbps** (~92% wire rate) |
| **8-stream TCP RX** | 0.95 Gbps | 3.57 Gbps | **19.48 Gbps** |
| **16-stream TCP TX** | — | 20.13 – 22.23 Gbps | **20.67 Gbps** (~90% wire rate) |
| **256 MB End-to-End Integrity** | PASS | PASS | **PASS** (0 errors, 0 leaked buffers) |
| **Settled ICMP RTT** | < 1 ms | 0 ms (0% loss) | **0 ms** (0% loss) |

> **Tip for Windows 11 Client SKUs (Pro/Home):** Windows 11 Client editions cap RSS to 2 CPUs by default (`MaxNumRssCpus=2`). To unlock all 8 hardware RX queues in `bnxtarm64`, set `MaxNumRssCpus=8` and `RssBaseCpu=0` under `HKLM\SYSTEM\CurrentControlSet\Services\NDIS\Parameters` and reboot.

---

## Installation (`.msi`, `.iso`, or `.zip`)

Download the latest release assets from the **Releases** tab:

- **`bnxtarm64-<ver>-arm64.msi`** — Standalone ARM64 MSI installer (installs via `pnputil /add-driver ... /install` and cleanly removes on uninstall)
- **`bnxtarm64-<ver>-arm64.iso`** — BMC VirtualMedia-compatible (`>= 4 MiB` padded ISO-9660 + Joliet) driver disk containing the driver package, `.msi`, public test cert (for test-signed CI builds), and `install.ps1`
- **`bnxtarm64-<ver>-arm64.zip`** — Raw signed driver package (`bnxtarm64.sys`, `bnxtarm64.inf`, `bnxtarm64.cat`)

### Prerequisites for Test-Signed CI Releases

If using a test-signed community release (not Microsoft WHQL/attestation signed):

1. Disable **Secure Boot** in UEFI firmware.
2. Enable Windows Test Mode from an elevated PowerShell prompt and reboot:
   ```powershell
   bcdedit /set testsigning on
   ```
3. Trust the release public test certificate (included in the `.iso` / `.zip` as `certs\test-signing.cer`):
   ```powershell
   Import-Certificate -FilePath .\certs\test-signing.cer -CertStoreLocation Cert:\LocalMachine\Root
   Import-Certificate -FilePath .\certs\test-signing.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
   ```
4. Run `bnxtarm64-<ver>-arm64.msi` (or `.\install.ps1 -TrustTestCert` from the mounted `.iso`).

---

## Building Locally

### Option 1: NuGet WDK (same as GitHub Actions CI)

Requires Visual Studio 2022 with **Desktop development with C++** and **MSVC v143 ARM64 build tools**:

```powershell
nuget restore .\packages.config -PackagesDirectory .\packages
msbuild .\src\bnxtarm64.vcxproj /p:Configuration=Release /p:Platform=ARM64 /t:Rebuild
```

### Option 2: Enterprise WDK (EWDK 26100)

From an EWDK build prompt (`LaunchBuildEnv.cmd`):

```cmd
msbuild src\bnxtarm64.vcxproj /p:Configuration=Release /p:Platform=ARM64 /t:Rebuild
```

### Packaging `.msi` and `.iso`

```powershell
dotnet tool install --global wix --version 5.0.2
pwsh .\installer\wix\build-msi.ps1 -PkgDir .\src\build\ARM64\Release\bnxtarm64 -OutDir .\out\release -Version 0.4.1.0
python .\installer\iso\build-iso.py --stage .\out\iso_stage --output .\out\release\bnxtarm64-0.4.1.0-arm64.iso --volid BNXTARM64 --min-mb 4
```

---

## License

- Original code, installer scripts, and Broadcom `hsi_struct_def.h`: **BSD-2-Clause** ([LICENSE](LICENSE))
- Third-party copyrights & upstream notices: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
