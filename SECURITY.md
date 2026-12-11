# Security Policy

## Driver Signing & Test Mode

Windows 11 ARM64 requires kernel-mode drivers to be signed with a Microsoft
WHQL / attestation signature unless Test Mode (`bcdedit /set testsigning on`)
is enabled with Secure Boot disabled.

- **Official / Tagged Releases without EV/WHQL Secrets:** CI builds are signed
  with a clearly labeled ephemeral CI test-signing certificate (with the public
  `.cer` included in the release ZIP/ISO for offline test-mode lab use).
- **Production Deployment:** Maintainers or enterprises deploying in production
  with Secure Boot enabled should supply their own EV code-signing certificate
  via GitHub Actions secrets (`SIGN_PFX_B64` / `SIGN_PFX_PASS`) and submit
  the built HLK/Universal driver package through the Microsoft Partner Center
  Hardware Dashboard for Microsoft attestation / WHQL signing.

## Reporting Security Vulnerabilities

Please open a private GitHub Security Advisory on this repository rather than
filing a public issue for kernel memory safety, DMA, or privilege-escalation
bugs.
