# F2FSwin driver notes

[Build and test instructions](../README.md#build) · [F2FS disk layout](../docs/linux-7.4/disk.md) · [Hyper-V tests](tests/HyperV.md)

Windows must expose a local partition or volume device. The [`F2FSwin` service](f2fswin.inf)
loads `f2fswin.sys` on demand. The driver reports the file system name `F2FS`.
Windows handles partition tables and disk attachment. For VM tests,
[New-TestDisk.py](tests/New-TestDisk.py) wraps a fixture in a partitioned VHD.

At mount, the driver queries the storage stack for logical and physical
sector sizes and alignment. If the logical sector size is different when the
volume is verified, this is another disk, which needs a new mount.
If the query is unsupported, the driver uses the device object's sector
size (512 bytes if unset) and reports unknown alignment offsets.

On [512e media](tests/HyperV.md), Windows sees 512 logical bytes per sector
and 4096 physical bytes per sector. A 16 KiB F2FS allocation unit therefore
contains 32 logical sectors on 512e and four on 4Kn. The lower read path
uses page-aligned buffers and transfers multiples of 4096 bytes in both cases.

## Volume space

The three Windows volume size queries use the F2FS block size as the
allocation unit. The total starts at segment zero, excluding the
superblock copies and alignment padding. Free space is `user_block_count`
minus `valid_block_count` in the selected [checkpoint](../docs/linux-7.4/disk.md).
The remaining space includes file data, metadata and reserved blocks.
The driver rejects impossible counters before exposing the volume.

On an unclean volume these numbers describe the checkpoint, even when
read-only recovery makes newer files visible. The driver applies no limits from
Linux [quotas](#quotas) or mount-time reservations. Caller and volume free space
are identical. On a [writable volume](#writing) free space is what the
driver can still fill. That is a few MiB less than `df` shows on Linux, and
more on a fragmented volume.

## Linux partitions

Windows creates a volume for a partition with a Linux type, but registers
only the interface for hidden volumes. The mount manager and Explorer then
never hear of it. [The driver](announce.c) watches for hidden volumes and
reads the superblock of each. If it finds F2FS, it lets Windows mount the
volume and registers the interface of an ordinary volume on the same
device. Windows does the rest. It assigns a volume name and a drive
letter, remembers them for the next time and drops them when the disk is
unplugged. Other file systems stay hidden.

The driver withdraws the interface when it stops serving the volume, for
example while it is [paused](#pausing-the-driver). A volume that it refuses
to mount never gets one. Behind a drive letter that no file system serves,
Explorer would offer to format the disk.

The [letters test](tests/Test-GuestLetters.ps1) pauses the driver, dismounts
the volume and takes the disk offline. The letter has to follow each time.

### Drive helper

The [drive helper](F2FSwinDrive.ps1) predates these drive letters. It can
still report the label and the recovery state of a partition with the type
`0fc63daf-8483-4772-8e79-3d69d8477de4`, or map a letter of your choice for
one logon session. It lists candidates without opening their file systems.
Select a partition by its unique GPT ID. A filesystem UUID or a partition
type GUID will not work. Disconnect duplicate copies before selecting a
cloned partition.

The [Win32 helper](F2FSwinDrive.cs) opens the partition root, checks for
read-only F2FS and resolves the [NT device name](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getfinalpathnamebyhandlew).
It checks the partition type, ID, number, offset and length on that device.
Use `-Info` with a partition ID to inspect this volume without assigning
a letter. `Size` is the partition length in bytes. `Dirty` comes from the
[mounted view](#read-only-recovery). The query opens the volume with
`FILE_TRAVERSE` and requests no data reads or writes on the raw volume.

With `-Letter` the helper warns about pending recovery before it
assigns a free letter with [DefineDosDeviceW](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-definedosdevicew)
and checks the root again through the letter. The assignment is local to
the caller's logon session. Explorer may not see an elevated session's drive.

Without a script block, the command opens Explorer. It
keeps the root handle open and periodically checks the mapping and partition.
Press Enter before disconnecting the disk. The helper removes its exact
mapping on exit or when it detects device removal. This does not dismount
the volume or close other applications' handles. Killing the process can
leave a stale letter. Sign out before reconnecting devices in that case.

For a synchronous task, pass a script block instead of opening Explorer.
The letter is released when the block returns or throws. Keep the disk
connected until it finishes.

```powershell
.\native\F2FSwinDrive.ps1 -PartitionId $id -Letter T -Action {
    param($root)
    [IO.Directory]::GetFileSystemEntries($root)
}
```

## From a path to a block

1. [volume.c](volume.c) checks the device length and provides the block read
   callback. [f2core.c](f2core.c) checks the superblock copies and selects
   the newest complete checkpoint. It checks for orphaned inodes and
   committed updates that follow the checkpoint.
2. [path.c](path.c) resolves path components. [open.c](open.c) tracks sharing
   and handle state. The parser checks the NAT journal before looking up a node in the
   active copy of the node address table.
3. For a regular file, the parser follows the inode and its direct and
   indirect nodes. It checks the segment validity bitmap and, on volumes
   with summaries, the data block's owner. Inline files are read from the inode.
   Holes and unwritten reservations read as zeroes.
4. [query.c](query.c) converts UTF-8 names to UTF-16 and keeps a directory
   cursor for each handle. Directory listings retain the spelling on disk.

With `CP_LARGE_NAT_BITMAP` the node address table (NAT) version bitmap
starts at byte 196 of the checkpoint. On the [320 GiB test volume](../tests/fixtures/nat-7.3.8.txt),
the last bit of the first block selects the first NAT copy for `before.bin`.
The first bit of the next block selects the second copy for `after.bin`.
[The regression test](tests/test_nat.py) reads both files and checks that
selecting either stale copy fails.

Within one read or directory query, the parser remembers the validated
node at each depth of the block tree. A node ID and its logical offset must
both match before the parser reuses that node. Each data block still gets
its own allocation check.

For an uncompressed file, the parser groups complete, consecutive blocks
into one read. Both the file offsets and the locations on disk must be
contiguous. The shared path uses up to 128 KiB per read, or 32 blocks of
4 KiB each. [Private readers](#parallel-reads) can transfer up to 1 MiB
(256 blocks of 4 KiB or 64 blocks of 16 KiB), straight into the pages of the
request if it begins on a page. Partial pages, holes and
compression-enabled files keep their existing paths. Without memory for the
shared 128 KiB, the volume is not mounted.

[driver.c](driver.c) dispatches I/O requests. Changes go to
[write.c](write.c) and from there to the [write engine](#write-engine). The
parser itself has no block write callback. It does not apply Linux
UIDs, GIDs, POSIX ACLs or SELinux policies.

## Read-only recovery

[Recovery](f2recovery.inc) builds a temporary view when mounting a
single-device volume with segment summaries. It never frees blocks or
writes a checkpoint. Each mount starts from the disk again, until an
administrator allows the driver to [save the result](#saving-the-recovery).

[FSCTL_IS_VOLUME_DIRTY](https://learn.microsoft.com/en-us/windows-hardware/drivers/ifs/fsctl-is-volume-dirty)
reports `VOLUME_IS_DIRTY` if the selected checkpoint lacks the clean
unmount flag or the mount found pending recovery records or orphans.
Opening a file or reading the recovered view leaves that bit set. A
clear bit does not certify filesystem integrity. Use a query-only volume
handle. On the test guest `fsutil dirty query` failed with write protection
even on the clean read-only volume.

The last checkpoint can predate a remount. Even with the clean unmount
flag set, the driver checks the next warm-node slot for a matching
checkpoint version and CRC. For each inode the last fsync mark commits
the preceding records for that inode. A later uncommitted update does
not replace the committed one. New names appear after the directory's
on-disk entries.

Files unlinked while still open can leave an orphan list spanning
several checkpoint blocks. Each 4 KiB block holds up to 1,020 inode
numbers and each 16 KiB block up to 4,092. The driver checks their order
by block number, rejects repeated IDs and verifies each unlinked inode.
It keeps a sorted index using four bytes per ID and compares the full
index on media verification. The [Linux reset images](../tests/fixtures/orphans-7.3.8.txt)
exercise both block sizes with an fsync after the checkpoint.

Replay supports ordinary single-link files with inline data, sparse holes
and direct, indirect or double-indirect addressing. A logged leaf can
fill a missing branch in memory. A committed name can
replace a deleted single-link regular file in the same directory when
its checkpoint inode confirms the old name and parent. Of several logged
files with one name, only the last one exists.

Linux does not log that a file was cut. Nodes that went away with its end can
still be in the checkpoint and in the log. The inode names all nodes at the
top, so a leaf below another one is obsolete, and so is a leaf past the
smallest size that any logged inode has. When neither tells and the order of
the log does not either, the driver refuses the mount. Linux 7.4 itself applies
all of them, so its own recovery can bring old contents back into a hole. The
[test volumes](../tests/fixtures/reuse-7.4.txt) show this.

A reset can interrupt an fsync and leave a part of its nodes. If the last
inode in the log names a new direct node or attributes that are missing, or if
nodes at the end have no inode that names them, the driver leaves out that one
fsync, which never returned to its program. Anywhere else in the log this
counts as damage. A new indirect node without any leaf is empty. Linux leaves
one behind when a file is cut before the pages past the cut were saved.

On volumes with `inode_checksum`, every logged inode must contain a
valid checksum. [Volumes without inode checksums](../tests/fixtures/noic-7.3.8.txt)
still require a matching checkpoint version and CRC for replay. Both
superblocks must agree on the feature flags, block size and UUID. For
an existing file the stored parent, name, generation and attribute
layout must match the checkpoint. For logged inodes the driver counts
the blocks it can see directly. This is a lower bound when there are
child nodes. A CRC calculated at mount detects subsequent changes to a
log page, but cannot establish that its original contents were intact.

The warm-node chain may enter an empty segment at a segment boundary.
New data blocks must be in a current sequential segment's unused suffix
or in a segment that was empty and inactive at the checkpoint. Each
belongs to one node and slot. Existing blocks must retain their checkpoint
owner and slot. The driver checks the log again on media verification.

The log grows on demand. A mount with no matching records allocates
no log. The driver sorts indices by inode and node ID to find each
file's last fsync and the last committed image of each node. It keeps
the original record order for directory entries and media verification.
The [Linux reset images](../tests/fixtures/fsync-7.3.8.txt) each have
1,052 records spanning three node segments.

Consecutive slots in one logged node that point to consecutive new
blocks share one ownership record, even across segment boundaries.
The driver checks each block against the checkpoint, sorts the ranges
by physical address and rejects overlaps and collisions with node
segments before exposing any file. Reads look up the range and verify
the node, version and exact slot. The [Linux images](../tests/fixtures/claims-7.3.8.txt)
exercise 6,147 new blocks across 14 data segments.

The range index grows to at most 4 MiB per allocation, including the
sort order (262,144 ranges). Growth briefly retains the old allocation.
During media verification the candidate and live volume each have
their own index. Each range stores a one-based, 16-bit log index.
A chain longer than 65,535 records fails the mount, including superseded
and uncommitted records.

For name recovery the driver groups committed records by parent and
TEA hash. It scans each affected checkpoint directory once, recomputes
hashes from the names and checks the original bytes on a match. This
also finds conflicting inode references outside the expected bucket.
The [Linux reset images](../tests/fixtures/dirs-7.3.8.txt) exercise
10,005 files after replay, including two pairs of colliding names.

For an unencrypted `+F` directory, recovery hashes the Unicode 12.1
key and preserves the original UTF-8 spelling. A replacement must match
the checkpoint spelling byte for byte. If different spellings in the log
or across the log and checkpoint fold to the same key in one directory,
the driver declines the mount. Distinct keys with the same TEA hash
remain separate. [Linux reset images](../tests/fixtures/fold-7.3.8.txt)
cover both inline and multi-block directories on the same volume.

For each regular file, recovery follows external xattr writes through
its last fsync. A later inode that clears the external node ID discards
all earlier external values. This covers deletion, shrinking a value
back into the inode and allocating a new node after a deletion. If an
inode still references an older external node, its inline xattr bytes
must agree with the earlier inode. A mismatch can indicate an interrupted
update to a value spanning both pages, so the driver refuses the mount.
The [Linux reset images](../tests/fixtures/ea-7.3.8.txt) include all
these transitions and a file whose contents alone changed.

To bound mount work, all distinct parents examined during replay
share a 256 MiB limit on logical directory data. Holes count toward
the limit and an inline directory counts as one block. The orphan list
must fit in the checkpoint pack. If a required update cannot be
represented, mounting fails.
This includes arbitrary renames and logged updates involving encryption,
compression or fs-verity. Files already in the checkpoint retain their
usual support.

Linux, still in 7.4, selects a checkpoint for compressed files in
`need_do_checkpoint()` in `fs/f2fs/file.c`. In the
[multi-segment reset image](../tests/fixtures/replay-7.3.8.txt), the
updated Zstd file and a rename were visible even with `ro,norecovery`.
[Replay tests](tests/test_replay.py) check the subsequent new names,
replacement and sparse writes using a separately recovered Linux copy.

[Linux reset images](../tests/fixtures/recovery-7.3.8.txt) cover an open
file unlinked before the crash and a remount that left the clean flag
set. The [parser tests](tests/test_recovery.py) compare the file list,
sizes and hashes with Linux recovery on a separate copy.

### Saving the recovery

With [permission](#writing), the driver turns this view into a new checkpoint
while it mounts the volume. [f2redo.inc](f2redo.inc) takes the pages of the log
over as changed nodes and leaves the data where it is. It marks those blocks as
used, writes their summaries, frees what they replace, adds the new names and
deletes the orphans. Then one commit makes everything durable at once. Until
its last block is written, nothing overwrites the log or its data, so after a
power failure the next mount finds the same as before.

Linux stores the number of blocks in each inode. If the result has another
number, the log hides that something was cut, and the volume stays read-only. Only
the last fsync may lack some, because the reset can have interrupted it. The
volume also stays read-only with more than 64 MiB of logged nodes and without
enough free segments.

The [tests](tests/test_write.py) interrupt this at many points and check that
the volume shows the same files each time. They include every reset image from
Linux in this repository.

## Segment summaries

On an [ordinary 16 KiB volume](../tests/fixtures/plain-ssa.txt), closed
segment `s` uses block `ssa + s`. Each record reserves space for 2,048
entries even though a segment contains 512 blocks. The journal begins
at byte 14,336 and spans 2,043 bytes, enough for 157 NAT or 26 SIT entries.

On [16 KiB volumes made with `-O packed_ssa`](../tests/fixtures/packed-ssa.txt),
each block of the segment summary area holds four independent 4 KiB
records. For closed segment `s` the parser reads block `ssa + s / 4` and
checks the footer and owner entry in record `s % 4`. A 4 KiB volume with
the same flag holds one record per block.

Current segments use the checkpoint. Each normal summary starts at a
block boundary. Compact summaries can use the full 16 KiB block after
the journals. Their entries start at byte 4,086 for ordinary 16 KiB
summaries and byte 1,014 for packed summaries. Windows reports a 16 KiB
allocation unit in both cases.
The parser uses twelve caller-owned cache pages outside the device
extension and invalidates them before media verification. A separate
page for the directory inode keeps each child lookup from evicting its
parent during enumeration.

The [16 KiB Linux fixture](../tests/fixtures/wide-7.3.8.txt) includes both
compressed files and separate files protected by fs-verity.
A [second image](../tests/fixtures/combined-7.3.8.txt) enables
fs-verity on those same five compressed files.
[Parser tests](tests/test_packed.py) cover both record sizes, all four
packed slots, journal limits, compact checkpoints, backup superblock
recovery and failed reads.

## Writing

A volume is read-only until an administrator allows writing for its UUID.
The [manager](../manager/README.md#writing) does that and mounts the volume
again, since the driver only looks at the list when it mounts one. It is a
registry key with one value for each volume:

```powershell
reg add HKLM\SYSTEM\CurrentControlSet\Services\F2FSwin\Writable /v 01234567-89ab-cdef-0123-456789abcdef /t REG_DWORD /d 1
```

It stays read-only if the disk is write-protected, or if the
[write engine](#write-engine) does not support its layout. A volume that Linux
did not unmount needs the value 2, which also allows to [save the
recovery](#saving-the-recovery). It counts for one mount, and the driver turns
it into 1. **Never use 2 while Linux hibernates**, because its volumes look the
same and it still remembers their old state.

Programs can create, write, resize, rename and delete files and folders and
set their times. The read-only attribute stands for the write permissions
of Linux, and other attributes are dropped. New files belong to the owner
of their folder and get the mode 0644, folders 0755, unless a default access
control list of the folder says otherwise. Windows permissions do not exist
here: every user of the PC can change every file.

Data goes to free blocks and only counts from the next checkpoint. After a
crash or a power failure, the volume is as it was at the last one, apart from
what programs have [saved in place](#saving-in-place) since then. The
driver writes a checkpoint five seconds after a change, when a program
flushes a file or [keeps changing the same blocks](#blocks-that-change-again),
before the volume is locked, taken offline or safely removed, and at shutdown.
With `FILE_FLAG_WRITE_THROUGH`, a request only ends when its change is on the
disk. [Several requests can share](#shared-checkpoints) what that takes.

Since the blocks only have to be on the disk by then, [the driver](pending.c)
collects adjacent ones in runs of up to 1 MiB. Two of them grow at the same time,
because names and contents go to different logs. A full one goes to the disk while
the next one grows, and a program only waits when all 4 MiB of memory for them
are in use. Reads take blocks from there as long as the disk does not have them. If
a block changes again while its run is on the way, the driver waits for that first.
Otherwise the disk could end up with the older contents.

A write that fails may therefore belong to a request that succeeded before. The
driver then goes back to the last checkpoint and accepts no more changes until the
next mount, and flushing a file fails. It also fails if the disk went away before
all changes were on it.

Programs can also [change files through memory](#writable-mappings), as some
databases do. Explorer and `label` can rename the volume, with up to 32
characters. The driver writes the second superblock first and flushes it, so
one of the two is always complete.

These limits remain:

* Alternate streams and junctions cannot be created.
  [New symbolic links](#hard-links-and-symbolic-links) need a relative
  target. A new hard link never replaces an existing file. Encrypted and
  fs-verity files cannot be changed.
* Only [extended attributes](#extended-attributes) that Linux has a place for
  can be stored. A copy of a file with others has the contents alone.
* [Compressed files](#compressed-files) grow when something changes in them,
  because the driver stores what it changes without compression.
* After heavy use, a large file can end up in pieces until the volume has
  been quiet for a while and the driver could [clean it](#cleaning).
* Windows shows less free space than Linux. The driver keeps up to 30 MiB for
  its own logs, or 120 MiB with 16 KiB blocks, and does not count the gaps
  between nodes.

All changes happen under the volume lock. The driver first waits for the
[private readers](#parallel-reads), which work without that lock, and they
copy the state of the volume again before their next read. Each of them also
notes which blocks still wait to be written, and takes those from memory.
Afterwards it drops what it remembered about names, folders and small files. The raw block
cache is updated in place.

[Test-GuestWrite.ps1](tests/Test-GuestWrite.ps1) runs on disks from
[New-WriteDisk.py](tests/New-WriteDisk.py). It repeats 2,500 random requests
on NTFS and compares every result and error. The [test record](tests/HyperV.md)
also covers power failures and disks that are pulled out during writes.

### Saving in place

A checkpoint needs about seven requests to the disk and two flushes, and each
flush can take milliseconds. Databases mostly save new contents for blocks that
their files already have. For that, one flush is enough, if the contents go
where the last checkpoint has the old ones. NTFS does the same, and Linux does it
for small changes that a program saves.

A write with `FILE_FLAG_WRITE_THROUGH` goes there if the file already had its
present size at the last checkpoint and all blocks of the range are still those
from then. Otherwise it takes a checkpoint. After `FlushFileBuffers`, the next
256 KiB that change in the file go there as well, because the program will
probably flush it again. Such a flush only needs no checkpoint if nothing else on
the volume has changed, since it has to save everything that came before.

Some things are different then:

* If the power fails during such a request, some of its blocks can be new and
  others old, as on NTFS. What was saved before is complete.
* The new times of the file follow with the next checkpoint, within five seconds.
  After a crash, a file can have newer contents than its time says.

The blocks wait in another 1 MiB of memory, where readers find them, and go to
the disk all at once before the flush.

The driver does not ask the disk to write straight through its cache, which
would be much faster where it works. The SSD and the virtual disk in our tests say
that they cannot do it. Windows still accepts such requests there, and NTFS sends
them for `FILE_FLAG_WRITE_THROUGH`. They end as quickly as all others, with the
data in a cache that loses it without power.

### Shared checkpoints

If every write with `FILE_FLAG_WRITE_THROUGH` and every `FlushFileBuffers` had a
checkpoint or a flush of its own, more threads would not save any faster. But one
contains all changes before it. So a request makes its change, lets go of the
volume lock, and then

1. the first one may wait a moment for others, takes the lock again and does what
   all of them need, a flush or a checkpoint,
2. the others wait until it is done, and all end with its result.

A request on a handle for asynchronous I/O becomes pending instead, so one
thread can have many of them open. If it is the first one, a
[thread of the volume](#asynchronous-reads) does the rest.

Nobody can change anything meanwhile, so the next requests queue for the lock
and share the next one. Whoever just got an answer needs a few microseconds more.
The first request therefore waits until as many have come as the last time, or
about twice as many if anybody was in the queue then. It gives up when none has
come for 250 µs or a sixteenth of the time that it took the last time, and after
5 ms at most, and the next one expects fewer. A program that saves one change
after the other, with nobody else, never waits.

Other changes on such handles, for example of the size or the name, still get
their own checkpoint, and so does the flush of a whole volume.

The [guest test](tests/Test-GuestWrite.cs) reads the number of the newest
checkpoint from the disk itself before each request and after it. Whatever has
ended needs a higher number, or the disk has the new contents in the blocks of
the file. Many requests may only need a few checkpoints.

### Writable mappings

What a program changes through a mapping stays in memory at first. It gets
to the driver when the program flushes the view or the file, when the file is
closed and its last view is gone, and before the volume is locked, taken
offline, removed or shut down. While a view stays open, Windows also writes
pages by itself, but slowly: after seven minutes, a third of a 3 MB file was
still missing in a test. A crash or a power failure loses what is not
written yet.

Nobody can refuse such a change later. When a program creates a writable
mapping, the driver therefore reserves blocks for all holes of the file, and
the free space shrinks by as much. If they do not fit, creating the mapping
fails with `ERROR_DISK_FULL`. Files that the engine does not change, such as
encrypted ones, get `ERROR_NOT_SUPPORTED`.

From then on until the last handle and view are gone, the pages in memory
count, not the volume. All buffered reads and writes of the file go through
them. Writes are passed on to the engine at once, after reserving what they
need, so a full disk is still reported by the request that hits it.
Unbuffered reads write the pages first. The same rules apply once somebody
writes to a file that is mapped for reading. A mapped file can grow, but
cutting it fails with `ERROR_USER_MAPPED_FILE`, as on NTFS. Windows needs
memory for every page of a mapped file, even in a hole. If there is not enough,
growing it fails with `ERROR_NO_SYSTEM_RESOURCES`, and the file keeps its size.
With 6 GB of memory, that happened between 750 GB and 1 TB. A file cannot be
opened without sharing write access while a writable view of it exists.

After a failed write, a view still shows its changes, but flushing it fails
and reading the file returns the last checkpoint.

### Cleaning

New data goes to whole free segments of 2 MiB, or 8 MiB with 16 KiB blocks,
so that a large file stays in one piece. After a lot of use, few of them may
be left, although there is enough free space between other data. When a
volume that somebody wrote to has been quiet for ten seconds, the driver
moves the blocks of the emptiest segment to other places, writes a checkpoint
and then rests for at least four times as long as that took. A request in
between waits for one segment at most.

Reading or changing files, listing folders and opening files end the quiet
time. Opening the volume itself does not: Windows does that with every volume
when it prefetches a program that is about to start, and there may be one
every few seconds.

It goes on until an eighth of the volume is free in whole segments, at most
512 of them. It only touches segments that are at most half full, so it never
moves more than it gains, and a volume that nobody changed since it was
mounted stays as it is. If a request finds the volume full before that, the
[write engine](#write-engine) cleans at once, whatever the segments hold.

### Free blocks on an SSD

An SSD works better if it knows which blocks nobody needs. When a commit has
left whole segments free, the driver tells the disk to discard them. It does
so only after the last flush of that commit. From then on, no checkpoint that
a mount would choose refers to these segments. One request covers up to 32
runs and 4 GiB. The rest follows after a pause, like in [cleaning](#cleaning).

Linux may have freed blocks without telling the disk. So after mounting a
writable volume, the driver also names all segments that are free already,
unless it did so within the last seven days. It begins when nobody has used
the volume for ten seconds, and pauses while somebody does. The registry has
the time of the last complete round, as `<UUID>.trimmed` in the `Writable` key
of the service. Without that value, the next mount starts another round.

The driver asks the disk at mount time whether it supports this, and stops
until the next mount if a request fails. It does not discard single blocks
between others. Linux does, and `fstrim` there covers those as well.

### Sleep and fast startup

A PC with Linux on it can change the volume while Windows is asleep. That is
common, because a shutdown with fast startup, the default in Windows, only ends
the programs and then hibernates. The driver would go on with what it
remembers, and overwrite what Linux wrote.

So [right before Windows sleeps](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/using-a-system-defined-callback-object),
the driver writes a checkpoint and holds back all changes until the PC is awake.
Linux finds a volume that was unmounted cleanly. The first request after that
compares the checkpoint with the one in memory. If they are the same, open files
and waiting writes go on. If not, the driver writes nothing. It lets go of
the volume, and Windows mounts it again. Files that were open return
errors, and programs lose what they had not saved.

Windows announces a real shutdown or restart in the same way, but nothing says
that this sleep is over. The kernel then opens every volume itself, ends all
programs, and only after that sends the request to shut down, which ends the
sleep here. Anything that holds the volume lock meanwhile stops the shutdown.
So a change waits for the end of a sleep without that lock, and the driver's own
commits do not wait at all. When the kernel asks to flush a volume in that time,
the answer is yes at once, because everything was committed with the
announcement. A program that Windows ends gets no more time for writing, and ten
seconds to close its files.

That first request can come from a thread in which Windows reads ahead or writes
pages. APCs are off there, and an IRP of `IoBuildDeviceIoControlRequest` would
end after the function that waits for it. The driver only uses IRPs of its own
with a completion routine for this.

### Low memory

A request that gets no memory fails with `ERROR_NO_SYSTEM_RESOURCES` or
`ERROR_NOT_ENOUGH_MEMORY` and has changed nothing. For that, the driver asks for
all it needs before the change begins, such as room for a longer name in every
handle of a renamed file. A handle with the old name would later delete whatever
has that name by then.

Once a change has begun, a failure would cost everything since the last
checkpoint. Requests to the disk therefore reuse one IRP and one MDL that exist
since the mount, and the driver waits up to ten seconds for the memory of the
[write engine](#write-engine). After that it goes back to the last checkpoint
like after a failed write. A mount is repeated for as long, because Windows
would take the volume for one without a file system and offer to format it. The
comparison after a sleep gets one second.

### Quotas

A volume from `mkfs.f2fs -O quota` counts the files and the space of each
user, group and project in hidden files. Each commit of the driver
[updates them](f2quota.inc), and so does a saved recovery. Nobody is stopped at a
limit, as for root on Linux. What Windows writes counts there, though, so Linux
can refuse the next file of that user.

If an entry is missing or a quota file is damaged, the driver still writes. It
marks the checkpoint like Linux does in this case. Linux then mounts the
volume without quotas until `fsck.f2fs` has counted again, which `fsck.f2fs -a`
does by itself. This also happens if a recovered file belongs to somebody who
had no files before. The driver never changes the quotas of a volume with this
mark.

## Write engine

[f2write.c](f2write.c) changes a volume on behalf of the driver. It is
compiled in place of `f2core.c`, whose private helpers it includes. The core
tests use the same code on image files.

`f2_write` writes to a regular file and lets it grow, and `f2_resize` sets
its size. `f2_replace` changes contents [in place](#saving-in-place), if the last
checkpoint has the same blocks for them, and `f2_needs_commit` tells whether
there are other changes. `f2_create`, `f2_link`, `f2_remove` and `f2_rename`
change the names of files and directories, and `f2_set_status` changes times and
permissions.
`f2_make_symlink` turns an empty file or directory into a symbolic link.
`f2_promise` keeps blocks free for files that can no longer be refused any.
`f2_take_stale` names segments that the disk may discard, after
`f2_mark_stale` all that are free, and `f2_set_label`
renames the volume, which is the only change outside of a checkpoint.
`f2_commit` makes all changes since the last commit durable at once:

1. Data and names go to free blocks as they arrive. A block that is new
   since the last commit can still change in place, or [move on](#blocks-that-change-again).
   Changed nodes stay in memory and are written once, at the commit. Only then
   do inodes get their checksum.
2. The NAT and SIT blocks that change are written to their unused copies,
   with the journals of the old checkpoint merged in.
3. The new checkpoint goes over the older pack, without its last block.
4. After a flush, the last block follows, and then another flush.

Reading the volume shows every change at once. The parser asks the engine
for the current version of a node and for the owner of a data block, and
uses the checkpoint for all other nodes.

Until step 4 completes, the disk still holds the previous checkpoint and
everything it refers to. Only `f2_replace` changes contents there. A block that
becomes free is not taken again before the next commit. Each checkpoint is
marked as a clean unmount, and the nodes carry version zero, so there is never a
log to roll forward.

As long as there are enough free segments, a log fills one after the other.
When only a few more than the reserve in the checkpoint are left, the logs
go to the free blocks between those in use, which Linux calls slack reuse.
Segments with many free blocks come first. A block qualifies if neither the
last checkpoint nor anything since then uses it. For that, the engine keeps
the SIT blocks of the last checkpoint for all segments that have changed.
The segment summary is updated in place. Its entries for the blocks in use
stay the same, so the last checkpoint remains valid.

Before each step the engine checks that the commit will have room for all
changed nodes. Several logs can need another segment at once, and each may
leave most of its last one unused, so this calculation is on the safe side.
If there is not enough room, the request ends with `F2_FULL`. A commit can
help then, because it brings back what was freed before. New blocks never
take the reserve, which cleaning needs. Replacing, shrinking and deleting
may use half of it, because all of them give blocks back.

Free blocks between others do not help every request. Nodes cannot go to
segments with data, for example. `f2_clean` therefore moves the blocks of
the emptiest segments to the free blocks of other segments of that kind.
Data is copied right away, and nodes move with the next commit. After that
the old segments are free. The rules above hold here as well, so a power
cut in between changes nothing. It stops when the free blocks that are left
would not make up another segment. Pinned files stay where they are, and so
does a segment whose reverse mapping is wrong. When a request finds the
volume full, the driver commits first and then cleans up to eight times,
about 4 MiB each. The free space that Windows shows counts on that.
`f2_is_worn` tells the driver when [cleaning](#cleaning) is worth it before
that.

Contents stay in the inode as long as they fit, like in Linux. After that
they get a block and never return. A gap in front of new data takes no
space. When a file grows across a gap, bytes and blocks that are left past
its old end are cleared or freed first. That includes preallocated blocks.
A freed node number is taken again only after the commit, with a higher
version. Files can grow to 16 TiB, or 3.94 TiB with 4 KiB blocks.

Names get the hash, bucket and slots that Linux would use, also in folders
that ignore case. A folder leaves its inode when it no longer fits and then
grows level by level. New inodes take over the group, flags, case folding
and project from the folder like in Linux. The engine checks that there is
enough space before it changes a name, so a refused request changes nothing.
A file goes with its last name, together with all its blocks. There is no
orphan list, so the caller must not remove a file that is still open.

The engine refuses `ro` images and sections of more than one segment. It
does not write to encrypted, verity, pinned, immutable or append-only files.
New files in a compressed folder are not compressed. `f2_set_xattrs` replaces
all attributes of a file at once. They start in the inode, and a node of their
own takes what does not fit.

If a folder has a default access control list, [new files](f2acl.inc) get their
own list and their permissions from it, [as on Linux](../tests/fixtures/acls-7.4.txt).
A later change of the permissions also changes the list.

The [write tests](tests/test_write.py) compare files and names with a
separate model after each commit. They also follow every address and every
name in the volume and compare the result with the NAT, SIT, SSA, link
counts and all other counters. They stop the recorded writes at many
points, drop some of the unflushed blocks, tear the last block within its
sectors and fail each read, write and flush in turn. No write may touch a
block that the last checkpoint uses, except for new contents of the same page of
the same file. Two
[images from Linux 7.4](../tests/fixtures/sizes-7.4.txt) have files with
preallocated blocks and with every kind of address node, and
[two more](../tests/fixtures/quota-7.4.txt) count for many users, groups and
projects. The results were also checked with `fsck.f2fs` 1.17.0. Linux 7.4
mounted them read-write, read all files and changed them again, on fresh
volumes and on fragmented, nearly full ones.

Some tests start with a worn volume, on which thousands of files came and
went. It has free blocks between used ones everywhere, but no free segment
above the reserve. The power cuts and I/O errors are repeated on such volumes.
Others fill a volume to the user's share and then keep changing its files,
or clean it until there is nothing to gain. A worn volume has to take as much
new data as the engine promises.

### Blocks that change again

Programs often write the same blocks several times before the next commit. In
place, each of these writes is a small request of its own, between those that
fill the log in order, and the thread has to wait for the disk. Random writes of
4 KiB to a file of 512 MiB reached the disk in pieces of 21 KiB that way. So the
engine writes such a block to the end of the log, where it becomes part of a
large request, and its old place is free after the next commit. It still
changes the block in place

* within the last 1 MiB of the log, because the block probably still [waits in
  memory](pending.c) and costs nothing there,
* if as many blocks have moved as were added since the last commit, so that a
  program that only changes a few blocks does not use up the volume,
* if the volume has so few free segments that it needs [cleaning](#cleaning),
  and for names and quotas.

When the second rule applies and at least 4 MiB have moved, `f2_is_spent` tells
the driver to commit early. That takes a few requests to the disk, and after it
all blocks can move again.

## Read-only images

The [`ro` format option](https://man.archlinux.org/man/mkfs.f2fs.8.en)
creates an image without a segment summary area (SSA). The active data
and node logs may share segment numbers with unused checkpoint fields.
The checkpoint still holds the NAT and SIT journals, but its summary
entries cannot establish block ownership. On [16 KiB images](../tests/fixtures/readonly16-7.3.8.txt)
the ordinary checkpoint summaries store their journals at byte 14,336.
With `ro,packed_ssa` the offset is 3,584. Both layouts omit the SSA.

At mount and media verification, F2FSwin copies the live data bits from
the segment information table (SIT) into a temporary bitmap. It walks
each live inode's address tree and clears one bit per physical data block.
A duplicate, unallocated or unclaimed block fails the mount. Node addresses,
owners and tree positions must match the node address table (NAT) and
node footers. Live block, node and inode counts must match the checkpoint.
This check cannot detect a swap of two otherwise valid data addresses.

The scan reads all live nodes, so a volume with many files takes longer
to mount. The bitmap uses one bit per main-area block. Its 2.25 MiB limit
covers 72 GiB at 4 KiB per block or 288 GiB at 16 KiB. Larger `ro` layouts and `ro` images with space
reserved for the SSA are unsupported. Ordinary volumes keep their
existing per-read summary checks and do not require this scan.

The [4 KiB](tests/test_readonly.py) and [16 KiB](tests/test_readonly16.py)
parser tests use the same three images as the [Windows guest tests](tests/Test-GuestReadonly.ps1).
The 288 GiB boundary test uses synthetic geometry. The two 16 KiB images
mounted on Linux and Windows are 256 MiB each.

## File name lookup

When a directory spans more than two filesystem blocks, [the parser](f2core.c)
checks the recovered name index first, then uses the F2FS TEA hash to
select one on-disk bucket at each level. A hit requires the hash, length
and original UTF-8 bytes to match. A miss falls back to the directory
cursor. Small and inline directories use the cursor directly. A read
error stops the lookup.

Resolving one path takes about 17 blocks of inodes, directories and
allocation tables. [A cache](blocks.c) below the parser keeps up to
16 MiB of such blocks per volume in paged pool. It holds raw copies, and
the parser checks them like blocks from the disk. A miss reads the
surrounding 64 KiB, and neighbors that nobody asked for are replaced
first. If that read fails, only the requested block is read again. File
data and requests above `PASSIVE_LEVEL` bypass the cache.
Verification and dismount discard it. The [lookup test](tests/Test-GuestOpen.ps1)
checks that a repeated lookup never reaches the disk.

The driver also [remembers names it has found](children.c) together with
the inode behind each, in up to 4 MiB of paged pool per volume. Without
this, every open decodes the inode of each directory on the path and
searches it again. Only names spelled as on the disk are kept, separately
for case-sensitive lookups. Any other spelling takes the normal search
and still opens the name on the disk. When the space is used up, the
oldest names make room.

For ordinary directories, a different Windows spelling can select a
different bucket. During a full scan [the driver](path.c) can index one
large directory per volume using Windows case-insensitive hashes. It
publishes the index only after reaching the end. A matching hash still
requires a name comparison. The index uses at most 8 MiB of name storage
plus its bucket table. If allocation fails the scan continues without it.

A new name needs such a scan, because a file whose name differs only in case
must not exist. The index therefore outlasts changes to the volume. When a
file is created, linked, renamed or deleted, [the driver](write.c) adds or
removes its row right after the engine has changed the directory. Making a
file takes about the same time in a directory with 100 or 20,000 files. The
driver drops the whole index if a row is missing or cannot be added, if the
directory changes during the listing that builds it, if its inode number
returns for another directory, and after a failed write.

[Directory queries](query.c) can build the same index. They include names
skipped by a filter and extend only a contiguous scan starting at offset
zero. A short output buffer can cause a retry. An indexed seek to the end
cannot publish an incomplete directory.

After a full scan the index can also remember one absolute path to that
directory, up to 512 UTF-16 code units including the final backslash.
Opening another child with the same path spelling and case-sensitivity
mode skips the walk from the root. The driver still resolves the child
name and checks its inode. Relative opens and paths through symbolic links
do not populate the prefix. Any change to the volume discards the prefix.

For directories larger than two blocks, enumeration also saves validated
inode metadata in up to 64 paged pool allocations of 512 entries each
(4 MiB per volume on x64). A subsequent lookup must resolve the name
and match the full inode number before it can reuse an entry. The cache
stores successful EA sizes separately. A miss
or allocation failure falls back to the parser. Verification and dismount
discard the metadata, inline data and name caches. See the [Windows measurements](tests/HyperV.md)
for first and repeat scans of 24,580 entries.

For an ordinary file with separate data blocks, each cached inode can
hold its first four direct addresses. A buffered read within that range
(16 KiB on a 4 KiB volume, 64 KiB on a 16 KiB volume) can skip fetching
the inode page again. The driver matches the open inode snapshot, checks
the NAT mapping and live node bit, and validates each data block against
the allocation map and available ownership summaries before reading it.
File data still comes through the normal read path. A request crossing
the boundary uses the normal inode lookup for the entire read. Paging
and noncached requests, compressed or verified files, and volumes with
replay or orphan records also use the normal lookup.

During a listing with attributes, the driver can read up
to 32 adjacent 4 KiB inodes or eight 16 KiB inodes in the existing
128 KiB transfer buffer. Each run stays within a NAT page and a node
segment. The parser checks the live allocation bit and owner of every
mapping, then validates each footer and inode, including its checksum
when present. Only an absent or all-zero inline EA area with no external
attributes can bypass later xattr reads. A zero Windows EA size by
itself does not establish that the attributes are empty.

When a large directory query needs a regular file's inode, the driver can
save its validated inline payload even if Windows asks for one entry at a
time. Unfiltered scans can start read-ahead immediately. For wildcard
filters, a handle must first return eight consecutive matching entries.
A nonmatching or hidden entry resets the count. A short-buffer retry
cannot count the same entry twice. Literal and single-entry queries
read only the requested inode.
It packs whole files into up to 48 paged pool allocations of 64 KiB each
(3 MiB per volume). Reusing the oldest page invalidates its previous
contents. A read must match the open file's inode snapshot and a live
page number. The volume lock protects both checks and the copy.
Paging I/O, noncached reads and reads above `PASSIVE_LEVEL` bypass this
cache. A miss or an allocation failure uses the normal inode read.

ETW keyword 2 on the driver provider traces inline opens, information
queries, EA queries and reads. Each event includes the request flags,
file object flags, IRQL and number of reads submitted to the storage
stack. The [guest trace test](tests/Test-GuestInlineTrace.ps1) groups
these events by open ID and checks the results against Linux SHA-256
hashes. See the [Hyper-V results](tests/HyperV.md) for the difference
between ordinary and paging reads on the same handle.

The directory cursor still controls output order. The driver skips
read-ahead for single-entry, indexed and names-only queries, small
buffers, and volumes with replay or orphan records. A handle pauses
after 16 batches without a useful hit. Each first use of a prefetched
entry restores one batch. A failed transfer retries the requested inode
alone unless the device reports a media change or requires verification.

If an inode is corrupt, the listing still returns the entry's name and
file ID, with zero size and 1970-01-01 timestamps. The type recorded in
the directory entry decides whether it appears as a directory. Opening
the entry fails with `STATUS_FILE_CORRUPT_ERROR`. After an I/O error the
listing keeps its position so the caller can retry. The
[guest test](tests/Test-GuestInodeErrors.ps1) damages one file and one
directory in the sample.

The volume's `CASEFOLD` feature enables per-directory matching. Only a
directory marked `+F` uses [Unicode 12.1 tables](vendor/unicode/README.md).
For ordinary opens and literal directory queries, [f2unicode.c](f2unicode.c)
applies full case folding, canonical decomposition and combining mark
ordering, and removes default ignorable characters. For example, a caller
can use decomposed Hangul to open a name stored as composed syllables.
The driver returns the original spelling, even if its length differs.

F2FS limits the original component to 255 UTF-8 bytes. The comparison
key must also fit a terminating NUL in 255 bytes. Empty or oversized keys
require an exact match, or fail the lookup when strict encoding is set.
Unknown encodings and unknown encoding flags prevent mounting.

An ordinary directory can contain both `Base.txt` and `base.txt`, so
it reports `FILE_CS_FLAG_CASE_SENSITIVE_DIR`. For a normal Windows open
the driver tries the exact spelling first, then accepts a unique match
under Windows case comparison. It rejects an ambiguous request such as
`BASE.txt`. A `+F` directory reports the flag clear. Explicit case-sensitive
Windows requests use exact spelling. Wildcard expressions keep Windows
matching semantics. Encrypted directories remain unsupported.

### Names that Windows cannot use

The driver replaces each byte that Windows cannot accept with the
character U+F000 plus the value of that byte. For example, `:` becomes
U+F03A. WSL uses the same character when it stores a colon on a Windows
drive. Explorer usually shows a blank because most fonts have no glyph
for these characters. The driver replaces

* the characters `\ : < > " | ? *` and U+0001 through U+001F
* a dot or space at the end of a name, which Win32 would strip
* the third letter of a device name, such as the `n` in `con.txt`
* every byte of an invalid UTF-8 sequence, such as a name stored in CP949
* every byte of a character that is already in the range U+F001 to U+F0FF

The last rule keeps `a:b` distinct from a Linux name that already contains
U+F03A. A name never exceeds 255 UTF-16 units. Programs can pass a listed
name back to the driver, which converts it to the original bytes before a
hash lookup or Unicode comparison. A copy on NTFS keeps the substitutes.
The driver treats `:` itself in a requested path as stream syntax.

## Requests from ordinary programs

Listings of every directory but the root begin with `.` and `..`, as on
NTFS. Without them, Node.js reported an empty directory as missing. The
file ID of `..` is zero if the directory was opened by its ID.

Change notifications stay pending until the request is cancelled, the
handle is closed or the volume goes away, since nothing on the volume
changes. A path with a forbidden character such as `*` fails with
`STATUS_OBJECT_NAME_INVALID`. `copy *.txt` in `cmd.exe` relies on this
status. The name of a mapped file or a running program stays available
after its handles are closed.

A volume handle passes a fixed list of read-only storage queries to the
disk, including its extents and the device name that `mountvol` needs.
The [program test](tests/Test-GuestPrograms.ps1) covers all of these.

## Default data stream

Windows can enumerate and reopen the [unnamed data stream](https://learn.microsoft.com/en-us/windows/win32/fileio/file-streams)
of a regular file. `file` and `file::$DATA` refer to the same inode,
with the same share checks and byte-range locks. The stream type is
case-insensitive. The file name follows the directory's lookup rules.
Directories and symbolic links opened as reparse points have no data
stream. Named streams are unsupported. Linux extended attributes remain
available through the Windows EA interface.

## Byte-range locks

Windows applications can coordinate reads with [LockFileEx](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-lockfileex)
and `UnlockFileEx`. All names resolving to the same inode share one
lock table. An exclusive lock blocks overlapping reads on another open,
even in the same process. Shared locks allow other readers. A read-only
memory mapping can still access locked bytes, as specified by Windows.

The first lock request allocates the table. [FsRtlProcessFileLock](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-_fsrtl_advanced_fcb_header-fsrtlprocessfilelock)
handles immediate requests, waiting locks and cancellation. Cleanup
releases the locks for the requesting process and file object. Detaching
the volume releases pending requests. Locks exist only in memory and
never grant write access. See [Test-GuestLocks.ps1](tests/Test-GuestLocks.ps1).

## Timestamps

Directory entries and file handles report creation, access, write and
metadata change times in [100 ns units](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_file_basic_information).
The parser truncates fractions smaller than one tick. If the volume or
inode lacks a creation timestamp, it uses the full metadata change time.
The root's creation time also supplies the volume creation time.

A nanosecond field of one billion or more is ignored. Dates outside
1601 through 9999 retain the previous fallback of 1970-01-01 UTC. The
[guest test](tests/Test-GuestTimes.ps1) compares three files on the
Linux 7.3.8 image and checks the write time of an NTFS copy.

## Hard links and symbolic links

Hard links to the same inode share a file ID and share-access checks.
Each handle has its own file position. On the [links fixture](../tests/fixtures/links-7.3.8.txt),
`fsutil hardlink list T:\alias.bin` returns `\data.bin`, `\alias.bin` and
`\sub\hard.bin`. The driver returns parent directory IDs and base names in
[`FileHardLinkInformation`](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/46021e52-29b1-475c-b6d3-fe5497d23277)
and `FileHardLinkFullIdInformation`. Windows can open a parent by ID to
construct the volume-relative paths.

For a file with a single name, the driver can return the validated
parent directory ID and final component recorded when the handle was
opened. This includes the actual spelling of a case-insensitive match.
It avoids building a volume index for that query. If the final component
was a followed symlink or no parent was recorded, the driver falls back
to the ordinary enumeration.

File IDs are inode numbers zero-extended to 64 or 128 bits. After a complete
listing through a path without symlinks, the driver can reopen a single-link
regular file by ID using that directory's index. It requires one matching
name and rechecks the inode. The parent path can contain up to 512 UTF-16
code units. The reverse lookup adds 4,096 pointers to the index and one
pointer per name within the same 2 MiB storage budget.

Otherwise [the driver](hardlink.c) walks directories from the mounted root
without following symbolic links. Opening a regular file with multiple
links by ID selects the first reachable name.
The first query records names and parent directories in an inode index.
Later queries reuse those entries and resume the walk if more names are
needed. The driver checks the inode again before opening it.
The index holds up to 32 MiB of names in paged pool, or roughly 500,000
names of 20 characters. Once it is full, requests for later names walk
the rest of the tree on their own, every time they are made. There is no
limit on the number of entries. The walk skips anything below 128
directory levels including the root. It enters each directory only once,
so directory loops on a damaged volume cannot keep it running. Both
indexes are released on media verification and dismount.

A walk gives way to waiting requests about once per millisecond. It has
its own parser cache, so the two sides do not evict each other's pages.
Afterwards the driver checks the handle, volume and lock again. An open by
ID that was still walking fails if the volume has been locked meanwhile.
Cancelling the request or ending the process stops the walk at the next
entry. The names found so far stay in the index for the next request.
If the walk cannot account for all links, the query fails. A short output
buffer reports the required size and contains only complete records.

The driver reads symbolic links stored inline or in one data block. It
resolves each target from the containing directory or, for an absolute
target, the mounted F2FS root. Each component uses exact UTF-8 spelling
in ordinary directories and Unicode lookup in `+F` directories.
The driver rejects paths that climb above the root, targets that start
with `//`, and chains that require more than 40 links per open. A target
such as `C:\Windows` is a single Linux name. It can only match an entry
with that name on the same volume.

Directory listings mark symbolic links as reparse points. Open the link
itself with `FILE_OPEN_REPARSE_POINT`. For a resolved link,
`FSCTL_GET_REPARSE_POINT` reports the final destination as a relative
Windows path. It does not reproduce the original Linux text. Broken and
cyclic links remain visible without a usable destination. If a path
traversed a directory link and the result would start with `..`, the
driver declines this query because the two parent paths may differ.
Opening the target normally still works.

On [writable volumes](#writing), `mklink` and other programs can create
links. A target such as `..\other\file` is stored with slashes, so Linux
follows the link as well. A target that starts with a backslash is relative
to the root of the volume, which Linux only sees the same way when the
volume is its root directory. Targets with a drive letter or a network path
fail with `ERROR_NOT_SUPPORTED`. Links cannot lead away from the volume, so
creating one needs no special rights. Linux does not store whether a link
is meant for a folder. Without its target, Windows therefore shows it as a
file, but it can be removed as either.

The [parser tests](tests/test_links.py) and [Windows guest tests](tests/Test-GuestLinks.ps1)
use the same [Linux 7.3.8 image](../tests/fixtures/links-7.3.8.txt).

## Linux inode metadata

[Get-F2FSwinStat.ps1](Get-F2FSwinStat.ps1) reads [FileStatLxInformation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/ns-ntifs-_file_stat_lx_information)
from a handle with `FILE_READ_ATTRIBUTES` and `FILE_READ_EA` access. This
works in a normal PowerShell window. The result includes the inode
number, link count, unsigned UID and GID, and a six-digit octal mode.
For instance, `100644` identifies a regular file with permissions `0644`.
The driver reads these fields directly from the selected inode. Windows
access checks are unchanged. It does not synthesize `$LX` attributes or
map Linux identities to Windows accounts.

```powershell
.\Get-F2FSwinStat.ps1 -LiteralPath 'T:\data.bin', 'T:\sub'
.\Get-F2FSwinStat.ps1 -LiteralPath 'T:\rel' -NoFollow
```

Ordinary directories set `LX_FILE_CASE_SENSITIVE_DIR`. Casefold
directories and symbolic links do not. A raw volume handle reports
no Linux metadata.

## Extended attributes

Open a file or directory with `FILE_READ_EA` to query its Linux `user.*`
attributes. [ea.c](ea.c) handles named lookups and enumeration through
[IRP_MJ_QUERY_EA](https://learn.microsoft.com/en-us/windows-hardware/drivers/ifs/irp-mj-query-ea).
Each handle has an independent cursor. A short enumeration returns only
whole entries. Named requests preserve input order and return a zero-length
value for a missing name. Enumerate to distinguish an empty value from
a missing attribute.

On writable volumes, a handle with `FILE_WRITE_EA` can also change them. As on
NTFS, a request without a value deletes the attribute, and either all changes
of a request happen or none. A new name has to be spelled like in a query.
Names without `USER.` get `STATUS_INVALID_EA_NAME`. All attributes of a file
together have up to about 4 KiB, or 16 KiB with 16 KiB blocks. Attributes in
other namespaces stay as they are.

A program can also name attributes when it creates a file or a directory. The
new file has all of them, or it does not appear. Explorer, `copy` and
`robocopy` keep the attributes of a file this way. For those of a folder, use
`xcopy`, because `robocopy /dcopy:E` only sets them on NTFS. If one has another
name than `USER.*`, or if they are too long, the request fails with
`STATUS_EAS_NOT_SUPPORTED`, and these programs copy the contents alone. When a
request overwrites a file and names attributes, they replace all `user.*`
attributes of the old one. Without any, the old ones stay, as on Linux. NTFS
deletes them.

Windows EA names are case-insensitive. F2FSwin starts each name with
`USER.`, converts lowercase ASCII letters to uppercase and keeps digits,
periods, underscores and hyphens. It writes every other byte as `~HH`
using two hexadecimal digits. Thus `user.case` becomes `USER.CASE`,
`user.Case` becomes `USER.~43ASE` and a literal tilde becomes `~7E`.
Names that exceed the [254-byte limit](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/0eb94f48-6aac-41df-a878-79f4dcfd8989)
after encoding are omitted. Values are binary and can include NUL bytes.

[f2_xattrs](f2core.c) joins the inline region and external node before
validating the header and entries. A single name or value can cross the
boundary. Only namespace 1 is visible through Windows EAs. ACLs and
private attributes remain internal. A corrupt attribute stream reports
an error on explicit queries. Directory enumeration reports an EA size
of zero for that entry so other files remain visible.

The [parser tests](tests/test_xattr.py) and [Windows guest tests](tests/Test-GuestXattr.ps1)
share a [Linux 7.3.8 volume](../tests/fixtures/xattr-7.3.8.txt).

## fs-verity

F2FSwin reads unsigned, unencrypted regular files with
a version 1 [fs-verity descriptor](https://docs.kernel.org/filesystems/fsverity.html#file-digest).
It supports SHA-256 and SHA-512 and optional salts up to 32 bytes.
Verification blocks can be any power of two from 1 KiB through the
filesystem block size (4 KiB or 16 KiB). Unknown formats, nonzero
reserved or unused hash and salt bytes, and built-in signatures prevent
opening the file.

On the first open of a stream, [f2verity.c](f2verity.c) reads the private
`v` attribute in namespace 11. It checks the file size, tree geometry
and descriptor position. The tree starts at the file size rounded up
to 64 KiB. Metadata past EOF is accessible only to the verifier. All
handles to the same open inode share the original root hash and salt.

For compressed files, [f2core.c](f2core.c) resolves the cluster containing
each data or metadata page. It checks the compressed payload CRC when
present, decodes the cluster and passes the requested page to the verifier.
The Merkle tree covers the logical bytes, including any plain tail.
Recomputing the CRC after changing the payload cannot make a changed
data block match the original root.

For each read, the driver walks from the root down to the requested
block. It verifies full blocks in private memory, including zero-filled
holes and padding at EOF. A hash mismatch returns `STATUS_CRC_ERROR`
and zero bytes transferred. No bytes from a failed block are copied.
Earlier verified blocks in a failed multi-block request may already be
in the caller's buffer. Discard that buffer on error.

The driver uses [Windows CNG](https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcryptcreatehash)
and reuses verified tree blocks only within the current read. For plain
files it stages up to 128 KiB of consecutive data pages in private memory.
Each block still needs its own successful verification before copying.
Holes and physical gaps end a run. Tree pages, compressed files and
low-memory reads use one filesystem page at a time.

The stored root hash detects inconsistent blocks. A party
that replaces the whole image can also replace that hash. F2FSwin does
not authenticate the publisher or transfer fs-verity protection to an
NTFS copy.

The [parser tests](tests/test_verity.py) reconstruct the tree and file
digest independently. The [guest tests](tests/Test-GuestVerity.ps1)
exercise a [Linux 7.3.8 volume](../tests/fixtures/verity-7.3.8.txt) and
a disposable copy with changes to data and tree blocks.
The [combined tests](tests/test_combined.py) use Linux images with
[4 KiB](../tests/fixtures/combined4k-7.3.8.txt) and
[16 KiB](../tests/fixtures/combined-7.3.8.txt) blocks. Linux stored the
Merkle trees uncompressed in both images. A separate in-memory case
exercises compressed tree blocks.

## Parallel reads

Across read requests the parser can reuse a node mapping while its
verified page remains in the same cache slot. It matches the node ID,
owner and position in the file tree against the footer and keeps the NAT
version for data ownership checks. Every data block still goes through
the allocation and ownership checks. Replacing a page invalidates the
mapping before I/O, even if the read fails. Volume verification clears
the mappings. This optimization requires the multi-block callback and
is disabled on volumes with replay or orphan records.

On 4 KiB volumes these readers divide the existing 16 KiB buffers for
data summaries, the three node tree levels and the segment information
table (SIT) into four slots each. Node IDs select slots by their low
two bits. The reader searches all four summary slots and replaces them
in rotation so interleaved segments can share the cache even when their
addresses have the same low bits. The SIT reserves two slots each for
node and data segments. Both can reuse a matching page in either pair.
The parser checks the full block address or node identity on every hit.
A 16 KiB volume still uses each buffer as a single page.

When consecutive physical data blocks cross a segment boundary, the
reader can fetch four aligned pages of the segment summary area (SSA)
in one transfer. The group must fit within the main segment count and
the transfer limit. Checkpoint summaries are read individually. All four
slots are invalidated before the transfer. On a retryable device error
the reader retries only the requested page. It checks each summary
entry against the node ID, offset and NAT version when the block is used.

If an ordinary read encounters a physical gap, the parser can group
adjacent blocks anywhere within the current request. It checks each
mapping in file order, sorts the indices of the validated blocks by
disk address and reads each contiguous run once. For runs that need
reordering it copies pages from the reader's existing transfer buffer
to their file offsets before issuing the next read. The window contains
at most 256 whole 4 KiB blocks or 64 whole 16 KiB blocks. It stops at a
hole, the transfer limit or the end of the request. It never reads across
an unrequested gap. A run stays in filesystem blocks until the storage
callback converts its address and length to 4 KiB transfer units.
Readers that can submit disjoint runs can start with two blocks.
Serial readers require four blocks before considering reordering.
If the request starts or ends partway through a block, the transfer
buffer holds the complete block. Only the requested bytes are copied
to the caller, even when disk order differs from file order.
Compressed files, fs-verity, replay and orphan records use their existing
read paths.

On volumes without replay or orphan records, an ordinary read of any
length in a file at least 128 KiB long can run while
another thread lists a directory or reads another file on the same
volume. Other volumes use a 64 KiB request threshold for these files.
For shorter files the request threshold is 128 KiB. At
`PASSIVE_LEVEL` the driver uses one of 32 private readers for it. Each
has its own inode snapshot, parser cache, I/O status and transfer buffer,
and is allocated on demand. The last 24 have smaller transfer buffers of
64 KiB and need 256 KiB of memory each, which the driver frees at the next read
after a second in which eight readers were enough.

These reads share the volume lock while they copy the state of the volume and
the inode, and do not need it again afterwards. Cached reads do not take it at
all if the handle has read before. A lock that only one request can hold is a
bottleneck even if each holds it for a microsecond: once one of them has to
sleep, every other one queues behind it and has to be woken. With 32 threads
that took five times longer than the disk.

A reader has to be free before a request takes the lock. If none is, it waits
without the lock. A request that already owns the lock for itself waits only
for readers that are busy with at most 128 KiB, which takes less time than
reading the disk with everybody waiting.

The caches of a reader hold only a few pages. At `PASSIVE_LEVEL` it therefore
takes other metadata from the [raw blocks in memory](#file-name-lookup) that
all requests share, and adds what it had to read. These blocks have a lock of
their own, which nobody holds while waiting for the disk. A random read of a
large file then usually takes a single disk request.

Blocks that still wait to be written do not have to reach the disk first. A
reader copies the list of them when it begins. Their contents only change after
all readers are done, even if they are sent to the disk in between.

The first two readers can grow their buffers to 256 KiB, 512 KiB or
1 MiB when both the request and the remaining file data are that large.
Growth happens outside the volume lock. A failed allocation leaves the
old buffer usable. The next six readers stay at 128 KiB. This adds up
to 1.75 MiB of retained nonpaged storage per volume to the 2.5 MiB of the
first eight readers. During growth the old and new buffers briefly coexist.

Requests of the Windows cache and unbuffered ones that begin on a page do not
need these buffers for whole blocks in a row. The disk gets a partial MDL and
writes to the pages of the request itself, up to 1 MiB at a time. Without that,
each run ends after 128 KiB and is copied once more, and reading a large file
in order takes about twice as long. Blocks that still wait to be written are
copied over the result. Everything else, such as metadata, parts of a block and
reordered pieces, still uses the buffer of the reader.

Every reader can submit up to eight disjoint runs before waiting. Each run has a separate IRP, completion event and slice
of the existing transfer buffer. The driver prepares the whole group
before submission. If it cannot allocate an IRP or MDL, it releases the
group and reads the remaining runs serially. It waits for every submitted
request even on cancellation, a short transfer or an I/O error. Only
complete groups are copied back in file order.

Multi-block paging reads on plain files can use the same readers through
`APC_LEVEL` when the I/O manager supplies an MDL and the mount has no
replay or orphan records. They use nonpaged memory and never grow a
transfer buffer. A mapped view may fault after the last handle closes.
The file object stays referenced by the section until final close.

### Asynchronous reads

A program can open a file for asynchronous I/O, have many requests open at once
and do something else meanwhile. If the driver finished each read before it
returns, they would run one after the other, and one thread with 32 open requests
would not read faster than with one. So these requests go the first way that fits:

1. What is in memory gets its answer at once. Windows does not call `FastIoRead`
   for these handles, so the driver does it itself.
2. An unbuffered read of whole blocks in a row needs a single request to the
   disk. The parser only looks up where they are, and the request of the program
   ends in the completion routine of that one. This happens in the thread of the
   program and never waits, neither for a lock nor for a reader nor for metadata.
3. Everything else is done by [threads of the volume](async.c): what the Windows
   cache does not have yet, fragmented pieces, the last part of a file, and
   requests whose metadata is not in memory. They also repeat what the disk could
   not read, or what ended while nobody may use the volume, for example around a
   [sleep](#sleep-and-fast-startup). From there on, it is a read like any other.

There are at most 32 threads per volume, as many as readers. They are made when
requests wait and end after ten seconds without work. If there is no memory for
the first one, a worker of Windows does the requests. Volumes do not share their
threads, because the disk of one can be a file on another, and a read of the
inner one would wait for a thread that it keeps busy itself.

Requests can be cancelled at any time. A request that the disk already has ends
with the disk. As on NTFS, a read can fail if the program closes the handle
before it has ended. Only writes that [wait for a checkpoint](#shared-checkpoints)
become pending, and those cannot be cancelled. All others finish before the call
returns.

### Windows file cache

Buffered reads at `PASSIVE_LEVEL` can use the Windows Cache Manager if the file
is at least 128 KiB long, or 64 KiB with fs-verity. The cache then holds
decompressed and verified data. For [smaller files](#small-files), setting it up
takes longer than it saves. The driver copies at most 1 MiB at a time, so that a
program can cancel a larger request.
The driver checks byte-range locks before each read, including hits. It
initializes the cache on demand and calls [CcCopyRead](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-cccopyread)
without holding the volume lock. A cache miss can issue a paging read
on the same file. Cleanup waits for in-flight copies on its own handle
before releasing that handle's cache map. On a read-only volume,
verification disables further cached copies on existing streams. If the driver
changes the volume itself, a new checkpoint would show any change by others,
and the cache stays.

The Cache Manager detects sequential reads and fetches the next data in
steps of 512 KiB from its own threads. It does not read ahead on opens
for random access. In the Windows 11 26H2 guest it also did not for the first
minutes after a start, neither here nor on NTFS, so measure later. Read-ahead
still in progress after the last close can delay a volume lock. The
[read-ahead test](tests/Test-GuestReadAhead.ps1) uses random access as its
control on the `--scattered` disk.

Pages stay in memory after a file is closed, until Windows needs the space.
Each of these files keeps about 2 KiB of nonpaged pool. The driver drops
them when a program [locks the volume](#cancellation-and-dismount) and before
the disk is removed, or right after that if it disappeared. The
[idle test](tests/Test-GuestIdle.ps1) counts the disk requests of a file that
was closed seconds before. On writable volumes, a program leaves memory with
its last handle, so that it can be replaced right after it ended.

Unless a program has [mapped the file](#writable-mappings), writes do not go
through this cache, and it holds nothing that the disk still has to get. A
write takes the lock of the file, drops the pages that it changes and only
then changes the file. Cached reads share that lock, so they cannot bring the
old contents back in between. Virus scanners can, because they read through
mappings of their own. If a page was read in that moment, the driver drops the
changed pages again after the write. After a failed write the volume is back
at its last checkpoint. The driver then drops all pages, and files that were
in use before are read without the cache.

When a file shrinks, Windows clears the rest of its last page and writes the
page back. If nobody has mapped the file, the driver accepts that request
without doing anything, because the volume already has the same contents.

The driver's `FastIoRead` routine copies data that is already resident.
It needs neither an IRP nor the volume lock, so threads reading cached
data do not wait for each other. The routine declines and leaves the
request to the IRP path if it would have to wait for the disk. Both use the
volume lock if a byte-range lock is held anywhere in the file, or if the volume
is being verified, removed or dismounted. The [Fast I/O test](tests/Test-GuestFastRead.ps1)
holds a byte-range lock to time the IRP path for comparison.

A miss can also decode or verify data next to the requested range. If
that fails on a compressed or fs-verity file, the driver repeats only the
request itself without the cache. Damage elsewhere does not fail a read.

Unbuffered I/O and mounts with replay or orphan records bypass the cache.
Files below 128 KiB, inline data and all decoding and verification still use the
locked parser. It also handles requests when all private readers are busy with
larger ones or unavailable, and repeats any read that failed without the lock.

Allocation queries use the same pool for address walks covering at least
4 MiB of a file. This includes sparse and compressed storage sizes and
ordinary allocated-range queries. The driver captures the range input and
maps the output before releasing the volume lock. It checks the handle,
cancellation and media state again before returning the result. A request
that overflows its output can still return a prefix of complete ranges.

The recovery arrays are immutable for the lifetime of the mount snapshot.
Readers hold [rundown protection](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-exwaitforrundownprotectionrelease)
on that snapshot and never wait for the volume lock while they do.
Verification and removal hold the lock, wait for those readers and discard
their caches before replacing or freeing the snapshot. On return the
driver checks the volume and open handle again before publishing a read, and
takes the normal path if either has changed.
If the disk gets marked for verification meanwhile, their requests ignore
that, and this check compares the volume first.

### Small files

Programs tend to open, read and close the same small files again and
again. [The driver](contents.c) keeps the contents of files below the
limits above in up to 32 MiB of paged pool per volume. Files that were
not read for a while go first. Like the Windows cache, it holds decompressed
and verified data. Contents outlive the handle. Verification and dismount
discard them.

The first buffered read at `PASSIVE_LEVEL` fetches the whole file, even
if the request is shorter. If any part of it cannot be read, nothing is
kept and only the requested range is read, so damage elsewhere in the
file does not fail the request. The same happens when memory is short.
Unbuffered and paging reads never use these copies.

The [small file test](tests/Test-GuestSmallFiles.ps1) compares random
pieces read by several threads with unbuffered reads and checks that
reading the files again never reaches the disk.

### Opening files from many threads

One lock per volume protects the parser and the caches. Most requests
hold it for about a microsecond, but putting a thread to sleep and waking
it up takes ten times as long. With several threads this wait used to
take most of the time.

* Reads of contents in memory, reads at the end of a file and queries
  that need only the inode or the name of a handle do not take the lock.
  They first check that the volume was not removed, locked or marked for
  verification. A read also requires that no byte-range lock is held
  anywhere in the file, and repeats these checks after the copy.
* A request that finds the lock taken polls for up to 50 µs before it
  sleeps. If the owner is waiting for the disk, it sleeps at once.
* File system filters attach state to every open file. The driver keeps
  [up to 4,096 closed files](open.c) per volume, about 2.5 MiB of nonpaged
  pool, so that the next open can reuse it. Freeing and rebuilding it for
  every open kept threads waiting for each other. Verification, removal
  and dismount free these files.

The [parallel test](tests/Test-GuestParallel.ps1) opens, queries and reads
files from eight threads while the volume is dismounted repeatedly.

## Pausing the driver

The driver has no unload routine. To take it out of use without a restart,
a program opens `\FileSystem\F2FSwinControl` and asks it to pause. A paused
driver refuses to mount but keeps serving volumes that are mounted, so the
caller dismounts those itself. Every answer includes the number of mounted
volumes and whether this driver can [write](#writing). Opening the device
needs the privilege to load drivers. The
[manager](../manager/README.md) uses this to turn the driver off, and the
[pause test](tests/Test-GuestPause.ps1) covers it.

In safe mode the driver refuses to start. Windows would load it there like
any file system, and a PC on which it crashes could not be repaired.

## Cancellation and dismount

The parser checks for cancellation
while mapping blocks and before each data transfer. An outstanding read
must finish before the driver can reuse the buffer. A cancelled request
reports zero bytes transferred.

Closing the last user handle can leave a file mapped. The driver keeps
the volume alive until the final close and rejects lock requests while
the file is mapped. When locking a volume or querying device removal,
the driver purges the pages of files without active views and lets deferred
closes finish outside the volume lock. It then checks the file object
count again before granting exclusive access.
[Test-GuestDismount.ps1](tests/Test-GuestDismount.ps1) checks that a mapped
view stays readable after a failed lock, then releases it and retries the
lock. It exercises both drive letters and volume GUID paths.

[Test-GuestMapped.ps1](tests/Test-GuestMapped.ps1) exercises compressed
files with and without fs-verity. Its [x64 probe](tests/mapped.c) closes
the file and mapping handles before touching the views, then reads the
pages in reverse order and checks the file hash and zero padding at EOF.
It also checks that shared writable mappings of these files fail. A separate test disk
contains a changed LZ4 literal with a valid cluster CRC. The first access
to the damaged page raises an in-page error with `STATUS_CRC_ERROR`.
See the [Hyper-V test procedure](tests/HyperV.md) for build and staging
instructions.

## File extents

[Get-F2FSwinLayout.ps1](Get-F2FSwinLayout.ps1) uses the same
[C# helper](F2FSwinDrive.cs) as the inode query. The summary counts
contiguous data runs, data blocks and holes separately. `HoleBytes`
includes only holes within the logical file size. An inline file has
no separate data blocks. The optional `-Extents` output gives byte
offsets and lengths in file order, with a null volume offset for a hole.
The helper reads at most 256 entries per request.

Use `-CountOnly` for a single `ExtentCount` per path. This includes holes.
The driver walks the same validated block map and returns a four-byte
count through [FSCTL_GET_RETRIEVAL_POINTER_COUNT](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/13ce4915-fc9c-4731-ab56-60224752e13e).
The requested starting VCN selects its containing run and every run
after it. The script starts at zero and reports zero for empty and
inline files.

```powershell
.\Get-F2FSwinLayout.ps1 -LiteralPath 'T:\folder\large.bin'
.\Get-F2FSwinLayout.ps1 -LiteralPath 'T:\bulk.bin' -CountOnly
Get-Item -LiteralPath 'R:\sparse.bin' | .\Get-F2FSwinLayout.ps1 -Extents |
    Format-Table FileOffset, Length, VolumeOffset, Hole
```

For plain regular files [FSCTL_GET_RETRIEVAL_POINTERS](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/f8a8bc64-0658-4753-9552-0a25f483b241)
returns one entry per contiguous run. A VCN counts filesystem blocks
from the start of the file. An LCN counts the same 4 KiB or 16 KiB blocks
from the start of the F2FS volume. A hole has LCN −1. The last allocation
unit can extend beyond the file's byte length. The driver validates the
actual mappings and coalesces adjacent data across segment boundaries.
The query reads no file payload. It cannot move or modify any blocks.

An input VCN inside a run returns the start of that run. If the response
doesn't fit, the driver returns `STATUS_BUFFER_OVERFLOW` with complete
entries. Continue at the final `NextVcn`. Inline files, empty files and
requests beyond the final block return `STATUS_END_OF_FILE`. Compressed
and fs-verity files return `STATUS_NOT_SUPPORTED`. Directory streams and
volume bad-cluster lists are outside the scope of this query.

On a volume handle with the volume management privilege,
[FSCTL_GET_RETRIEVAL_POINTER_BASE](https://learn.microsoft.com/en-us/windows-hardware/drivers/ifs/fsctl-get-retrieval-pointer-base)
returns zero sectors. Do not add the partition offset when interpreting
LCNs relative to the volume.

## Sparse files

A hole reads as zeros without a data block on disk. For ordinary files,
`FSCTL_QUERY_ALLOCATED_RANGES` walks F2FS block addresses, skips holes and
unwritten reservations, and keeps allocated blocks that contain only zeros.
It merges adjacent logical ranges and clips them to the requested window
and end of file. On `ERROR_MORE_DATA`, resume at the end of the last
returned range. Each record takes 16 bytes.

F2FS has no per-file sparse flag. F2FSwin calculates how many blocks a
dense file would need for its data, inode, external attributes and address
tree. A lower count sets `FILE_ATTRIBUTE_SPARSE_FILE`. The driver also
checks the inode's data pointers and, outside replay, missing tree roots.
These checks use only the inode already in memory during enumeration.

Preallocation can still hide a hole inside an existing external node,
and unwritten reservations there can count as allocated. An explicit
range query examines those nodes regardless of the sparse flag. For files
marked sparse, `GetCompressedFileSizeW` counts whole data blocks with
physical addresses, excluding metadata.

For inline, compressed and fs-verity files, the driver reports the entire
requested interval within the file. This keeps packed data intact and
ensures a range-based copy still reads every authenticated byte. The
driver cannot create holes or modify the source. See the
[Windows copy test](tests/Test-GuestSparse.ps1).

## Compressed files

To measure data storage, call [GetCompressedFileSizeW](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getcompressedfilesizew)
or request `FileCompressionInfo` on a file handle. F2FSwin walks the
addresses through logical EOF and counts each occupied filesystem block
in a compressed cluster or plain run. It skips holes, reservations,
compression markers, address nodes and fs-verity metadata. This query
does not decompress or authenticate file contents. Opening a protected
file still checks its descriptor, and reads still verify the data.

These sizes apply to the F2FS data stream. The driver reports
`COMPRESSION_FORMAT_NONE` because the Linux codecs have no Windows
compression format code. The logical file length and the allocation
bound used for memory mapping stay unchanged.

An F2FS file can mix compressed clusters, ordinary data blocks and holes.
The parser handles clusters of 4, 8, 16, 32, 64, 128 or 256 filesystem
blocks. The largest cluster is 1 MiB on a 4 KiB volume and 4 MiB on
a 16 KiB volume. The driver allocates nonpaged memory on demand for the
occupied input blocks, the decoded cluster and any Zstd context. The
per-volume workspace is capped at 8.25 MiB.

The driver validates the ownership of every packed block before reading
the payload. It groups adjacent blocks up to the transfer limit and
checks for cancellation between requests. Runs of ordinary blocks in
a compressed file stop at the next cluster boundary.

The write engine does not compress. Before it changes a compressed cluster, it
decompresses all of it and stores the pages in blocks of their own, up to the
end of the file. Other clusters stay as they are, and Linux compresses new
data in the file again. Linux keeps counting the blocks that compression
saves, unless somebody released them with `F2FS_IOC_RELEASE_COMPRESS_BLOCKS`.
Such files can only be deleted, since Linux does not change them either.

The driver caches the last complete decode. On 4 KiB volumes without
replayed nodes or orphans, a backward seek in the same file can retain
one more cluster in the idle verification buffer. This costs up to 1 MiB
within the existing budget. Forward scans skip the copy. If memory is
tight, the decoder can release the extra buffer and retry with one slot.
Each fs-verity read starts with an empty cluster cache. Compressed
fs-verity files reserve the second buffer for the verifier's pages.

[Parser tests](tests/test_codec_reads.py) check the reads across physical
gaps, mixed clusters, failed requests and remounts. The [guest test](tests/Test-GuestCodec.ps1)
compares sequential and alternating reads on four codecs. See the
[Hyper-V results](tests/HyperV.md) for the workload and measurements.

[f2lzo.c](f2lzo.c) uses the safe LZO1X decoder from
[miniLZO 2.10](vendor/minilzo/README.md) with a local extension for
LZO-RLE zero runs. Both codecs require a compression level of zero.
The stream selects the encoding. The decoder rejects unknown versions,
noncanonical end markers and extra bytes after the end of a block.

[f2lz4.c](f2lz4.c) calls the [upstream LZ4 decoder](vendor/lz4/README.md)
for LZ4 and LZ4HC. It also rejects zero match offsets and a nonzero low
nibble in the last token.

[f2zstd.c](f2zstd.c) accepts a single [Zstandard](vendor/zstd/README.md)
frame without a dictionary. The window must fit the cluster. All decoders
must produce exactly one cluster. The driver checks the compressed payload
checksum when the file supplies one.

## Testing

The [core tests](tests/test_core.py) use a DLL built from the same parser
sources. They can replace blocks in memory to exercise damaged metadata
without changing the original fixtures. The [query harness](tests/query_harness.c)
links the driver's `query.obj` against user-mode stubs. It checks twelve
directory information classes, short buffers, name filters and enumeration
across multiple requests.

The [damage test](tests/damage.c) changes the metadata and the compressed
data of a test image at random, corrects the checksums so that the damage gets
further, and then reads and changes the volume. The driver may refuse anything,
but it must not touch memory that is not its own, write outside of the volume,
keep memory, read without an end or commit something that it cannot mount.
Sometimes one of its requests for memory fails. The address sanitizer of MSVC
watches the memory. By default, `Run-DamageTests.ps1` tries 500 damaged
versions of 20 images in about a minute. Use `-First` and `-Count` for others.
A failure names its seed, which repeats it. This covers the parser and the
write engine but not the code between them and Windows.

For that, the [guest test](tests/Test-GuestDamage.cs) puts the same damaged
volumes on disks of the test VM. Three threads list, read, write, map, rename
and delete files on each, while the disk may go offline. Every request has to
end, and a volume that the driver changed has to mount again after a dismount.
`Run-DamageTests.ps1 -Save` writes the volumes for it to a folder. See the
[Hyper-V guide](tests/HyperV.md) for how to run it.

The [low memory test](tests/Test-GuestMemory.cs) uses a volume while Driver
Verifier refuses some of the driver's allocations. Each request may only fail
for that reason and is repeated until it works. In the end, all files have to be
as if nothing had failed.

The [16 KiB tests](tests/test_wide.py) check each compressed cluster and
reconstruct the five Merkle trees independently. The [guest test](tests/Test-GuestWide.ps1)
alternates between compressed and verified streams and checks boundary
reads against files with known SHA-256 hashes.

The [Linux 7.3.8 test](tests/test_linux738.py) compares seven complete files
against their [expected sizes and hashes](../tests/fixtures/linux-7.3.8-expected.json).
It also checks the length and three ranges of a 5 GiB sparse file. The
fixture was written on Linux and remounted there with `ro,norecovery` before
the Windows tests.

[Images written by Linux 7.4](../tests/fixtures/linux-7.4.txt) go through
the same checks as their 7.3.8 counterparts. They cover xattr recovery,
compression, fs-verity and the NAT boundary of a 320 GiB volume.

The [bulk test](tests/Test-GuestBulk.ps1) copies a non-sparse file larger
than 4 GiB to NTFS. With `-Phase Copy -CompareNtfs`, it also times a second
copy on that NTFS volume. The first copy has just been hashed, so the
second copy may read cached data. With `-Phase Browse` the test times
directory listings and opening a second file to read 4 KiB during the
copy. It reports the median, 95th percentile and maximum for each operation.
Use `-PassThru` with `Copy` or `Browse` for one object per verified copy.
With `Browse` the object includes the sample count and both p95 values
in milliseconds. The concurrent test compares a single
reader with eight independent readers making the same requests on two
files. The optional [parser test](tests/test_bulk.py) verifies each 1 MiB
chunk and counts both requests and blocks. Use `--batch-kib` with 128,
256, 512 or 1024 to check a specific cap, or `--single-block` to disable
batching. Use `--profile` to count payload and metadata reads for requests
from 64 KiB to 1 MiB. The guest's `-Phase Sequential` times the same
128 MiB just below 4 GiB, excluding the per-MiB hash checks.
`-Phase Mapped` verifies that window in permuted order through a view
that crosses 4 GiB and a second view starting 37 bytes above 4 GiB.
Both views remain open after closing the stream and mapping handles.
To interleave that window across groups of four segments, pass
`--fragmented` to [New-BulkDisk.py](tests/New-BulkDisk.py) with
f2fs-tools 1.17.0. The generator checks the entire source image against
the pinned layout before changing the temporary image. Use separate
output directories and attach only one copy at a time, since the
layouts share the same disk and partition identifiers. Use `--scattered`
to place the 256 blocks of each aligned MiB in separate runs. The
[cancellation test](tests/Test-GuestCancel.ps1) accepts `-BulkManifest`
with the path to `bulk.json` to target the last full MiB below 4 GiB.
Add `-Ranges` for a logical allocation scan or `-Extents` to cancel a
physical layout scan of the pinned `--scattered` image. The latter
checks the entire response digest before and after cancellation.
Run `test_bulk.py` with `--extents` to reproduce that digest and compare
each scattered address with the generator's permutation.
The [random read test](tests/Test-GuestRandom.ps1) compares the same
4–64 KiB seeks in a contiguous extent and a copy interleaved across
four segments. The [parser test](tests/test_random.py) checks the data
and counts metadata reads for both layouts.
See the [Hyper-V guide](tests/HyperV.md) for
fixture generation, timings and test conditions.

[LZO tests](tests/test_lzo.py) exercise individual instructions and read
[Linux LZO and LZO-RLE files](../tests/fixtures/lzo-7.3.8.txt), including
a cluster of zeroes, mixed storage and data with a valid checksum but an
invalid stream. [Cluster tests](tests/test_clusters.py) read across cluster boundaries,
exercise cache replacement and retry after a failed read. Separate
[LZ4](tests/test_lz4_reference.py) and [Zstandard](tests/test_zstd_reference.py)
tests compare the output with independent user-mode libraries.

For an optional [LZO1X comparison](tests/test_lzo_reference.py), generate
a new archive on 64-bit Linux with liblzo2 2.10, then replay it on Windows
after running `Run-CoreTests.ps1`. Both commands below use the same checkout.
They require `uv` on both systems. The reference library covers LZO1X.
The LZO-RLE tests use the Linux file system image.

```powershell
wsl.exe --exec uv run --no-project -- python -I native/tests/test_lzo_reference.py .lab/lzo.json.gz --generate
uv run --no-project -- python -I native/tests/test_lzo_reference.py .lab/lzo.json.gz --replay .lab/native_tests/f2core-tests.dll
```

### Windows 11 guest results

With Driver Verifier enabled, the guest copied 254 ordinary files and 22
compression samples. All 276 copies matched their SHA-256 manifests. The
Zstandard 1.6.0 comparison disk reused 16 of those files with one cluster
re-encoded.

The driver rejected write access, creation, overwrite, rename and deletion
on a test disk whose partition allowed writes. All ten VHD copies had the
same SHA-256 hashes before attachment and after detachment. The
[guest test notes](tests/HyperV.md) describe the test builds,
including their original SDK and WDK versions.

The [INF test](tests/Test-GuestPackage.ps1) installed the package in the
Driver Store and verified the service path and the INF, SYS and CAT hashes.
The guest copied the same 247 files after installation, after a reboot and
after reinstallation. Each copy matched its reference hash. On removal,
Windows reported that no reboot was required but left the service pending
deletion. Reboot the guest and check that both the service and the package
are gone before reinstalling.

The kernel tests used disposable virtual disks. Physical device removal
and long-running concurrent workloads still need testing. The driver
does not support unloading while Windows is running.
