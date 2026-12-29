# TT NTFS Native — release notes

## 0.5.0 — 2026-11-26

### Two copies at once no longer hang the disk

When two programs wrote to the same disk at a time, the disk could stop
responding, and with it everything that used it. Copying into a folder that was
open in Finder could do the same, and so could saving a document at the moment
the disk was synced. In other cases the disk could turn read-only although
nothing was wrong with it: when new files with extended attributes went into an
open folder, and, rarely, when a file grew or got an attribute during a sync. Rarer
combinations could crash the extension, so that the disk went away. On disks with
clusters smaller than 4 KiB, a file that was cut short while it was being written
could overwrite part of another one. We have only seen that with delays put in on
purpose.

A file with many names or attributes could be lost: when it was left with few of
them during a sync and then got new ones, it could not be opened after the next
mount. That sync could also write over a few kilobytes of another file. It takes
exact timing, and happened only rarely in our tests.

In all of these, two parts of the driver worked on the same file, or on a file
and its folder, at the same moment, and waited for each other or read what the
other had half changed. They now take turns in a fixed order. Found in our own
tests, not reported by anybody. Present in 0.4.2 and in 0.5.0 Beta 1, and in part
in the Linux driver.

### Reading many files could make the disk go away

The driver keeps the last few thousand files it has worked on in memory. When it
made room for more, it could run out of space on its own stack, and the extension
crashed: the disk went away in the middle of the work. It came back when it was
mounted again, but without the changes that had not been written yet. It took a few
thousand files that were downloaded in Windows, which marks them, and other work on
the Mac in between. On our test Mac it happened while copying them from the disk.
Making room could also hang the disk. It now happens at the end of each request,
one file after the other. Found in our own tests. Present in 0.4.2 and in 0.5.0
Beta 1.

### Unplugging the disk right after saving could lose the file

When a file has several extended attributes or a long name, the disk also holds a
list of where its parts are. Closing a file writes it to the disk, but this list
followed about a second later. If the disk was unplugged or lost power within that
second, or turned read-only after an error, the file was still in its folder but
could not be opened. With seven attributes this went for any file, with four for
names from 85 characters on. Now the list is written along with the file. Disks
that were ejected first were never affected. Found in our own tests. Present in
0.4.2 and in 0.5.0 Beta 1; the Linux driver has the same gap.

### Some sparse files read as zeros after their first cluster

A file with holes can end up with a list of its parts whose first entry covers a
single cluster, usually 4 KiB. The driver then overlooked the rest: everything
after that cluster read as zeros, and writing there turned the disk read-only. The
data was still on the disk, and this version reads it. Rare, and found in our own
tests. The Linux driver has the same bug. Present in 0.4.2 and in 0.5.0 Beta 1.

### Some files turned the disk read-only when they grew

A file's name and attributes share a small record with the list of its clusters.
When they filled that record to the last byte, the disk turned read-only as soon as
the file grew. It takes a name of about 130 characters and attributes of exactly
the right length, so it was rare. Such files can grow now. Present in 0.4.2 and in
0.5.0 Beta 1, and in the Linux driver.

### Saving over a file on a full disk no longer loses it

Many apps save by writing a new file and renaming it onto the old one. On a disk
with no space left, that rename could fail when the old file was already gone.
Now the old file stays until the new one has its name. Present in 0.4.2 and in
0.5.0 Beta 1; the Linux driver has the same bug.

Extended attributes, in which macOS keeps things like a file's color label and its
download mark, had a similar problem: when a new value did not fit on the disk,
the old one was lost, without any other sign. Now the old value stays. Present in
0.4.2 and in 0.5.0 Beta 1.

### Renaming and saving on a full disk no longer turn it read-only

Beta 1 fixed this for new files (see "A full disk no longer turns read-only"
below). Renaming a file, making a hard link, adding to a small file and setting
an extended attribute could still do it. An extended attribute could also crash
the extension, so that the disk went away. In Beta 1 a disk that had turned
read-only also came up read-only the next time, and the last changes were lost.
These now fail with "no space" and change nothing, so you can delete something
and go on. Two cases are left, on a disk without any free space. One is when a
folder's list of names needs more room at its top level, which mostly happens in a
new folder or in one with two or three files. The other is rare: a change to a file
whose long name and many attributes fill its record to the last byte. If Beta 1 has
left a disk read-only like this, choose **Mount R/W Anyway** in the menu or run
`chkdsk /f` on it in Windows. Present in 0.4.2 and in 0.5.0 Beta 1.

### Names typed in another case

A file stored as `readme.txt` could be opened as `README.TXT`, as in Windows, but
not deleted or renamed by that name, and trying to rename it turned the disk
read-only. Both work now. Files named in Windows were not affected. Renaming a
hard link onto another name of the same file, which also turned the disk
read-only, now does nothing, as on other disks. Present in 0.4.2 and in 0.5.0
Beta 1.

### Changing a file while it is being renamed

When one program set an extended attribute on a file, such as the download mark,
at the moment another one renamed or replaced it, the disk could turn read-only or
stop responding. In 0.4.2 this could also damage the file. The two now wait for
each other. Present in 0.4.2 and in 0.5.0 Beta 1.

### Small files on disks with 512-byte clusters

On an almost full disk with 512-byte clusters, a small file with an extended
attribute could lose its end when something was added to it. In Beta 1 the file
survived, but the disk turned read-only. Now the write works, or fails with "no
space" and leaves the file as it was. Disks with larger clusters are not
affected. The Linux driver had the same bug. Present in 0.4.2 and in 0.5.0
Beta 1.

### Disks with 4096-byte sectors can be written

Most disks count in sectors of 512 bytes, some in sectors of 4096 ("4Kn"): the
internal SSDs of Macs with Apple Silicon, for example, and some large external
disks. The extension could not mount any of these, so macOS used its own driver,
which only reads. Earlier notes and our website said that such disks work. That had
been measured with a test tool, not with the app. They now mount read/write, and
the tests treat a disk the way the app does. A disk that was copied sector by sector
from one with 512-byte sectors still does not mount. Present in 0.4.2 and in 0.5.0
Beta 1. (#24)

If such a disk has a GUID partition table, `diskutil` in the Terminal cannot
unmount, eject or mount it while the extension serves it, and Disk Utility relies on
the same part of macOS. That part does not know file systems from other makers, and
we cannot change it. Eject the disk in the Finder or in the app's menu instead.

### Disks show up on the Desktop

Windows marks the top folder of every NTFS disk as hidden. The extension passed
that on, so macOS left the disk off the Desktop and out of the Computer window,
although it was mounted and opened from the sidebar. The top folder is no longer
reported as hidden; files and folders that Windows hides still are. Present in
0.4.2 and in 0.5.0 Beta 1. (#7)

### Disks formatted with 32 or 64 KiB clusters mount read/write

NTFS keeps a backup of its first file records, and the larger the clusters, the
more records it holds. Windows does not keep all of them up to date, but this
driver compared them all, took a difference for damage and mounted the disk
read-only, although chkdsk found nothing wrong. It now compares only the system
files' records, as the upstream driver now does. Present in 0.4.2 and in 0.5.0
Beta 1. (#20)

### Replaying the journal keeps that backup up to date

With clusters above 4 KiB, Replay Journal could leave parts of the same backup
out of date, and the disk came up read-only for errors right after it. With
512-byte clusters it wrote only half of a backup record, and wrote past the end
of a memory buffer on the way. The replay now updates every record the backup
holds. If an earlier version has left a disk in this state, run `chkdsk /f` on it
in Windows. Present in 0.4.2 and in 0.5.0 Beta 1. (#20)

### Disks with clusters under 4 KiB stay writable

On a disk formatted with 512-byte, 1 KiB or 2 KiB clusters, saving files could be
taken for a disk error, and in Beta 1 such a disk then came up read-only the next
time, although nothing was wrong with it. Clusters of 4 KiB, the usual size, and
larger are not affected. If Beta 1 has left a disk in this state, choose **Mount
R/W Anyway** in the menu or run `chkdsk /f` on it in Windows. Present in 0.5.0
Beta 1; 0.4.2 has the error but not the read-only mount.

### A write into a sparse file could show a deleted file's data

Sparse files -- Windows' sparse files, disk images, partial downloads -- have
holes. A write into a hole that did not cover whole clusters got new clusters,
and the bytes around the write kept whatever those clusters held before, often
a deleted file's data, readable after a remount: 3,996 such bytes around a
100-byte write with 4 KiB clusters. New clusters are now zeroed around a write,
and a write into holes that fails part way gives back the clusters it had
taken instead of leaving them in the file. Present in 0.4.2. (#13)

### A compressed file could be written over another one

On fragmented free space, the compressed writer put the end of a compression
block on clusters another file owned, and a disk check found nothing wrong. It
now writes each part of the block to the clusters it was given. The upstream
driver has the same bug. (#13)

### A failed rewrite of a compressed file no longer loses the block

Rewriting part of a compressed file freed the old compression block before
writing the new one, so when the disk was full or the write failed, the block
was lost: 64 KiB read back as zeroes. Now the new block is written first, and
the old one is released only once the new one is recorded; a failure leaves the
old block as it was. One consequence: on a disk with no free space at all,
rewriting part of a compressed file now fails with "no space", even when the
new data would need fewer clusters. (#14)

### A disk that needs checking stays marked until it is checked

NTFS has a mark that asks Windows to check a disk. This driver sets it when it
starts writing and clears it when it finishes cleanly, so a session on the Mac
that is cut off mid-write -- a pulled cable, a crash -- leaves it set. 0.4.2
cleared that mark the next time it merely looked at the disk, and after a disk
error, so Windows never checked it. Now the mark stays, and such a disk mounts
read-only, saying why, until chkdsk has run in Windows. The same applies to a
disk Windows itself flagged for chkdsk. Without a Windows PC at hand, **Mount
R/W Anyway** in the menu clears the mark after a warning, and the disk mounts
read-write from then on.

After a disk error, this driver now writes nothing more at eject except that
mark: changes that had not reached the disk are lost, as in a crash, rather
than written over what is there.

Disks that Windows left after an unsafe removal, a crash or Fast Startup are
not affected: Windows marks those in its journal, which Close Journal and
Replay Journal handle as before. When a disk has several reasons to stay
read-only, the menu now shows the most basic one first. Also fixed: when
discarding a hibernated Windows session failed, the disk stayed writable while
the menu said read-only. (#15)

### A full disk no longer turns read-only

On a full disk, creating a file failed with "operation not permitted" or
switched the whole volume to read-only. It now fails with "no space", and the
volume stays writable. A create that failed on a full folder could make the
next new file disappear; that is fixed, and file records freed on a full disk
are given out again. (#11)

### Five cluster allocation fixes from the upstream driver

The allocator could report a disk full while clusters were still free, which
stopped small volumes early. A damaged cluster map pointing past the end of the
volume could make a write overwrite the backup boot sector; it now gives an
I/O error. And the free-space count stays right when freeing fails. (#12)

### macOS 27: the app turns the extension on itself again, when it can

0.4.2 sent everyone on macOS 27 to System Settings. With Full Disk Access,
macOS 27 lets the app turn its extension on itself, as on 26 (#2), so the
button reads **Enable Extension** again, tries that first, and opens System
Settings only when macOS refuses. The menu now notices when the extension is
switched on or off in System Settings, and uninstalling on 27 checks that it
is really off. (#16)

### The app says when a new version is out

Once a day the app asks GitHub for the latest version number. When a newer one
is out, the menu and Settings → About say so, with how to update; Homebrew
users are given the `brew` command. Nothing is downloaded or installed. This is
the app's first network request: it sends no cookies or identifiers, only the
app's name and version, and **Check for updates** in Settings turns it off.
(#16)

### A star on GitHub

Once disks have mounted read/write on three separate occasions, the menu shows
one line asking for a star on GitHub. Following it or closing it retires it
for good, and Settings → About has a permanent link. Nothing is sent anywhere.
(#9)

---

## 0.4.2 — 2026-11-20

### macOS 27: the extension is turned on in System Settings

macOS 27 no longer lets the app turn its own extension on: reading FSKit's list
of enabled modules fails with a permission error, which is what the Enable
button reported there (#2). The switch in System Settings, which never worked
for a third-party file system on macOS 26, does work on 27. So on 27 the button
reads **Open System Settings**, opens the pane, and the app notices as soon as
the extension is on. In System Settings choose **By Category → File System
Extensions** and turn TT NTFS Native on; the switch in the By App list does not
stay on. Removing the app from Settings takes the same route on 27. Nothing
changes on macOS 26. (#4, by @MaiwulanjiangMaiming)


### Accented and non-Latin names written by Windows open from Mac apps

Windows stores a name in the composed Unicode form, with é as one character.
Mac apps ask for names in the decomposed form, e followed by an accent, and the
driver compared the two byte for byte. So Mac apps could not open, save over,
rename or delete such files -- names like `café.txt`, Korean, Greek, Cyrillic,
or Japanese with voiced kana -- though Terminal could. A lookup that finds no
exact match now tries the other form. Saving over such a file replaces it and
keeps its original spelling, where before it added a second entry beside it.
Names are still stored exactly as given; nothing already on the disk is
rewritten. (#6, by @hanzhs)


### The commit in Settings → About is a public one

0.4.1 was built just before the repository was published, and its About section
named a commit that does not exist in the public history; its source is
identical to the public `v0.4.1` tag (#5). This build is made from the public
history, so the commit it names can be looked up.

---

## 0.4.1 — 2026-09-19

### The app and the disk image have an icon

They had none. A drive glyph with the NTFS wordmark now appears on the app in
/Applications and the Dock, and on the mounted disk image.


### Every switch in Settings now does what it says

Each of the switches was traced from the window to the point on disk where it
takes effect, then exercised live in both states through the installed
extension. Seven were already real. Two changes fell out:

* **TRIM is disabled, with the reason beneath it.** The setting is wired all the
  way to the allocator, but macOS's FSKit gives a file system no way to issue
  TRIM at all -- checked against the current SDK. An enabled switch that does
  nothing is a mock. The setting is kept so it takes effect the day Apple adds
  the primitive.
* **Two new switches**, under Compatibility:
  * *Hide macOS dot-files from Windows* -- `.DS_Store`, `._*`, `.Spotlight-V100`
    and `.fseventsd` get the Windows hidden attribute when created, so Explorer
    stops showing them on a shared disk.
  * *Write symlinks in WSL format* -- off by default. On, every link uses the
    WSL-only tag, which Windows itself cannot follow; for a disk used mainly
    from WSL.

Verifying the dot-file switch found a bug in the create path: the kernel passes
an empty flags word on every new file, and it was being read as "clear the
hidden bit", undoing what the option had just set. Fixed; `chflags` on existing
files behaves as before.

One thing worth knowing about *Mount volumes read-only*: it works -- every
write is refused -- but FSKit gives a file system no way to tell the kernel the
mount is read-only, so Finder shows no lock badge and the error reads
"Permission denied" rather than "Read-only file system".

---

## Build of 2026-09-19 -- version 0.4.0 (commit 18f7c70)

### Version and copyright, visible

Settings now has an About section showing the version, the build number, and
the exact source commit the build was made from -- so a bug report can name
it. It also carries the copyright notice (TechTag GmbH), the licence and
no-warranty statement the GPL asks an interactive program to show, and the
statement that the complete source is available under the same licence.

This is the first build with a real version number. Earlier DMGs all reported
"1.0 (1)".

### Compressed folders: subfolders inherit; files stay uncompressed on purpose

A subfolder created inside a compressed folder now carries the compression
marker, so Windows compresses what it creates there. Files created from the
Mac inside a compressed folder are still written uncompressed. That is
deliberate: enabling compression on new files was tried, and it produced
corrupt files. Until the underlying writer is fixed, an uncompressed but
correct file is the right outcome. Reading, and modifying files Windows
compressed, is unaffected and verified against Windows.

---

## Build of 2026-09-18, second (commit d3a19a0)

### A compressed folder no longer takes the whole disk read-only

Creating a file inside a folder Windows had marked compressed made the volume
read-only -- sometimes on the first file, sometimes on the third -- and it
stayed that way until the disk was unplugged and replugged. Everything else on
the disk became unwritable, not just the compressed folder.

The cause was a flag with two meanings in the Linux source this driver is
ported from. On a folder it means "compress the files created here"; two
other places read it as "this is compressed data" and, faced with the folder's
own index, either refused outright or wrote a file-size where the folder's
index geometry lives. Either way the driver concluded the folder was corrupt
and did the safe thing: it stopped writing. Nothing on disk was ever wrong.
Both places now know the difference.

Verified against a folder Windows compressed: twelve files written from the
Mac, Windows' own compressed file appended to and overwritten in place,
`chkdsk /f` clean, and Windows reads every byte back as written -- the
modified compressed file included, and still compressed.

**One gap, not a fault:** files created from the Mac inside a compressed folder
are valid but not themselves compressed. Windows would compress them. They
take full space until Windows or `compact` gets to them.

---

## Build of 2026-09-18, first (commit 166b6ed)

### Symlinks survive `chkdsk`

The previous build's symlinks were correct on disk and Windows followed them --
until `chkdsk` ran. After that, Windows listed every one as an empty file.

The cause was a rule this driver had inherited without knowing it broke one:
Windows forbids a file from carrying both a reparse point and extended
attributes, and the Linux source this driver is ported from puts three small
extended attributes on every file it creates, symlinks included. Windows
tolerates the combination when opening the link. `chkdsk` does not: it
silently rewrites the link's directory entry as an ordinary file, and reports
no problems because, by its rules, there were none.

Symlinks no longer carry those attributes. A symlink's permissions are fixed by
definition and its ownership is set per volume, so nothing is lost. Verified
with the exact sequence that had broken every earlier set: `chkdsk /f`, a
read-write session on the Mac, back to Windows -- all links intact.

**Symlinks made by earlier builds** still carry the attributes, and the next
`chkdsk` will still demote their Windows listing. They keep working on the Mac
either way. Recreating them with this build fixes them.

### Everything in the previous build, now verified against real Windows links

The previous build's reading of Windows junctions and directory symlinks had
been tested against reconstructed examples. It has now been tested against
links Windows itself made on the test disk -- `mklink /J`, `mklink /D` with
relative and absolute targets, and a plain `mklink`. All present as symlinks
on the Mac, all resolve to the right place, `cd` works through a junction, and
deleting one removes the link and nothing else.

---

## Build of 2026-09-17, third (commit d95d728)

### Windows directory links and junctions are no longer empty folders

A directory symlink or junction made on Windows -- `mklink /D`, `mklink /J`,
and the ones Windows itself plants on every system disk, such as `Documents
and Settings` -> `Users` -- showed on the Mac as an empty folder. They are now
symlinks, and they resolve: a junction one folder deep to `C:\Users` reads as
`../Users`, exactly where the target is relative to the volume. Deleting one
removes the link and leaves its target alone. This defect was inherited from
the Linux source; the same fix landed upstream in June 2026.

### `ln -s somedir` now makes a link Windows can `cd` into

Windows has two kinds of symlink and chooses at creation; POSIX has one. A
link to an existing directory is now written as the directory kind, which
Windows lists as `<SYMLINKD>` and `cd`s through. Verified on Windows 10. Links
to files, dangling links, absolute paths, and paths that pass through another
link stay file-type, which is what every other driver writes.

### A latent inconsistency that broke links after a Windows round trip

Every symlink this driver wrote carried a wrong value in one of the two on-disk
copies of its name -- the packed EA size where the reparse tag belongs. Nothing
complained, including `chkdsk`, until a volume went to Windows and back: the
links that had listed as `<SYMLINK>` came back as zero-byte plain files. The
data was intact; only the label had been reconciled the wrong way. Both copies
now carry the tag from the start.

Also fixed on the way: an absolute Windows symlink (`\??\C:\target`) was read
as a path against the Mac's root; and a Windows `mountvol` mount point, whose
display name is empty, could not be read at all.

---

## Build of 2026-09-17, second (commit 0023620)

### Symlinks now work on Windows

Every symlink this driver created was invisible in Explorer and unopenable from
the Windows command line -- `type` reported "The file cannot be accessed by the
system". The data behind the link was fine; the link itself was unusable.

Two causes, both fixed. The link was marked as a hidden system file, so `dir`
and Explorer skipped it. And it carried the WSL reparse tag, which native Windows
refuses to follow; Linux's ntfs3 driver cannot read it either. That tag was
inherited from the Linux source this driver is ported from, and the justification
in this project's own notes for keeping it -- "it is what Linux writes" -- turned
out on inspection to be false.

Symlinks are now written with the native Windows tag whenever the target can be
expressed in it, which is every ordinary link a copied tree contains. Verified
on Windows 10: `dir` lists them as `<SYMLINK>`, `type` follows them, and
`chkdsk /f` finds no problems. A target Windows cannot name -- one containing
`: * ? " < > |` or a literal backslash -- keeps the WSL tag so it survives
unchanged, which is the same per-link rule Microsoft's own WSL applies. A new
`wsl_symlinks` mount option forces the old behaviour for every link.

Also fixed on the way: a native symlink written by Windows or Linux reported a
size of 0 bytes after a remount, because only WSL-tagged links were decoded at
load. Both kinds now stat correctly.

One thing to know: a symlink to a *directory* is written as a file-type link,
which Windows lists as `<SYMLINK>` rather than `<SYMLINKD>`. Following it works;
`cd` through it from cmd may not. Recorded as a follow-up.

---

## Build of 2026-09-17, first (commit fb7c1bb)

### Journal replay is now verified against Windows, not inferred

Four scenarios were captured from a real Windows 10 machine -- each one a genuine
interrupted write, with the disk pulled mid-operation -- then replayed both by
this driver and by Windows, and the results compared byte for byte.

| what was interrupted | journal records | result |
|---|---|---|
| creating a file and a directory | 5 | matches Windows |
| 25 deletes and 25 creates in one directory | 448 | matches Windows |
| appending 300 MB to a file | 1113 | matches Windows |
| `chkdsk` on a volume **only this driver** recovered | -- | **no problems found** |

That last row is the one that matters most: Windows never saw the journal, and
still found nothing to correct in a directory index this driver had rebuilt from
50 pending operations.

Two real bugs were found and fixed along the way, both of which would have
mattered on ordinary crashes: an index block written into a freshly allocated
cluster came out without its integrity data, which made every later read of it
fail; and a replay payload could be truncated.

### "Close Journal" when nothing needs replaying

Fast Startup is on by default in Windows, and a normal shutdown with a disk
attached does **not** close that disk's journal. The volume then looks dirty
while being completely intact -- nothing to replay, no unfinished writes.

Until now the app offered "Replay Journal" and warned about possible file system
damage. For this case every word of that was wrong. It now reads **Close
Journal**, explains that Windows simply left the journal open, and says plainly
that it changes two pages of bookkeeping and touches none of your files. The
original warning is kept, with a count, for journals that really do carry
unfinished work.

---

## Build of 2026-09-15, third (commit c8f9e94)

### A volume whose journal has no restart page is now usable

Some volumes carry a `$LogFile` whose two restart pages have been erased, with
record pages still behind them. We called that corrupt and mounted the volume
read-only, permanently, with no way forward except Windows.

**Windows does not agree, and it is right.** Given such a volume -- a Windows
Recovery partition in this state since 2022 -- Windows wrote two fresh restart
pages, left every record page alone, and mounted it read-write. It did not erase
the journal and did not repair anything.

This build does the same: **two writes, and the volume mounts**. The restart
pages we produce match Windows' own in version, state and geometry.

Worth stating what this is not. It does not repair a volume. The recovery
partition had a real structural inconsistency, and Windows did not fix that
either -- `chkdsk` is still the tool for that, and a journal cannot substitute.
What changed is only that a missing journal header is no longer mistaken for a
damaged volume.

A journal that genuinely says "replay me" is still refused read-write, as before.

---

## Build of 2026-09-15, second (commit 60710f0)

One change over the earlier build today, and it is worth having.

### Mounting a disk read-write no longer rewrites its whole journal

Every read-write mount of a volume Windows has used rewrote the entire
`$LogFile`. Measured at the device on a real Windows volume: **1,420 writes,
5.5 MiB**, for a mount that changed nothing else. Your 500 GB disk carries a
64 MiB journal, so the same mount was about **16,384 writes**.

Worse than the cost was the order: the erase destroyed the two restart pages
*first* and then spent thousands of writes on the rest, so a crash anywhere in
that window left a journal full of recoverable work with nothing left to reach
it by. That is exactly what this driver did to a disk on 2026-09-13.

It now writes **two restart pages, last** -- the same thing Windows leaves on a
clean dismount, and what the Linux `ntfs3` driver and `ntfsrecover` both write
after replaying. The full erase remains as a fallback for a journal too damaged
to rewrite.

**Measured: 1,420 writes -> 2. Verified across two Windows round trips:**
`chkdsk /f` reported no problems both times, files opened normally on Windows,
and payloads hashed identically on return. Windows rewrote the two restart pages
itself on mount, changing 38 of 8,192 bytes of bookkeeping and keeping our
format rather than correcting it.

A journal that is genuinely corrupt is still refused a read-write mount before
any of this runs, so that case is untouched -- and no longer erased, which is
safer than before.

---

## Build of 2026-09-15, first (commit a47cd6e)

53 commits since the previous build. Read the first two sections before
installing over an older copy; the rest is detail.

### Read this first

**Two defects in the previous build could destroy data.** Both are fixed here.

- **Any volume whose logical sector size is not 512 bytes was destroyed by the
  first metadata write.** One `mkdir` was enough: the first six MFT records came
  back freshly formatted and the volume would not mount again. This affects true
  4Kn disks. Most external SSDs are 512e, which NTFS records as 512 and which was
  never at risk.
- **Appending to a compressed file silently did not work.** Three separate bugs,
  all of them present in the Linux source this driver is ported from. Each
  reported success to the caller and each left the volume passing a structural
  check, so nothing looked wrong.

If you wrote to a 4Kn disk or appended to a compressed file with an earlier
build, check those volumes with `chkdsk /f` on Windows.

### Journal replay now works, and has been checked against Windows

The Replay Journal button **had never done anything, on any volume.** Disk
Arbitration loads the extension twice for one mount -- a probe with a read-only
handle, then the instance that actually serves the volume -- and the probe was
consuming the request, then refusing the work it had just claimed because the
device was read-only. Silently, because the refusal was logged by an instance
about to be torn down.

With that fixed, replay was run against a real Windows 10 dirty journal
(version 2.0, the format modern Windows writes) and **reproduced Windows' own
result**: the same pending directory and file recovered, file contents identical
byte for byte, and the MFT record differing from Windows' in exactly the two
update-sequence fixup slots, which differ on every write by definition. `ntfsck`
calls the result clean.

That is one scenario out of five in the test plan, so replay remains **opt-in per
volume** and is not offered automatically. It is no longer unverified, but it is
not yet proven across the range of operations a real crash produces.

### Windows has now checked our writes

`chkdsk /f` on Windows 10 reported no problems on a volume this driver had
written 626 files and 608 MiB to -- covering the resident/non-resident boundary,
fragmented 200 MiB files, a 500-entry directory index, 255-character and CJK and
NFC-versus-NFD names, alternate data streams, hard links, symlinks, and a
delete/rename churn -- and all 626 files then verified byte for byte on the way
back. Both halves matter: `chkdsk` repairs what it finds, so a clean verdict
alone would not have been enough.

Its own counts corroborate the write: +2 reparse records for our two symlinks,
+618 index entries, +16 data files for the alternate streams.

This closes phase 2 of the port. One Windows build, one disk, one pass -- it is
evidence, not a warranty.

### Fixed

- 4Kn and other non-512-sector volumes are writable (two unit errors in the
  vendored Linux source: bio sector numbers divided by the filesystem block size
  instead of 512, and the MFT mirror dropping the page index)
- three compressed-write data-loss bugs, all upstream's: a write into the
  allocation rounding was lost, `initialized_size` was never advanced, and
  zeroing a compression block that held data left the data
- journal replay reaching the instance that can perform it
- a replay payload that points past its own record is zero-filled rather than
  read from the neighbouring log record
- `fsync` no longer returns success when the device flush failed
- unmount no longer fails on USB devices, and a failed flush no longer claims
  the volume may be inconsistent
- an I/O error at mount is reported as an I/O error, not as "not an NTFS volume"
- a volume that drops to read-only after errors now says why, and tells you to
  copy your files off
- pre-1970 timestamps no longer cross the API denormalised
- the hard-link cap is enforced at 1024, matching what Windows itself allows
- writes to a symlink are refused rather than writing a stream nothing reads
- an unaligned load in the compressor
- the app's status file could not be read after an upgrade, so no volume showed
  any status until every one was remounted
- an eject-failure message could outlive its disk and reattach to the next one

### Performance

Streaming writes are ahead of Apple's own exFAT module (1.15x); overwrite and
append are level; every metadata operation is within the "2x of exFAT" bar.
Deleting from a large directory is 3.5x faster than the previous build. Reads on
a USB SSD are within about 11% of Apple's built-in driver, which is close to the
enclosure's ceiling.

Small random writes remain slower than exFAT. The cause is measured rather than
guessed: macOS works in 16 KiB pages, so a 4 KiB write becomes a 16 KiB device
write. Apple's own module pays the same cost.

### Known limitations

- **`fsync` cannot promise durability.** FSKit exposes no device-cache barrier
  of any kind, so a successful `fsync` does not guarantee the data has left the
  disk's own write cache. Ordering is preserved and writes are direct. This is a
  platform limitation, documented rather than hidden behind a success return.
- **Journal replay is verified against one scenario**, and the v2.0 record format
  it acts on is reverse-engineered -- Microsoft has never documented it. Replay
  stays opt-in.
- **Compressed files cannot be created**, only written to if Windows made them.
  That path is also the one part of the write path Windows has not checked.
- **arm64 only.** No Intel build.
- No format or repair tools in the app yet.

### Under the hood

`ctest` went from 4 targets to 15, roughly 2,700 checks, written mostly against
code that had already shipped without tests. They found 14 defects, all fixed.
Everything runs twice, with and without UndefinedBehaviorSanitizer, plus 265
fixture checks against ntfsprogs as an independent oracle with a real structural
`fsck` on every write, and 51 unit tests for the app.

`LICENSE` is present for the first time. The driver is GPL-2.0, inherited from
the Linux source it derives from rather than chosen.
