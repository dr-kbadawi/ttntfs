# `$LogFile` — format, replay algorithm, verification status

Module: `core/logfile/` (libc only). API: `core/logfile/ntfs_logfile.h`.
Analyzer: `ntfslog`. Tests: `core/logfile/tests/`. Status: `docs/progress/logfile.md`.

This document describes the on-disk format **as this module implements it** and
the replay algorithm **as coded**, marks every item as verified or inferred, and
ends with the capture list the integrator runs on the physical Windows PC. Until
those captures exist, replay is a dry-run-only facility: nothing in this module
has yet touched a `$LogFile` written by Windows.

Reference used as a map (never as truth): Paragon's `fs/ntfs3/fslog.c` (Linux
v7.1, GPL-2.0). Where this module deliberately differs from fslog.c it is said so.

## 1. Build, run, test

```
cmake -S core/logfile -B build-logfile && cmake --build build-logfile
ctest --test-dir build-logfile            # logfile_unit (ASan+UBSan), logfile_images
./build-logfile/ntfslog [-v] [-x] [-n MAX] [--no-plan] [--apply] [-c CLUSTER] [-r RECSIZE] <image|dump>
```

`ntfslog` accepts an NTFS **volume image** (partition, boot sector at offset 0) or a
**raw `$LogFile` dump** (first bytes are a restart page or all 0xff; geometry then
comes from `-c`/`-r`, default 4096/1024). Without `--apply` it never writes. With
`--apply` it applies the plan to the image and writes clean restart pages.

`logfile_images` runs `ntfslog` over `${NTFS_IMAGES}` (default
`tools/images`, override with `-DNTFS_IMAGES=<dir>`) and requires every image to
report `Clean for read-write mount: yes`. All mkntfs fixtures have an all-0xff
`$LogFile` (state EMPTY); the initialized cases live in `test_logfile`.

## 2. Format as implemented

All integers little-endian. Offsets in hex. Every structure below is declared in
`logfile_layout.h`.

### 2.1 Geometry and LSNs

* `$LogFile` is MFT record 2, unnamed `$DATA`, non-resident. Only the first 4 GiB
  are addressable (`orig_size = min(size, 4G)`); the usable size `l_size` is the
  restart area's `file_size` rounded down to a page.
* `file_data_bits = 64 - seq_number_bits`; the restart area's `seq_number_bits`
  must equal `67 - bits(file_size)` (fslog.c check, enforced).
* `lsn -> file offset`: `(lsn << seq_number_bits) >> (seq_number_bits - 3)` (an lsn
  is an 8-byte-granular offset plus a sequence number in the high bits).
* `offset -> lsn`: `(vbo >> 3) | (seq << file_data_bits)`.
* Page size: `log_page_size` must equal `system_page_size` (refused otherwise,
  `-ENOTSUP`); ≤ 64 KiB. Every page and MFT record uses 512-byte update sequence
  fixups regardless of the physical sector size.
* First record page: `4 * page_size` for v1.x, `0x22 * page_size` for v2.0.
  Pages before it: 0 and 1 are the two restart pages; 2 and 3 (v1) or 0x02–0x11
  and 0x12–0x21 (v2) are tail-copy pages.

### 2.2 Restart page (`RSTR`, or `CHKD` when written by chkdsk)

| off | field |
|---|---|
| 00 | magic `RSTR` / `CHKD` |
| 04/06 | usa offset / count (count must be `1 + page/512`; a `CHKD` page may have none) |
| 08 | `chkdsk_lsn` (must be 0 on `RSTR`) |
| 10 | `system_page_size` |
| 14 | `log_page_size` |
| 18 | `restart_area_offset` (8-aligned, after the usa) |
| 1a/1c | `minor_ver` / `major_ver` |

Selection between the two pages: both are parsed; the one with the higher
`current_lsn` (or `chkdsk_lsn`) wins; a `CHKD` page in slot 0 with an `RSTR` in
slot 1 means an interrupted chkdsk → state `CHKDSK`, replay refused.

### 2.3 Restart area (at `restart_area_offset`)

| off | field |
|---|---|
| 00 | `current_lsn` — last lsn the LFS flushed the area for |
| 08 | `log_clients` (we require the NTFS client at index 0) |
| 0a/0c | `client_free_list` / `client_in_use_list` (`0xffff` = none). In-use list empty ⇒ log closed |
| 0e | `flags`: bit 1 `VOLUME_IS_CLEAN`, bit 0 `SINGLE_PAGE_IO` |
| 10 | `seq_number_bits` |
| 14 | `restart_area_length`; 16 `client_array_offset` (0x30 on Win2k, 0x40 on XP+) |
| 18 | `file_size` |
| 20 | `last_lsn_data_length` (client data length of the record at `current_lsn`) |
| 24 | `log_record_header_length` (0x30) |
| 26 | `log_page_data_offset` (0x40 for 4 KiB pages) |
| 28 | `restart_log_open_count` |

Client record (0xa0 bytes, one per client): `oldest_lsn`@00, `client_restart_lsn`@08
(the NTFS checkpoint), prev/next client @10/12, `seq_number`@14, name length @1c,
UTF-16 name @20 (`"NTFS"`).

**State decision** (`ntfs_logfile_is_clean`, same as the Linux drivers): EMPTY (both
pages 0xff), CLOSED (no client in use) or `VOLUME_IS_CLEAN` ⇒ clean, mount rw
without replay. Otherwise DIRTY.

> The three are **alternatives**. Requiring CLOSED *and* the flag looks like the
> safer reading and is wrong: XP and later leave the log open across a clean
> shutdown, so a healthy modern volume is CLOSED=false and the flag is the only
> discriminator. `ntfs_glue_logfile_clean()` in `core/vfs/super_glue.c` made
> exactly that mistake and denied write access to every cleanly dismounted
> Windows volume while this module reported the same journal clean (fixed
> 6835a53). Any second implementation of this decision must match this one. CORRUPT (no usable page) and UNSUPPORTED
(version) are never clean. A dirty volume must not be mounted rw without replay
and must never be "fixed" by resetting the log (PORTING.md §6).

### 2.4 Record page (`RCRD`)

| off | field |
|---|---|
| 08 | `last_lsn`: lsn of the last record **header** on the page. **v1 tail copy: the file offset of the copied page instead** |
| 10 | `flags`: bit 0 `LOG_RECORD_END` (a record ends on this page) |
| 14/16 | `page_count` / `page_position` of a multi-page I/O transfer |
| 18 | `next_record_offset` (== page size when the page is full / the record continues) |
| 20 | `last_end_lsn`: lsn of the last record that **ends** on the page |
| 28 | usa (v1.1) |
| 3c | `file_off` (v2.0 only): 0 on in-place pages, copied page's offset on tail copies |

Records start at `log_page_data_offset` (0x40) and are 8-aligned. A record whose
client data does not fit continues at `data_off` of the next page (flag
`MULTI_PAGE` in the LFS header), wrapping from `l_size` to the first record page
with the sequence number incremented.

### 2.5 LFS record header (0x30 bytes)

`this_lsn`@00, `client_prev_lsn`@08, `client_undo_next_lsn`@10, `client_data_len`@18,
client seq/idx @1c/1e, `record_type`@20 (1 client record, 2 client restart =
checkpoint), `transaction_id`@24 (byte offset of the entry in the transaction
table), `flags`@28.

Reader rules (`logfile_records.c`): the record's page must be `RCRD`, its
`last_lsn >= this_lsn`, a continuation page must carry `LOG_RECORD_END` with
`last_end_lsn >= this_lsn`; `client_data_len` is bounded by what fits between the
record and `last_lsn`'s end. Next record = `this_lsn`'s end, skipping to the next
page's `data_off` when fewer than a header's bytes remain.

### 2.6 NTFS client record (0x20 bytes + page LCNs + redo/undo data)

| off | field |
|---|---|
| 00/02 | `redo_op` / `undo_op` (§2.9) |
| 04/06 | `redo_offset` / `redo_length` (from the start of this header) |
| 08/0a | `undo_offset` / `undo_length` |
| 0c | `target_attr`: byte offset of the open attribute entry |
| 0e | `lcns_to_follow` |
| 10 | `record_offset`: byte offset inside the MFT record / index block |
| 12 | `attribute_offset`: offset inside the attribute / entry |
| 14 | `cluster_block_offset` in 512-byte units |
| 18 | `target_vcn` |
| 20 | `page_lcns[lcns_to_follow]` (u64 each; 0 = cluster since freed) |

Byte address of the target inside its attribute: `vbo = target_vcn * cluster_size +
cluster_block_offset * 512`; for MFT ops the record number is `vbo / record_size`.

### 2.7 Checkpoint (`NTFS_RESTART`, record type 2, at `client_restart_lsn`)

`major_ver`@00 (0 or 1), `minor_ver`@04, `start_of_checkpoint`@08, then lsn/length
pairs of the four table dumps: open attribute table @10/@30, attribute names
@18/@34, dirty page table @20/@38, transaction table @28/@3c. Each dump is a
client record with redo op `*TableDump` whose redo data is the table.

`major_ver` picks the open-attribute entry layout: v0 = 0x2c bytes
(`file_ref`@08, `open_record_lsn`@10, `dirty_pages`@18, `type`@1c, `name_len`@20,
`bytes_per_index`@28) and a v0 dirty-page entry with an extra `target_attr`
pointer field; v1 = 0x28 bytes (`bytes_per_index`@04, `type`@08,
`dirty_pages`@0c, `file_ref`@10, `open_record_lsn`@18). v0 dirty-page entries are
converted to the v1 layout in place (fslog.c does the same).

### 2.8 Restart tables (0x18-byte header + `entry_size × total` entries)

`entry_size`@00, `used`@02, `total`@04, `free_goal`@0c, `first_free`@10,
`last_free`@14. An entry whose first u32 is `0xffffffff` is allocated; otherwise it
holds the next free index. Entries are addressed by byte offset (that is what
`transaction_id`/`target_attr` hold).

* Transaction entry (0x28): `state`@04 (1 active, 2 prepared, 3 committed),
  `first_lsn`@08, `prev_lsn`@10, `undo_next_lsn`@18, undo records/bytes @20/@24.
* Dirty page entry (0x20 + 8 × `lcns_follow`): `target_attr`@04, `transfer_len`@08,
  `lcns_follow`@0c, `vcn`@10, `oldest_lsn`@18, `page_lcns[]`@20.
* Attribute names blob: `(entry_offset u16, name_bytes u16, UTF-16 name)*`,
  terminated by a zero entry.

### 2.9 Operations (redo/undo op codes)

| code | op | handler |
|---|---|---|
| 00 | Noop | skip |
| 01 | CompensationLogRecord | skip (adjusts `undo_next` in analysis) |
| 02 | InitializeFileRecordSegment | MFT: copy `dlen` bytes at `record_offset` |
| 03 | DeallocateFileRecordSegment | MFT: clear IN_USE, bump sequence |
| 04 | WriteEndOfFileRecordSegment | MFT: replace from an attribute boundary, set `bytes_in_use` |
| 05 / 06 | CreateAttribute / DeleteAttribute | MFT: insert / remove at an attribute boundary, link count for indexed resident attrs |
| 07 | UpdateResidentValue | MFT: in place when redo/undo lengths match, else resize the attribute |
| 08 | UpdateNonresidentValue | cluster: copy `dlen` at `record_offset`; INDX blocks are re-protected |
| 09 | UpdateMappingPairs | MFT: splice mapping pairs, recompute `highest_vcn` |
| 0a | DeleteDirtyClusters | analysis: zero matching `page_lcns` |
| 0b | SetNewAttributeSizes | MFT: alloc/data/valid (+ total when the attribute has the field) |
| 0c / 0d / 11 / 13 / 21 | Add/DeleteIndexEntryRoot, SetIndexEntryVcnRoot, UpdateFileNameRoot, UpdateRecordDataRoot | MFT: `$INDEX_ROOT` entry ops |
| 0e / 0f / 10 / 12 / 14 / 22 | Add/DeleteIndexEntryAllocation, WriteEndOfIndexBuffer, SetIndexEntryVcnAllocation, UpdateFileNameAllocation, UpdateRecordDataAllocation | cluster: INDX block ops (deprotect, validate, apply, stamp lsn, re-protect) |
| 15 / 16 | Set/ClearBitsInNonresidentBitMap | cluster: `{bitmap_off u32, bits u32}` |
| 17 | HotFix | analysis: replace a dirty page LCN |
| 18 | EndTopLevelAction | analysis: `undo_next` |
| 19 / 1a / 1b | Prepare/Commit/ForgetTransaction | analysis: transaction state / free |
| 1c | OpenNonresidentAttribute | analysis: allocate open-attr entry; name in the undo data |
| 1d / 1e / 1f / 20 | table dumps | checkpoint load |
| 23 / 24 | UpdateRelativeDataInIndex(2) | **no handler: replay refused** |
| 25 | ZeroEndOfFileRecord | MFT: zero `dlen` bytes at `record_offset` |

Every handler validates the target first (`check_file_record`, attribute boundary
checks, index header/entry walks, INDX fixups) and refuses (`-EINVAL`,
`needs_chkdsk`) on any inconsistency. fslog.c skips such records and marks the
volume dirty; we abort so the volume is left exactly as found for chkdsk.

## 3. Algorithm as implemented

1. **Open** (`logfile_open.c`): read both restart pages, validate header and
   area, pick the current one, derive geometry, classify the state (§2.3).
2. **Tail scan** (`lfs_tail_scan`, fslog.c `last_log_lsn()`): load the tail-copy
   pages; walk forward from the page after `current_lsn`'s record, requiring each
   page to carry the expected sequence number and to fit the multi-page transfer
   bookkeeping (`page_count`/`page_position`). A tail copy of the page under
   examination replaces it when the on-disk page is unreadable or the copy ends
   with a later lsn ("override", written back by `mark_clean`). The scan extends
   `last_lsn` to the last record end seen and fixes `next_page`.
   **H4**: after the scan stops at page S, the page following S's transfer must
   not carry a sequence number that could only have been written after S; if it
   does the tail is corrupt and the log is refused.
3. **Checkpoint** (`lfs_load_checkpoint`): read the NTFS_RESTART record at
   `client_restart_lsn`, then the three tables and the names blob from their dump
   records; validate table headers; convert v0 layouts.
4. **Analysis pass**: walk every record after `start_of_checkpoint`. Maintain
   the transaction table (`prev_lsn`/`undo_next_lsn`, states, Forget frees), the
   dirty page table (one entry per `(target_attr, page-aligned vcn)`, `page_lcns`
   filled from each record, `oldest_lsn` = first record touching it), the open
   attribute table (`OpenNonresidentAttribute`) and names; apply
   `DeleteDirtyClusters` and `HotFix`. `redo_lsn` = min over dirty page
   `oldest_lsn` and transaction `first_lsn`.
5. **Dirty-page preparation**: for every dirty page LCN, override the attribute's
   run list for that vcn (this is what the logged LCNs are for: the owning record
   may not have been flushed yet). **Never for `$MFT:$DATA`** (see H1) and never
   for the first four records of `$MFTMirr`.
6. **Redo pass** from `redo_lsn`: for each client record with `lcns_to_follow`
   whose dirty page exists and whose `oldest_lsn <= lsn`: resolve the attribute
   (base record + `$ATTRIBUTE_LIST` extents, through the overlay), shorten the
   redo data by clusters deleted since, then `do_action(redo)`. Targets already
   carrying `lsn >= record lsn` (MFT record `lsn`@08, INDX block `lsn`@08) are
   **skipped**, not re-applied; skips are reported in the plan and not counted
   as redone.
7. **Undo pass**: for every transaction still ACTIVE, follow `undo_next_lsn`
   links and `do_action(undo)` each record whose undo op is not a no-op.
8. **H3** aliasing check: no dirty overlay cluster may lie inside `$MFT:$DATA`'s
   runs (NTFS logs MFT changes as record ops, never as cluster writes).
9. **Flush** (real run only, and only if every step succeeded): MFT records
   (protected, and copied to `$MFTMirr` if it holds them: the first four, or a
   cluster's worth when that is more), then clusters coalesced into runs, then
   `sync()`. A dry run stops here and returns the plan.
10. **`mark_clean`**: write superseding tail copies back in place, then both
    restart pages as version **1.1**, log closed, `VOLUME_IS_CLEAN`,
    `open_count + 1`, `current_lsn = last_lsn`. This is what fslog.c writes
    (`major_ver = 1`) and, we believe, what Windows 8+ itself does at clean
    dismount (it upgrades a log to 2.0 at mount and downgrades to 1.1 at
    dismount unless `NtfsDisableLfsDowngrade` is set). Unverified, see §7.

Nothing is written before step 9. Any `-EINVAL` sets `needs_chkdsk`; the mount
path must then mount read-only and say so.

## 4. Coherence rules and the refusal policy

The module refuses (rather than skips) whenever the log and the volume disagree.
The rules beyond per-op validation:

* **H1** — an MFT op must target the open attribute for `$MFT:$DATA` (record 0,
  type 0x80, unnamed), and every non-zero `page_lcns[i]` must equal what
  `$MFT`'s own mapping pairs (record 0 and its extents, as already modified by
  earlier records of this replay) give for `target_vcn + i`. Rationale: MFT
  records are written **by number** through the apply vtable (fslog.c likewise
  reads them via `mi_get(rno)` and ignores the logged LCN), so the volume's
  mapping is what will be used; a log that places `$MFT` elsewhere would write
  through the wrong mapping. Also: an MFT op whose `target_vcn` is outside
  `$MFT`'s run list is refused (`$MFT` never shrinks; in a coherent log the
  `UpdateMappingPairs` that grew it precedes the first use of the new page and is
  applied first, invalidating and reloading the run list).
* **H2** — `InitializeFileRecordSegment` is skipped only when a *valid* `FILE`
  record already carries a later lsn; an unreadable, BAAD or zeroed target is
  initialized.
* **H3** — no cluster written by replay may lie inside `$MFT`.
* **H4** — torn-transfer check in the tail scan.

**Why the six original test failures happened** (fixed this session; details in the
commit `f5ba6ba`):

1. H1 was a tautology. Dirty-page preparation overrode `$MFT`'s run list with the
   logged LCN, then H1 compared the logged LCN with the (overridden) run list. A
   record claiming `$MFT` vcn 10 lives at cluster 27 when record 0 says 26 was
   accepted and applied (`test_logfile.c` "wrong logged lcn" case). Fix: `$MFT:$DATA`
   never takes overrides; H1 checks against the mapping pairs, all `lcns_to_follow`
   entries.
2. Skipped records were counted as redone. `do_action` returned 0 both for
   "applied" and "already at or past lsn", so the idempotence test saw
   `records_redone == 2` on a second replay although the plan said SKIPPED. Fix:
   `LFS_SKIPPED` result, counts only applied records.
3. The "unreadable logged lcn" test was wrong. It corrupted **record 6's run
   list**, not the logged LCN; the logged LCN (cluster 40) was valid, and the
   dirty page table is *defined* to take precedence over the run list (the file's
   record may not have been flushed when power was lost — the very case replay
   exists for; fslog.c `run_add_entry` does the same for every attribute). Refusing
   there would break file extension recovery. The test now corrupts the logged LCN
   (read fails, `-EIO`, nothing written) and a second case asserts that a stale
   run list is overridden by the logged LCN.

## 5. Verified vs inferred

| item | status |
|---|---|
| Restart page / area / client record layout, state decision | layout matches the in-tree Linux 7.1 `core/ntfs/logfile.h` and ntfsprogs (v1.1 definitions, three independent sources); run on real data only for the EMPTY case (`tools/images`). An initialized restart page from Windows (capture E1) is still needed |
| Record page header, LFS record header, multi-page/wrap rules | **inferred** from fslog.c + ntfs docs; exercised only by synthetic logs |
| v1 tail copies (pages 2/3, file offset in `last_lsn`) | inferred (fslog.c); synthetic |
| v2.0: first page 0x22, 16+16 tail slots, `file_off`@3c, `data_off` 0x40 | **inferred from fslog.c only**; `test_v2_log` pins the guess, proves nothing about Windows |
| v2.0 multi-page tail transfers | simplified vs fslog.c (page-by-page through `file_off`) — inferred |
| NTFS client record header, op codes | inferred (fslog.c, Linux `logfile.h`) |
| Checkpoint v0/v1 layouts, table formats | inferred (fslog.c) |
| Per-op redo/undo payload layouts (`SetNewAttributeSizes`, bitmap range, index entry ops) | inferred (fslog.c) |
| `lcns_to_follow > 1` per record (512-byte clusters, 4 KiB pages) | inferred; the 512-byte-cluster capture is the test |
| `mark_clean` writing 1.1 pages accepted by Windows/chkdsk | inferred (fslog.c does it; Windows downgrade behaviour from public knowledge) |
| H1–H4 never firing on a coherent Windows log | **unknown** until captures |
| `UpdateRelativeDataInIndex(2)` | not implemented: refused |
| `$ATTRIBUTE_LIST` extents for open attributes | implemented, untested on real data |

## 5.2 v2.0: verified against real bytes and three implementations (2026-09-15)

Our v2.0 layout was recorded as "inferred from fslog.c only". **It is now
verified**, by decoding `tools/phase4-capture/captures/base-cap1-19045.logfile`
-- a genuine Windows 10 19045 v2.0 journal -- and cross-checking three
independent implementations that agree:

| | ours | ntfs3 `fslog.c` | ntfs-3g `ntfsrecover` | dfir_ntfs |
|---|---|---|---|---|
| special area | 2 restart + 32 fast | `0x22 * page_size` | `BASEBLKS2 34` | `start_page = 34` |
| circular area starts | page 0x22 | same | same | same |
| fast-page target offset | **+0x3c** | `// 0x3c: used when major >= 2` | -- | `get_file_offset_2x()` byte 60 |

The bytes confirm it: fast pages carry a real target at +0x3c, pages already at
their target carry 0, and page 18 is byte-identical to the page 0x22 it names.
**ntfs-3g's own header is wrong here** -- it unions the v2.0 file offset with
`last_lsn` at +0x08. Do not follow it.

Also found in the same capture: a leftover v1.1 tail copy (file offset carried
in the LSN field, the 1.1 convention) sitting beside v2.0 pages. That stick has
lived as both versions, which is direct evidence of Windows' documented
downgrade-to-1.1-on-clean-dismount and upgrade-on-mount cycle.

### Phase 4 scenarios A, C and D all reproduce Windows (2026-09-17)

Three real Windows 10 crash captures, each replayed by us and by Windows from
the same journal, then compared.

| | A: file create | C: directory index | D: file extension |
|---|---|---|---|
| records | 5 | 448 | **1113** |
| redone / undone | 6 / 0 | 161 / 0 | **832 / 2** |
| operation types | 3 | 10 | 8 |
| what it exercises | MFT record init, `$I30` | `AddIndexEntryAllocation`, `DeleteIndexEntryAllocation`, index block splits | `UpdateMappingPairs` x276, `SetNewAttributeSizes` x278, `$Bitmap` |
| result vs Windows | identical | identical | identical |

**D is the strongest of the three.** `D.bin` came out at exactly 18,481,152
bytes on both sides, its MFT record differing in **4 bytes** -- the `$LogFile`
stamp and the two update-sequence fixup slots, neither of which two correct
writers can agree on. The runlist, the one thing this scenario exists to test,
is byte-identical: 276 `UpdateMappingPairs` records reconstructing which clusters
the file occupies, reproduced exactly.

Across the volume, **241 of 256 MFT records are identical or differ only in
fixups**. The 15 with real differences carry the same signature every time: the
`$LogFile` LSN at +0x08 and timestamps. That is Windows mounting and browsing the
volume after replaying, which we do not do.

Our replay also **fixed** a cluster-bitmap inconsistency that the crash left
behind (`Inode(6:80)`), which was present in the image before either side
replayed.

**One residual difference that is not a difference.** Both sides finish with
`ntfsck` reporting `Inode(135): Allocated size is different with
IDX/$FN(1048576), MFT/$DATA(18546688)` -- `D.bin`'s directory index entry still
carrying its pre-extension size. Byte-for-byte the same complaint from both. The
journal contains **no `UpdateFileNameAllocation` records at all**, so neither
implementation could have replayed that update; NTFS refreshes an index entry's
cached size lazily. Windows leaves it stale too.

**Still unrun:** B (hibernation / Fast Startup) and E (baselines). B is the case
`ntfsrecover` refuses by default as dangerous, because part of the state never
reaches the disk at all.

### B2: Fast Startup leaves removable volumes dirty (2026-09-17)

**This is the most user-facing result in phase 4.** Fast Startup is enabled by
default on Windows, so what it does to an attached USB stick affects ordinary
users, not just crash cases.

Procedure: write one file to the stick, then `shutdown /s /hybrid /t 0`, and pull
the stick once the PC is off. The result:

    State: DIRTY (replay required)
    restart area: current_lsn 0x1f04943  in_use 0  flags 0x0000
    Checkpoint tables: 0 transaction(s), 0 dirty page(s), 3 open attribute(s)
    Tables after analysis: 0 transaction(s), 4 dirty page(s), 3 open attribute(s)
    Replay would redo 0 and undo 0 of 15 records, rolling back 0 transactions

So a hybrid shutdown **does not dismount removable volumes**. The log is left
open (`client_in_use = 0`) with `RESTART_VOLUME_IS_CLEAN` clear, which is dirty
by the rule we and ntfs-3g both apply, so we mount read-only.

**And yet there is nothing to replay.** The file written before the shutdown is
present and readable, the transaction table is empty, and the analysis finds zero
redo and zero undo operations across all 15 records. The volume is intact; only
the log's bookkeeping was left open.

Consequences worth being explicit about:

* **Any Windows user who shuts down with a stick attached gets this.** Not a
  crash, not an unsafe removal -- the default shutdown path. Our read-only mount
  is correct by the rule and unhelpful in effect.
* It explains the very first capture in this project, where a stick that had been
  "safely removed" came back with an open v2.0 log. The removal policy was never
  the cause; leaving the log open is simply what Windows does when it does not
  dismount.
* **The existing Replay Journal button already handles it**: replaying zero
  records and then marking the log clean is exactly the right operation, and it
  is the same two-page write we now perform on every read-write mount.

What is *not* established: whether mounting read-write automatically in this case
would be safe. The analysis reporting "nothing to replay" is a claim by our own
code, and scenario C showed that claim can be wrong in ways only real hardware
reveals. ntfs3 does use an empty transaction table as its signal; we do not, yet.

### D on 512-byte clusters: multi-cluster records work (2026-09-17)

The last untested geometry, and the one that mattered: at 512 bytes per cluster a
journal record can describe **more clusters than fit in one**
(`lcns_to_follow > 1`), which no 4 KiB capture ever produced.

It took four attempts to catch. Three yanks were too early and left a journal
with nothing in it; the fourth, with 5-8 seconds of copying before the pull,
landed. The stick's controller also failed to enumerate twice along the way,
reading `0xff` across the whole device until power-cycled.

| | D at 4 KiB | **D at 512 B** |
|---|---:|---:|
| records analysed | 1113 | **26,543** |
| redone / undone | 832 / 2 | **29,557 / 3** |
| `UpdateMappingPairs` | 276 | **6,634** |
| clusters per dirty page | 1 | **8** |

**Our replay matches Windows.** `D.bin` is 80,617,472 bytes on both sides, and
its MFT record differs in **5 bytes**: the `$LogFile` LSN, the update sequence
number, and the two fixup slots -- every one of them a per-write value that two
correct implementations cannot agree on. Across the volume, 221 of 256 records
are byte-identical and 24 more differ only in fixups; the 11 with real
differences all carry the same LSN-and-timestamp signature of Windows mounting
the volume after replaying.

Our replay also **fixed the cluster-bitmap inconsistency** the crash had left,
exactly as it did at 4 KiB, and the residual `ntfsck` complaint is the same one
Windows leaves: `D.bin`'s index entry still carrying its pre-extension size,
because the journal holds no `UpdateFileNameAllocation` records for either side
to replay.

That says nothing about `$MFTMirr`. At this cluster size the replay wrote only
half of each copy it put there: finding 37, fixed 2026-12-25.

**A correction worth keeping.** While this volume was attached, the extension
read the device continuously -- 124,000 reads in 30 seconds -- and I called it a
spin and said the test had found a mount bug. It had not. The reads continued
*with nothing mounted at all*, which rules out mount logic; it was Disk
Arbitration re-probing a volume it could not mount. Offline, the same image
mounts in **172 reads** and correctly returns `-EROFS`. Check whether anything
is actually mounted before calling sustained I/O a hang.

### B1: hibernation leaves the log open, same as Fast Startup (2026-09-17)

A 300 MB copy started and `shutdown /h` issued a second later. The copy won:
`B1.bin` is the full 314,572,800 bytes on the stick, so the write had completed
before the machine hibernated and **the intended test -- writes stranded in the
hibernation image -- did not happen.**

What it does show, and it is consistent with B2: hibernation leaves the journal
**open and v2.0**, with essentially nothing in it. Three records, all
bookkeeping (`OpenAttributeTableDump`, `AttributeNamesDump`, `ForgetTransaction`),
zero redo, zero undo, zero dirty pages, and **one transaction to roll back**.

So both non-dismounting shutdown paths -- hybrid (B2) and hibernate (B1) -- leave
a removable volume looking dirty while being intact. B1 differs only in carrying
one open transaction, which is why `journalPendingOps` is 1 rather than 0: the
app offers **Replay Journal** with its warning rather than **Close Journal**.
That is the right call, because rolling back a transaction is a write, however
small.

**Attempted twice, missed twice.** The second run used a 1 GB copy with
`shutdown /h` issued a second behind it, and `B1.bin` still arrived at the full
1,073,741,824 bytes. Windows appears to **complete or flush a pending file write
before hibernating** rather than snapshotting mid-write, which would make the
stranded-writes case much harder to produce than this plan assumed.

Not pursued further. The expected finding is already well established: part of
that state lives in Windows' RAM and is recoverable only by the same Windows,
which is why `ntfsrecover` refuses the case outright and why this driver warns.

**A hardware lesson from the attempt, worth not re-learning.** After the second
yank the stick enumerated on macOS as a 1.7 GB device with *no partition table*,
and `dd` read **all-`0xff` at every offset across the entire device** -- sector 0,
1 MB, 100, 400, 800, 1200, 1600. That reads as conclusively erased and it was
wrong. Windows then opened the same stick and all its files normally, and after a
safe removal it came back to macOS with its partition table, its volume, and
every file intact.

The controller had failed to initialise after the power cut and was reporting
erased flash for every read; a power cycle cleared it. **A device can present as
entirely blank and be perfectly healthy**, so an all-`0xff` read is not evidence
of data loss and must never be treated as licence to reformat or rewrite
anything.

### E1: what a clean Windows dismount writes, compared with ours (2026-09-17)

Files created on Windows and the stick **safely removed** -- no crash. The
journal comes back:

    Restart page 0: RSTR v1.1 ... [current]
    Restart page 1: RSTR v1.1
    State: CLEAN

So Windows does downgrade the log to **v1.1 on a clean dismount**, which this
project had asserted from Suhanov's write-up without ever observing it. Every
clean journal we had seen before got that way through `chkdsk` or our own
`mark_clean`; this is the first from a plain safe removal.

**And it validates what we now write on every read-write mount.** Comparing
Windows' restart area with the one `ntfs_logfile_mark_clean()` produces:

| field | Windows | ours |
|---|---|---|
| `log_clients` | 1 | 1 |
| `client_free` / `client_in_use` | 0 / 0xffff | 0 / 0xffff |
| `flags` | 2 (`VOLUME_IS_CLEAN`) | 2 |
| `seq_number_bits` | 44 | 44 |
| `restart_area_length` | 224 | 224 |
| `client_array_offset` | 64 | 64 |
| `file_size` | 5816320 | 5816320 |
| `last_lsn_data_len` | 0 | 0 |
| `record_header_length` | 48 | 48 |
| `log_page_data_offset` | 64 | 64 |
| client record: `oldest_lsn`, `client_restart_lsn` | 0, 0 | 0, 0 |
| client record: prev/next, seq, name | 0xffff/0xffff, 1, "NTFS" | identical |

**Every structural field matches.** The only difference is `current_lsn`
(30426133 vs 25194731), which records where in the log the write happened and
cannot match between two independent writers.

That matters because this driver now writes these restart pages on every
read-write mount of a real volume. They are byte-for-byte what Windows writes,
apart from the one field that is a position rather than a property.

### E3: chkdsk judges a volume only we recovered (2026-09-17)

Every other comparison had Windows replay the journal alongside us, which leaves
open the possibility that Windows quietly corrected something as it went. E3
removes that: scenario C's dirty image was replayed **by us**, written back to
the stick, and handed to Windows with the journal already clean. Windows never
saw the journal.

    Stage 2: Examining file name linkage ...
      288 index entries processed.
    Index verification completed.
      0 unindexed files scanned.
      0 unindexed files recovered to lost and found.
    Windows has scanned the file system and found no problems.
    No further action is required.

No orphans, no bad file records, no repairs -- on a directory index that only
our code rebuilt, from 50 pending operations across a block that had never been
written to disk. Windows' own accounting (`13400 KB in 99 files`) matches what
our replay produced, counted independently of our tools.

This is the strongest single result in phase 4: not "we agree with Windows", but
"Windows accepts what we produced on its own terms".

### A journal with no restart page is regenerable, not dirty (2026-09-15)

A Windows Recovery volume arrived with its two restart pages `0xff` since 2022
and 1113 record pages behind them. We called it CORRUPT and mounted read-only.

**Windows disagrees, and it was right.** Attaching the same disk to Windows --
no drive letter, no Explorer, just plugged in -- produced two fresh **v1.1**
restart pages, left every record page in place, and mounted read-write. It did
not erase the log, did not replay it, and did not repair the volume: a
pre-existing `$FILE_NAME`/`$DATA` size mismatch on inode 41
(`ses-usb-installer.log`) survived the round trip untouched, and `ntfsck`
reports it identically before and after.

That separates two things we had conflated. **Journal state and structural
consistency are different questions.** A missing header is a two-page fix.
A structural inconsistency needs `chkdsk`, and neither Windows nor we detect it
from the journal.

So `ntfs_glue_logfile_clean()` now treats "no usable restart page" as clean, and
`ntfs_logfile_mark_clean()` regenerates the header. On the real volume: **2
writes, 8 KiB**, producing restart pages byte-comparable to Windows' own (v1.1,
CLEAN, same geometry), with the volume then mounting read-write.

**The trap, which caught us twice:**

* `ntfs_check_logfile()` returns plain `false` for a missing header **and** for a
  perfectly good v2.0 header it does not understand. Treating those alike mounted
  a genuinely dirty v2.0 volume read-write during development. The decision now
  asks `ntfs_logfile_state_device()`, a parser that knows v2.0, and only
  `NTFS_LOG_CORRUPT` is treated as regenerable.
* Clearing `NV_Errors` afterwards to undo upstream's flag swallowed a real
  `$MFTMirr` read failure, which `test_faults` caught. The fix is instead not to
  set the flag for a logfile failure at all (`PORT:` comment in
  `core/ntfs/super.c`); the mount is still read-only there, and the glue --
  which can tell the cases apart -- makes the read-write decision.

`test_mount.c: test_headerless_is_not_dirty` pins both directions. Note it needs
**record pages behind the erased header**: the first version omitted them, the
log read as EMPTY, and the test passed with the fix reverted.

### Cross-checked against ntfsrecover (2026-09-15)

`ntfsrecover` is the only other userspace v2.0 replay engine, so it was run as
an oracle over `base-cap1-19045.logfile` -- on a copy, in `-n` mode, never the
original. It accepts a bare journal ("Assuming a log file copy").

**First, it refuses v2.0 by default**, which is the posture the research
described:

    ** Fast restart mode detected, data could be lost
       Use option --kill-fast-restart to bypass

**Where it agrees with us, and it is the part that matters most:**

    restart 0   latest 0x...b04408   synced 0x...b00000
    restart 1   latest 0x...b04631   synced 0x...b0443d
    * Using newer restart page, syncing from 0xb0443d, dirty

It picks **restart page 1**, the same one `ntfslog` marks `[current]`, reaches
the same sync point `0xb0443d`, and calls the volume **dirty**. Two independent
implementations, same verdict. This also independently refutes the research
claim that page 0 was the one to read.

**Where it fails and we do not:**

    ** Bad record size 8406108 in block 3 offset 0x148
    ** Bad record size 2099292 in block 4 offset 0x148
    * No block found overlapping on block 18, 19, 23, 35, 40

It cannot walk the v2.0 tail-copy chain. The cause is in its own header,
`include/logfile.h`, `RECORD_PAGE_HEADER`:

```c
union {
        leLSN last_lsn;
        sle64 file_offset;
} __attribute__((__packed__)) copy;      /* at +0x08 */
```

It reads the fast-page target offset from a union at **+0x08**, which is the
v1.1 convention. In v2.0 that field lives at **+0x3c**. Reading the wrong offset
is exactly why it finds no overlapping blocks: block 18 really does name block
34 at +0x3c, and the two are byte-identical. Our reader applies that override
and reports `1 tail-copy override(s)`; ntfsrecover misses all of them. Its
author's own TODO concedes the gap: *"Currently this is not checked for logfile
version 2.x which use a different layout of temporary blocks."*

**What this does and does not establish.** It confirms our **page-level v2.0
layout** a third time, now against a live disagreement where the bytes decide in
our favour. It says nothing about our **record interpretation** -- the redo/undo
semantics -- because ntfsrecover cannot get far enough into this journal to be
compared there. That remains the open part of phase 4, and no oracle for it
exists: ntfs3 is the only other implementation and its replay is called
inoperative by the author of the driver we port.

### A better reference than fslog.c, and we already have it

`ntfs-3g`'s `ntfsrecover.c` + `playlog.c` (Jean-Pierre André, v2.0 support since
2017) is an independent GPL replay engine with ~30 redo and ~32 undo actions and
**actual explanatory comments**, where fslog.c has one v2.0 comment in 5,408
lines. Two independent reverse engineerings reaching the same layout is much
stronger than one. Use it as a cross-check oracle.

### What ntfs-3g actually does, as opposed to what §5.1 says

§5.1 is right that `ntfs_is_logfile_clean()` is our rule. It is not the whole
gate. `libntfs-3g/volume.c` then rejects **every** v2.0 restart page
unconditionally, after and independent of the clean test -- verified in the
local source at line 1060:

```c
if (rp && rp->major_ver == const_cpu_to_le16(2) && rp->minor_ver == const_cpu_to_le16(0)) {
        ntfs_log_error("Metadata kept in Windows cache, refused to mount.\n");
        err = EPERM;
}
```

and `EPERM` overrides the default `recover`. **ntfs-3g never mounts a Windows 8+
dirty volume read-write at all.** We match its stated rule while being more
permissive than its behaviour. That is a deliberate choice and should stay one.

### Wiping the log is the riskiest way to clean it, and we have the incident to prove it

`ntfs_empty_logfile()` (inherited from upstream, and what ntfs-3g's `recover`
does too) starts at VCN 0 and walks forward writing `0xff` over **every** page.
On a 64 MiB journal that is 16,384 pages, and the **first** two it destroys are
the restart pages -- the only structures that make the log replayable.

On 2026-09-13 our extension crashed part-way through exactly that loop. The
volume was left with restart pages erased, 152 pages torn to `BAAD`, and 16,220
intact `RCRD` pages: a journal full of recoverable work and no way to reach it.
Mounting it, our own driver then correctly refused to write, and the user's disk
sat read-only for a day. (Memory note `incident-2026-09-13-journal-damage`.)

**Replay-then-mark-clean has a far smaller exposure window.** ntfs3 and
`ntfsrecover` both replay and then rewrite the two restart pages as version 1.1
with `RESTART_VOLUME_IS_CLEAN` -- two pages, written **last**. Same end state for
a clean volume, 8,000x fewer writes, and if it is interrupted the log is still
parseable, so the next attempt or Windows can finish the job.

**Changed 2026-09-15.** `ntfs_glue_make_rw()` now calls
`ntfs_logfile_mark_clean_device()` first and falls back to the erase only when
that returns `-ENOTSUP`, i.e. on a log too damaged to rewrite its restart pages.

Measured on a real Windows volume, mounting read-write and changing nothing
else:

| | writes | bytes |
|---|---|---|
| before (erase every page) | 1420 | 5680 KiB |
| after (two restart pages) | **2** | **8 KiB** |

That stick carries a 5.5 MiB journal; a 500 GB disk carries 64 MiB, so the same
mount was 16384 writes. Afterwards `ntfslog` reports `State: CLEAN`,
`oldest_lsn == current_lsn`, `restart_lsn 0`, "nothing to replay", and `ntfsck`
calls the volume clean.

A journal that is genuinely corrupt is refused a read-write mount by the clean
rule before any of this runs, verified by zeroing both restart pages of a test
image: the mount returns `-EROFS` and nothing is erased. So the fallback is for
the narrow case of a log that passes the clean rule and still cannot be opened.

**Verified on Windows 10 (19045), 2026-09-15.** A stick mounted read-write by
this driver -- journal retired with two restart pages, files written, unmounted
-- was taken to Windows. The file opened normally, `chkdsk /f` reported **no
problems**, and back on the Mac a 4 MiB payload still hashed identically
(`ea0009565cd6...`). So Windows does accept a marked-clean log with stale record
pages behind it; this is no longer inferred.

Windows rewrote the two restart pages itself on mount, differing from ours in
**38 of 8192 bytes** -- LSN and open-count bookkeeping -- and kept them v1.1 with
`RESTART_VOLUME_IS_CLEAN`. That is Windows adopting our format rather than
correcting it.

Two loose ends from that round trip, neither explained and neither harmful:

* The volume did not appear on the **first** plug-in and did on the second.
  **Repeated under identical conditions and it did not recur** -- same driver,
  same two-page retirement, same clean unmount, and the drive appeared first
  time. So it is not a deterministic consequence of how we leave a volume, which
  is what would have made it ours. One non-reproduction is not proof of absence,
  though: it is 1 failure in 2 trials, and the honest reading is "intermittent,
  cause unknown, most likely USB enumeration". The same stick shows the same
  class of flakiness on the Mac side, where a mount sometimes needs two attempts
  or is grabbed by Apple's driver first. Worth noting again if it recurs.
* `chkdsk` reported a climbing count of "reparse records processed" -- 0, then 2,
  then 3 across three runs on the same stick. **Explained, and not ours.** That
  stage is named *"Reparse point and Object ID verification"* and counts both.
  On this volume `$Extend\$Reparse` holds **0** entries and `$Extend\$ObjId`
  holds exactly **3**, matching the reported number; a scan of all 256 in-use MFT
  records found no `$REPARSE_POINT` attribute anywhere.

  Windows assigns object IDs lazily when it touches a file, which is why the
  count rose after each Windows visit rather than after each of our write
  sessions. Our create path never writes one. Our delete path does call
  `ntfs_delete_object_id_index()`, which is the half that matters: if Windows
  assigns an object ID and we later delete that file, the index entry is
  cleaned up.

  Recorded because three chkdsk logs with a climbing "reparse" count look
  alarming and are not. If you need to check this again: `$ObjId` is MFT record
  25 and `$Reparse` is record 26; both keep their index in `$INDEX_ROOT` while
  small, so the entry count can be read straight out of the MFT.

### If we replay, write the log back as 1.1 and clean

ntfs3 and `ntfsrecover` converged independently on this: set `major_ver = 1`,
`minor_ver = 1`, `RESTART_VOLUME_IS_CLEAN`, client off the in-use list. It is
also what Windows itself does on a clean dismount. `ntfs_logfile_mark_clean()`
already writes 1.1; this confirms that was right.

### Do not treat ntfs3 as a correct oracle

Its `do_action()` implements 23 of 37 opcodes; the rest hit `default:
WARN_ON(1)` and are **silently skipped**, including `DeleteDirtyClusters`,
`HotFix` and `UpdateRelativeDataInIndex`/`2`. In five years there has been one
functional replay fix against a flood of fuzzer hardening. And Namjae Jeon --
author of the driver this project ports -- states publicly and unrebutted that
ntfs3's replay "in our testing did not function correctly", tabling it as
**Inoperative**.

### A correction, recorded because it nearly changed our behaviour

The research that produced this section also claimed our clean rule returns a
false "dirty" on that capture, on the grounds that its dirty-page and
transaction tables are empty -- and recommended adopting ntfs3's criterion
instead. **That was wrong**: it decoded restart page 0 (`current_lsn 0xb04408`),
which is superseded by page 1 (`0xb04631`). The current page's checkpoint has
**3 dirty pages**, and the analysis pass finds **1 transaction**. By ntfs3's own
criterion this volume needs replay too. Both rules agree; our refusal was right.

Always decode the restart page with the higher `current_lsn`. `ntfslog -v`
marks it `[current]`.

## 5.1 The clean rule, checked against a shipping implementation (2026-09-14)

Our rule was verified against ntfsprogs-plus (the ntfs-3g fork maintained
alongside the ntfs3 kernel driver), reading its source rather than its docs:
`libntfs/logfile.c`, `ntfs_is_logfile_clean()`.

```c
if (ra->client_in_use_list != LOGFILE_NO_CLIENT &&
        !(ra->flags & RESTART_VOLUME_IS_CLEAN))
        return FALSE;           /* unclean */
return TRUE;
```

That is `clean = closed || flagged-clean` -- **identical to ours** since 6835a53,
and it confirms the AND/OR fix was right rather than merely plausible. Its
version gate accepts **1.1 and 2.0** and nothing else, which our own module also
does.

Two consequences worth stating:

* A volume we call unclean is one that **every non-Windows implementation calls
  unclean**. When a Windows 10 stick came back from a *safe removal* with a v2.0
  log, open and unflagged, and we refused it read-write, Linux would have refused
  it too. If that were the ordinary outcome of safely removing a disk, ntfs-3g
  would be unusable on Linux, which it demonstrably is not -- so that state is
  not what a normal dismount produces. The prime suspect is the non-default
  "Better performance" removal policy, which is what the stick was set to.
* **The vendored Linux 7.1 driver is behind here.** `core/ntfs/logfile.c`
  accepts only 1.1 and logs "LogFile version 2.0 is not supported"; ntfsprogs-plus
  accepts 2.0. Our mount decision does not depend on it, because
  `ntfs_glue_logfile_clean()` reads the restart area itself and `core/logfile`
  handles 2.0, but the vendored path is noisier and more limited than the
  ecosystem's.

## 6. Supported versions

| `$LogFile` version | open | analyze | replay | `mark_clean` |
|---|---|---|---|---|
| 1.0 (Win2k) | yes | yes | yes (same as 1.1) | writes 1.1 |
| 1.1 (XP … 7, and 8+ after clean dismount) | yes | yes | yes | writes 1.1 |
| 2.0 (8/10/11 while mounted, i.e. every dirty volume from a modern PC) | yes | yes | yes, layout inferred | writes 1.1 |
| ≥ 2.1, ≥ 3 | `NTFS_LOG_UNSUPPORTED`, never clean | — | refused | — |
| `CHKD` restart page | reported `CHKDSK` | — | refused ("let Windows finish") | — |

## 6.1 Read-only analysis on a real volume

`ntfs_logfile_analyse(struct ntfs_bdev *, struct ntfs_logfile_analysis *)`
(core/logfile/logfile_analyse.c) runs the analysis, redo and undo passes with
`dry_run`, so every write goes to the in-memory overlay and nothing reaches the
disk. It works on a device rather than a mounted volume, reusing the same
geometry parser the tools use for images (`ntfs_image_open_io`), and needs only
read access. The extension runs it whenever a volume mounts read-only because
its journal is unclean, and publishes the one-sentence result through
`mount-status.json`, so the app can say what a replay *would* do while replay
itself stays refused.

This is the honest answer to "let the user replay at their own risk": the risk
is not that replay fails, it is that an inferred v2.0 layout silently
restructures a filesystem. Reading cannot do that, and what it reports is the
evidence section 7 asks for.

First real-volume result (2026-09-13, a Windows recovery partition on a USB
disk): `state = no usable restart page, version 0.0`. Not a v2.0 log at all —
the restart pages are unusable, so there is nothing to replay and nothing to
learn from it. The same code reports `empty (never written)` on the clean
fixtures, matching `ntfslog`, so the bridge itself is sound.

## 6.2 Replay on the user's instruction

`ntfs_logfile_replay_device()` (core/logfile/logfile_repair.c) replays the
journal onto the volume and marks it clean, so a volume Windows left dirty can
then mount read-write. It is reached only through `NTFS_MOUNT_REPLAY_JOURNAL`,
which the extension sets only from a one-shot, per-device request the user made
in the app behind a confirmation that says what is being risked.

It runs on the raw device **before** the volume is mounted. Replaying under a
live mount would write MFT records and clusters behind this driver's own
caches, which is a second and entirely avoidable way to corrupt a filesystem.

Refusals, each leaving the volume byte-for-byte unchanged (verified 2026-09-13
against fixtures): a read-only device (`-EROFS`); a journal already clean (no
work); a version other than 1.0, 1.1 or 2.0 (`-ENOTSUP`); a dry run that errors
or reports `needs_chkdsk` (`-EINVAL`) — the engine must account for every record
before it may write one.

**What is still unverified is the thing that matters.** The apply path is
exercised only by the synthetic logs in `tests/`; no journal Windows wrote has
ever been through it, and section 5 shows how much of the record-level layout is
inferred for v1.1 as well as v2.0 — including whether the coherence checks
H1–H4 would wrongly refuse a sound Windows log, or stay quiet on a bad one. A
wrong layout does not fail cleanly here: it restructures metadata, and the
damage may surface much later. Section 7's captures are what would change that.
The feature exists because the user asked for it knowingly; the dry run in
section 6.1 remains the answer for anyone who has not.

## 7. Capture list for the Windows PC

Goal: real dirty logs (1.1 and 2.0), plus Windows' own replay result as ground
truth, so the inferred rows of §5 become verified and the phase-4 criterion
("volumes left dirty mount rw and `chkdsk` agrees") can be measured.

### 7.1 Ground rules

* Use small USB sticks (2–8 GB) so whole-partition images are practical. Format
  on the PC: `format E: /fs:ntfs /q /v:CAP1` (4 KiB clusters) and a second stick
  `format F: /fs:ntfs /q /a:512 /v:CAP512` (512-byte clusters → several LCNs per
  log record). Note the Windows build: `ver` and `winver`.
* Windows keeps removable drives on the "Quick removal" policy (write-through, log
  usually clean within a second). For every dirty scenario first switch the stick
  to **Better performance**: Device Manager → Disk drives → the stick → Policies →
  "Better performance", untick "Turn off Windows write-cache buffer flushing" only
  if it is ticked. Re-plug after changing.
* **A dirty capture must be imaged on the Mac before Windows sees the stick
  again.** Windows replays (and cleans) the log at mount; that includes autoplay
  after a reboot. Pull the stick, walk to the Mac, image, *then* return it to
  Windows for the ground-truth image.
* Name captures `<scenario>-<stick>-<winbuild>-{dirty,replayed}.img` and keep the
  console transcript with each.

### 7.2 Imaging on the Mac (all captures)

```
diskutil list                              # find the stick, e.g. disk4, partition disk4s1
diskutil unmountDisk /dev/disk4            # macOS auto-mounts NTFS read-only; unmount anyway
sudo dd if=/dev/rdisk4s1 of=A-cap1-dirty.img bs=1m status=progress
tools/.local/bin/ntfscat  -i 2 -a 0x80 A-cap1-dirty.img > A-cap1-dirty.logfile   # raw $LogFile
tools/.local/bin/ntfsdump_logfile A-cap1-dirty.img > A-cap1-dirty.ntfsprogs.txt  # v1.1 interpretation (may reject 2.0)
./build-logfile/ntfslog -v A-cap1-dirty.img > A-cap1-dirty.ntfslog.txt           # ours: state, tail scan, records, dry-run plan
```

`ntfscat -i 2 -a 0x80` works on the device node too (`/dev/rdisk4s1`) if the
image is not wanted. Never run `ntfslog --apply` on the original image; copy it.

### 7.3 Ground truth on Windows (after the Mac image exists)

Plug the same stick back into the PC, wait 10 s for the mount (Windows replays),
then in an elevated prompt:

```
chkdsk E:                      >> A-cap1-replayed.chkdsk.txt   (read-only check; must be clean)
fsutil dirty query E:          >> A-cap1-replayed.txt
fsutil fsinfo ntfsinfo E:      >> A-cap1-replayed.txt
dir /s E:\                     >> A-cap1-replayed.txt
```

Safely remove, image again on the Mac as `A-cap1-replayed.img`. This image is
the reference our replay must reproduce. Dumping `$LogFile` on Windows itself
is only meaningful *after* replay; for that, an elevated PowerShell can read the
raw partition (`[IO.File]::Open('\\.\E:', 'Open', 'Read', 'ReadWrite')`) or simply
take the Mac image — the pre-replay state can only be captured off-Windows.

### 7.4 Scenarios

**A — file created, then power cut** (transactions: MFT record init, `$I30`
index entry, `$Bitmap`/`$MFT` bitmap bits)
1. Better-performance policy on; stick empty.
2. `cmd`: `echo hello > E:\A.txt & mkdir E:\Adir & echo x > E:\Adir\inner.txt`
3. Within 1–2 s: pull the stick (for an internal SATA disk: pull the PC's power
   plug — the truest version; a stick is the practical one).
4. Image on the Mac (§7.2). Expect `State: DIRTY`, version 2.0.
5. Ground truth (§7.3).

**B — hibernation / Fast Startup with pending writes**
* B1 (hibernate): start `copy C:\path\200MB.bin E:\B1.bin` in one window and
  within a second run `shutdown /h` in another (or press the Hibernate menu
  item). Once the PC is off, pull the stick; image on the Mac. Hibernation does
  not dismount volumes: the log should be open with the copy's transactions.
* B2 (Fast Startup): enable Fast Startup (Control Panel → Power Options →
  "Choose what the power buttons do"), write `echo fs > E:\B2.txt`, then
  `shutdown /s /hybrid /t 0`. Pull the stick when the PC is off; image. This
  tells us whether Windows leaves removable volumes dirty on a hybrid shutdown
  (internal volumes are known to be left dirty; removable ones may be flushed).
  Either result is useful; record which.
* Ground truth for both: boot the PC **without** the stick first (so the
  hibernated session does not resume with it attached), then §7.3.

**C — pending directory index update** (`$INDEX_ALLOCATION` ops, index block
split, `WriteEndOfIndexBuffer`)
1. `mkdir E:\idx` and `for /L %i in (1,1,80) do @echo x > E:\idx\a-deliberately-long-file-name-to-fill-index-blocks-%i.txt`
   (the index leaves `$INDEX_ROOT` and gets several INDX blocks). Safely remove
   and re-plug so this part is clean.
2. `del E:\idx\a-deliberately-long-file-name-to-fill-index-blocks-7.txt & echo y > E:\idx\zz-new-entry.txt & ren E:\idx\a-deliberately-long-file-name-to-fill-index-blocks-40.txt renamed.txt`
3. Pull immediately; image; ground truth.

**D — large file extension** (`UpdateMappingPairs`, `SetNewAttributeSizes`,
`SetBitsInNonresidentBitMap` on `$Bitmap`; possibly `$MFT` growth)
1. `fsutil file createnew E:\D.bin 1048576`, safely remove, re-plug.
2. `type C:\path\300MB.bin >> E:\D.bin` (appends, i.e. extends the existing
   attribute) — pull the stick 2–3 s into the copy.
3. Image; ground truth. Also run D on the 512-byte-cluster stick (`lcns_to_follow > 1`).

**E — baselines**
* E1: same operations as A, then "Safely remove" → image → `ntfslog` must say
  CLEAN and show version 1.1 (confirms the downgrade-at-dismount belief and gives
  a real, initialized 1.1 restart page to compare `mark_clean`'s output against).
* E2: the replayed images from §7.3 are the ground truth for every scenario.
* E3 (chkdsk verdict on *our* replay): `cp A-cap1-dirty.img work.img &&
  ./build-logfile/ntfslog --apply work.img`, write `work.img` to a stick
  (`sudo dd if=work.img of=/dev/rdisk4s1 bs=1m`), plug into Windows, `chkdsk E: /f`
  must find nothing, and `dir /s` must match E2's listing. Then compare the
  metadata: `tools/.local/bin/ntfscmp work.img A-cap1-replayed.img` and
  `cmp` of the `$MFT` runs (`ntfscat -i 0 -a 0x80` of both).

### 7.5 What each capture settles

| capture | settles |
|---|---|
| any dirty image | v2.0 restart page/area, first record page, `data_off`, real record headers, real op mix, whether H1–H4 fire on a coherent log |
| A | MFT init + `$I30` root/allocation ops + bitmap ops end to end |
| B1/B2 | whether replay is even needed for the Fast Startup story on removable media |
| C | INDX block ops, fixups, block validation |
| D, D-512 | mapping-pairs/size ops, `DeleteDirtyClusters`, multiple LCNs per record |
| E1 | 1.1 initialized restart pages from a modern Windows; `mark_clean` parity |
| E3 | the phase-4 criterion: chkdsk agrees with our replay |

## 8. Integration notes for `core/vfs/`

At mount: `ntfs_logfile_open` with `io` over MFT record 2's `$DATA` runs and the
volume geometry → `is_clean` → if not, `ntfs_logfile_replay(dry_run=true)`; on
`0` and `!needs_chkdsk`, `replay(dry_run=false)` then `mark_clean`; on any error
mount read-only and surface `ntfs_logfile_last_error`. The `apply` vtable must
read/write MFT records **by number through the volume's own `$MFT` mapping** and
clusters by LCN; buffers are raw on-disk bytes (fixups are handled inside the
module). Until §7's captures pass, keep replay behind a flag and default to the
read-only-with-explanation behaviour from PORTING.md §6.
