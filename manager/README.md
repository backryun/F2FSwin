# F2FSwin manager

`F2FSwin.exe` installs the driver, turns it on and off, chooses which volumes
Windows may write to, and removes everything again. It is a single file with
the driver inside and needs administrator rights.

## Before you start

* You need Windows 11 24H2 or later on a PC with a 64-bit Intel or AMD
  processor. So far, only Windows 11 26H2 in a virtual machine has been
  tested. Setup stops on other systems before it changes anything.
* You have to change a setting in the UEFI menu of the PC. On a PC that your
  company manages, this may not be allowed.
* If BitLocker is on, find your [recovery key](https://aka.ms/myrecoverykey)
  first and keep it on another device.
* This is a preview of a kernel driver. A bug in it can crash Windows, so
  try it on a PC where that does no harm.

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

Windows does not know this publisher. When you open the downloaded file, it
says "Windows protected your PC". If the thumbprint matches, choose
**More info** and **Run anyway**. Smart App Control blocks the program and
[has no exception for single apps](https://support.microsoft.com/en-us/windows/smart-app-control-frequently-asked-questions-285ea03d-fa88-4d56-882e-6698afdb7003).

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
Secure Boot still on, nothing happens until you turn it off or cancel. Go
back with **Open settings...**, because that also suspends BitLocker again.

To update, open the new `F2FSwin.exe` and choose **Update...**. The older
driver keeps working until Windows restarts. **Shut down** is not enough if
fast startup is on, because Windows then keeps the driver in memory. If you
come from 0.8.0 or older, do not start Linux before that restart. Those
drivers overwrite what Linux changed in between. If the new version has the
same driver, no restart is needed.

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

## Writing

F2FS volumes are read-only until you allow writing. **Writing...** lists the
connected volumes. Choose one, allow writing and confirm. The volume is
mounted again at once, so close its files first. If a program still uses it,
nothing changes and the window says so.

F2FSwin remembers the choice by the UUID of the volume, also after a
restart or on another port. Volumes that are not connected stay in the list,
so you can take the choice back. You can rename a writable volume in
Explorer like any other drive.

Writing is new. **Make a backup before you allow it.** After a power failure,
or if you unplug the disk without ejecting it, the changes of the last
seconds are lost. Programs that change files [through
memory](../native/README.md#writable-mappings), such as some databases, can
lose more than that. Everyone who uses the PC can change every file on the
volume, because Linux permissions do not apply. The driver notes list what
[does not work yet](../native/README.md#writing).

You can use the volume on Linux while Windows is shut down or hibernates. The
driver [notices that](../native/README.md#sleep-and-fast-startup) and reads the
volume again. Save and close its files before you leave Windows, though, because
programs cannot go on with files that Linux may have changed. Versions before
0.9.0 did not notice it and could damage the volume.

If Linux did not unmount a volume, for example because of a power failure,
the list says so and offers **Recover...**. The driver then saves everything
that Linux had not finished, and the volume becomes writable. **Do not do this
while Linux hibernates.** Its volumes look the same, and Linux damages them if
they have changed when it wakes up. Start it and shut it down first.

Write-protected disks and [layouts that the driver cannot
change](../native/README.md#write-engine) stay read-only.

## Remove

**Remove** deletes the driver and the program, turns test signing off if
setup turned it on, and opens the UEFI settings if Secure Boot was on
before. Turn it on there. This takes one restart.

## If Windows does not start

Either of these keeps the driver from loading. Then open F2FSwin from the
Start menu and choose **Remove**.

* Start Windows in safe mode. After two failed starts Windows offers this
  under Troubleshoot, Advanced options, Startup Settings.
* Turn Secure Boot back on in the UEFI menu. Windows then drops the test
  signing setting and refuses the driver.

If the driver crashed, please [open an issue](https://github.com/backryun/F2FSwin/issues)
with the stop code and the F2FSwin version. A dump from `C:\Windows\Minidump`
helps, but it can contain parts of what was in memory. Do not attach it if
that worries you.

## Scripts

`F2FSwin.exe /quiet install|remove|on|off|status` does the same without a
window. `/quiet write E:` allows writing to a volume and `/quiet read-only E:`
takes it back. Both also accept the UUID, which `status` shows. There is no
warning here. A volume that Linux did not unmount needs
`/quiet write E: /recover`.

The program returns 0, 170 if a volume is in use, or 3010 if a restart is
needed. With `/restart` it restarts by itself. It writes to `setup.log` in
the program folder.

PowerShell does not wait for the program by itself. Run commands that depend
on each other like this:

```powershell
(Start-Process .\F2FSwin.exe '/quiet off' -Wait -PassThru).ExitCode
```

## Build

```powershell
pwsh -NoProfile -File .\manager\Build.ps1 -Thumbprint <certificate in Cert:\CurrentUser\My>
pwsh -NoProfile -File .\manager\Test-Plan.ps1
pwsh -NoProfile -File .\manager\Test-Volumes.ps1
```

The result is `artifacts/manager/F2FSwin.exe`. The default thumbprint
belongs to the release certificate, so use one of your own. The second
command checks the order of the setup steps without changing any setting,
and the third reads UUIDs and labels from the test images.
