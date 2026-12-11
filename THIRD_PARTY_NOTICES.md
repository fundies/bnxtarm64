# Third-Party Notices & Open-Source Attribution

This repository contains an independent Windows 11 ARM64 KMDF + NetAdapterCx 2.2
network driver for Broadcom NetXtreme-E (BCM57414 / BCM57412 / BCM57416) adapters
written by Greg Williamson, incorporating unmodified hardware firmware interface
definitions from the BSD-2-Clause FreeBSD `bnxt` driver.

---

## Broadcom NetXtreme-E HWRM Definitions (`src/shared/hsi_struct_def.h`)

- **Source:** FreeBSD `sys/dev/bnxt/hsi_struct_def.h`
- **Copyright:** Copyright (c) 2026 Broadcom, All Rights Reserved.
- **License:** BSD 2-Clause License (preserved verbatim in `src/shared/hsi_struct_def.h`)
- **Modifications:** None — included unmodified.

```text
Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
  * Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
  * Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in
    the documentation and/or other materials provided with the
    distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

---

## Trademarks

"Broadcom" and "NetXtreme" are trademarks of Broadcom Inc. "Windows" and
"NetAdapterCx" are trademarks of Microsoft Corporation. This is an independent
community project and is not affiliated with, endorsed by, or sponsored by
Broadcom or Microsoft.
