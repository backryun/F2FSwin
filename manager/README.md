# F2FSwin manager

`F2FSwin.exe` installs the driver, turns it on and off, and removes it. It
is a single file with the driver inside and needs administrator rights. It
has been tested on Windows 11 26H2 x64 in a virtual machine.

## Test signing

Releases carry a test signature, not one from Microsoft. Windows loads such
a driver only with Secure Boot off and test signing on. In that state it
also loads other drivers with test signatures, and some games refuse to
start. Do not use this preview on a PC you depend on.

The signing certificate is the same for every release. Its SHA-1 thumbprint is

    02BA1ADFE8B4D08D183598CDAB833516E7A9B8B2

Compare it before you run the program:

```powershell
(Get-AuthenticodeSignature .\F2FSwin.exe).SignerCertificate.Thumbprint
```

Setup does not add this certificate to any certificate store.

## Setup

Windows does not let a program turn Secure Boot off, and it refuses to set
test signing while Secure Boot is on. Setup therefore takes these steps:

1. It suspends BitLocker for the coming restarts and opens the UEFI
   settings of the PC. Have your recovery key at hand anyway.
2. You turn Secure Boot off there and save.
3. When Windows starts, a scheduled task turns test signing on and restarts
   once more, usually before you can sign in.
4. The task installs the driver, starts it, resumes BitLocker and deletes
   itself. The window opens after you sign in.

With Secure Boot already off, one restart is enough. If you return with
Secure Boot still on, nothing happens until you turn it off or cancel.

## On and off

A file system driver cannot be unloaded while Windows runs. **Turn off**
tells it to stop mounting, dismounts every F2FS volume and keeps the driver
from starting with Windows. If a program still has a file open, the driver
stays on and the window names the volume. **Turn on** mounts the volumes
again at once.

Disks partitioned on Linux [get a drive letter](../native/README.md#linux-partitions)
while the driver is on and lose it when you turn the driver off. An F2FS
partition with a Windows type keeps its letter. If you open it while the
driver is off, Windows may offer to format it. **Choose Cancel**, since
formatting erases the disk.

## Remove

**Remove** deletes the driver and the program, turns test signing off if
setup turned it on, and opens the UEFI settings if Secure Boot was on
before. Turn it on there. This takes one restart.

## Scripts

`F2FSwin.exe /quiet install|remove|on|off|status` does the same without a
window. It returns 0, 170 if a volume is in use, or 3010 if a restart is
needed. With `/restart` it restarts by itself. Setup writes to `setup.log`
in the program folder.

## Build

```powershell
pwsh -NoProfile -File .\manager\Build.ps1 -Thumbprint <certificate in Cert:\CurrentUser\My>
pwsh -NoProfile -File .\manager\Test-Plan.ps1
```

The result is `artifacts/manager/F2FSwin.exe`. The default thumbprint
belongs to the release certificate, so use one of your own. The second
command checks the order of the setup steps without changing any setting.
