# Known defects

Two ledgers, two numbering schemes, because they need different actions:

* **U1-U44** are bugs in the vendored Linux 7.1 `fs/ntfs` source. They are worth
  reporting upstream once reduced to kernel reproducers, unless mainline has
  already fixed them, and each is worked around or fixed here behind a `PORT:`
  comment marking the divergence. U24 was reserved and never used.
* **5-67** are defects in this port, its ABI or its tooling, found mostly by the
  test suites written on 2026-09-14. The sequence starts at 5 because these two
  lists were one list until the upstream table grew past four rows; the numbers
  are referenced from commit messages and test comments, so they stay as they
  are. 31 and 35 were reserved and never used.

Every open finding is pinned by a test that fails when the behaviour changes, so
fixing one means updating the test that documents it. Findings 46, 49, 51, 57
and 65 are not: they are recorded here with what is needed to reproduce them.

## Upstream: Linux 7.1 `fs/ntfs`

| # | Where | Symptom | Ours |
|---|---|---|---|
| U1 | `ntfs_mark_quotas_out_of_date` (`quota.c`) | Looks up `$Quota` under the `$I30` index and reads the key as data | Skipped on our mount path |
| U2 | `ntfs_attr_rm` (`attrib.c`) | Returns the freed-cluster count instead of 0 on success, so callers treating nonzero as error fail | Result normalised at the call site |
| U3 | `ntfs_attr_set_initialized_size` on an attribute inode | Maps a stale copy of the MFT record | Re-map after the call |
| U4 | Attribute `pwrite` over a hole | Leaves dirty folios over the hole, later written as data | Zero/invalidate around direct spans |
| U5 | `ntfs_compress_write` (`compress.c`) | Expands the attribute on `pos + count > allocated_size`, never on `> data_size`, so a write into the 64 KiB allocation rounding past EOF writes the block to disk and leaves `i_size` unchanged. The data is unreachable. | Condition changed to `data_size`, under `mrec_lock` as the uncompressed path does. `PORT:` comment at the divergence. |
| U6 | same | `initialized_size` is never advanced on the compressed path, so everything past the old EOF reads back as zeroes though the data is correct on disk. | Advanced to the end of what was written, once the loop completes, so a failure still leaves a size to roll back to. |
| U7 | `ntfs_write_cb` (`compress.c`) | The `allzeroes` shortcut returns before the punch-hole call, so writing zeroes over a block that holds data leaves the old contents. | `cb_is_allocated()` walks the run list: hole-blocks keep the fast path, allocated blocks punch. An unmappable run list counts as allocated, because a needless punch wastes a write while a skipped one loses data. |
| U8 | `NTFS_B_TO_SECTOR()` and `ntfs_bytes_to_sector()` (`ntfs.h`) | Shift by `sb->s_blocksize_bits`. Both results only ever reach `bio->bi_iter.bi_sector`, which the block layer defines in **512-byte units** whatever the device's logical block size is. `parse_ntfs_boot_sector()` raises `s_blocksize` to `vol->sector_size`, so on a volume whose sector size is not 512 the writer shifts by more than the reader and every metadata bio lands at `offset / (s_blocksize / 512)` -- one eighth of its intended place on 4Kn, straight over `$MFT` records 0-5. Upstream contradicts itself two functions later: `ntfs_write_mft_block()` compares `bio_end_sector(bio) >> (cluster_size_bits - 9)` against an LCN, which is only right in 512-byte units. | Both shift by `SECTOR_SHIFT`. `PORT:` comments. |
| U9 | `ntfs_sync_mft_mirror()` (`mft.c`) | Builds the mirror offset from the record's offset *inside its folio* and drops `folio->index` entirely. Invisible while several records share a page, which is every volume with 1024-byte MFT records; on 4Kn, `mkntfs` makes 4096-byte records, one per page, so the in-folio offset is 0 for all of them and every mirror copy is written onto slot 0. | Offset includes `(u64)folio->index << PAGE_SHIFT`. `PORT:` comment. |
| U10 | `ntfs_enlarge_attribute()` (`inode.c`) | Drops the error from `ntfs_attr_truncate()` and returns -1. `ntfs_ib_write()` passes that on verbatim, so when a directory's `$INDEX_ALLOCATION` cannot grow on a full volume, `create()`, `mkdir()` and `link()` fail with EPERM. Nothing is logged above debug level. | Backport of upstream 5cd6692db272 (mainline, 2026-10-20), identical apart from a `PORT:` comment. Finding 26. |
| U11 | `ntfs_mft_data_extend_allocation_nolock()`, `ntfs_mft_record_alloc()` and `ntfs_mft_bitmap_extend_allocation_nolock()` (`mft.c`) | When there is no cluster left for `$MFT` or its bitmap to grow into, the code reports it through `ntfs_error()`, whose errors=remount-ro handling sets the whole volume read-only. That create gets ENOSPC and every write after it EROFS, unlinks included. On a disk full of data, the first few names in a new folder are enough. Still in mainline as of 8d7fe988 (2026-11). | -ENOSPC is returned without `ntfs_error()`; any other error still goes through it. The failing allocations change nothing themselves, and `ntfs_mft_record_alloc()` clears the record's bit again. A `$MFT` bitmap that was extended earlier in the same call stays extended, which is valid on disk. A side effect: reaching the 2^32-record limit no longer sets the volume read-only either. The `ntfs_mft_bitmap_extend_allocation_nolock()` site has no test, because reaching it needs `$MFT` to outgrow its first bitmap cluster (32768 records) when no cluster is free. `PORT:` comments. Finding 26. |
| U12 | `__ntfs_create()` (`namei.c`) | When a create fails after the new file's EAs are written -- on a full disk, when the folder's index cannot grow -- the error path frees the MFT record but leaves the attribute inodes the create opened in the inode cache. Each holds a reference on the file's inode, so `discard_new_inode()` does not evict it. When the record is next given to a file, that file's EA writes find the cached attribute inodes (`ntfs_test_inode()` matches them by record number, type and name) and go into the dead inode, and the next writeback writes the dead inode's freed copy of the record over the new file's. The new name then points at a record not in use: the file is gone. Same code in mainline as of 68271fbe7d14 (2026-11-14); not reproduced on a Linux kernel. | The error path evicts the record's attribute inodes before freeing it, as `ntfs_delete()` does when a file's last name goes. `PORT:` comment. Finding 27. |
| U13 | `ntfs_cluster_alloc()` (`lcnalloc.c`) | When the clusters at the caller's hint do not satisfy a request, the search moves to the zone position but keeps its pass, its zone end and its `has_guess` state. It tries the one cluster there as if it were the hint, skips the rest of the bitmap page when that cluster is in use, then shrinks the MFT zone to nothing and fails with -ENOSPC while clusters are free. A hint at or past the end of the volume is enough: the next extension of an attribute whose last run ends on the last cluster gets one. A 2 MB volume whose root was filled with empty names stopped after 846 names with 70 of its 511 clusters free (as EPERM on `main`, which lacks U10's fix). | Backport of upstream 18d4d2a3ce75 (mainline, 2026-10-20), identical apart from a `PORT:` comment. The same volume now takes 1076 names. `test_alloc`: `test_names_wall`, cases C and D. |
| U14 | `ntfs_cluster_alloc()` (`lcnalloc.c`) | A contiguous request whose run reaches the end of a bitmap page or of a zone carries on wherever the scan goes next: the zone position after a hint, the page after a full one, pass 2, or the new end of a shrunk MFT zone. The first free cluster there starts a second run, and the caller, which asked for contiguous clusters, uses the first run alone. Upstream reported that `fallocate()` of 20 clusters over a hole then read back a deleted file's data in 16 of them. | Backport of upstream b05a67615b98 and of the contiguous half of 18d4d2a3ce75, identical apart from `PORT:` comments. A contiguous request can now come back short, and `ntfs_attr_map_cluster()`'s callers ask again for the rest. `test_alloc`: cases A and B, and the guard `test_fallocate_hole_zeroes`. |
| U15 | `ntfs_cluster_alloc()` (`lcnalloc.c`) and `ntfs_mapping_pairs_decompress()` (`runlist.c`) | `vol->lcn_empty_bits_per_page` is sized from `nr_clusters` at mount, but the allocator bounds its scan by `$Bitmap`'s size, and the mount refuses only a `$Bitmap` that is too short. On an image whose `$Bitmap` covers more clusters than the volume has, a hint in the gap reads past the array: `fallocate()` far into a sparse file extrapolates one. And the run-list decoder accepted an LCN at or past the end of the volume. Measured: a write through such a run returned 4096 and overwrote the backup boot sector. | Backport of upstream 19cac7902a8a (mainline, 2026-08-19, Cc stable), identical apart from `PORT:` comments. `test_alloc`: `test_run_past_volume_end` and `test_bitmap_longer_than_volume`, each failing without its own half of the fix. The second catches the out-of-bounds read with a guard page, because ASan does not run on this platform. |
| U16 | `ntfs_cluster_free_from_rl_nolock()` (`lcnalloc.c`) | When clearing a run's bits failed, its length was still added to the free-cluster count, unless that failure was the first or came after -ENOMEM. A second run failing with the same errno was counted. Measured with `$Bitmap` unreadable, as on a failing disk: freeing two runs of 4 clusters moved the count from 0 to 4, with no bit cleared. The count then stays wrong until the next mount, and the allocator's free-space gate trusts it. | Backport of upstream be9e89ccb8e5 (mainline, 2026-08-26), identical apart from a `PORT:` comment. `test_alloc`: `test_free_with_unreadable_bitmap`. |
| U17 | `__ntfs_cluster_free()` (`lcnalloc.c`) | When freeing fails partway and the rollback fails too, the rollback returns a negative errno, and `ntfs_dec_free_clusters()` subtracts it: the count grows by the errno's value, on a volume that is already failing. | Backport of upstream 5f2a22b36fe3 (mainline, 2026-08-26), identical apart from a `PORT:` comment. No test reaches it. The rollback re-sets only bits the forward pass has just cleared, in `$Bitmap` pages that pass has just read and dirtied, and the page cache never drops a dirty page itself (`__reclaim_from()`). The rollback fails only if the writer thread cleans that page and reclaim evicts it between two bitmap updates in one call, on a disk that then fails the read. That is a race, not a state a test can set up. |
| U18 | `ntfs_write_cb()` (`compress.c`) | Asks `ntfs_cluster_alloc()` for a compression block's clusters as one contiguous run and writes the whole block from `rlc->lcn`. A contiguous request comes back short when a cluster in use ends the longest free range the allocator found, and in two runs when that range reaches the end of a bitmap page or a zone. On fragmented free space the end of the block then goes onto clusters the file does not own. Measured: a block of random bytes rewritten where only 8-cluster gaps were free returned 65536, and after a remount it read back `-EILSEQ`, the file after the gap had lost its 8 clusters to the block's second half, and `ntfsck -n` was clean. Mainline still writes from `rlc->lcn`, though it now allocates and writes before it punches the old block. | The writer asks again for the clusters still missing and writes each run its own part of the block, looking the runs up in a run list of the block's own (in the attribute's run list before finding 32). `PORT:` comments. Finding 30. |
| U19 | `ntfs_mft_bitmap_find_and_alloc_free_rec_nolock()` (`mft.c`) | The search for a free MFT record takes the first zero bit in a byte without checking that it is below the end of `$MFT`. When `$MFT`'s allocation is not a multiple of eight records, the bitmap byte that holds its last records also holds zero bits for records past its end, and a search that reaches that byte returns one of them. `ntfs_mft_record_alloc()` then extends `$MFT` instead of wrapping round to the free records below where the search started. On a full volume the extension fails, so a create gets ENOSPC while MFT records are free. Already fixed in mainline: 6d8c197c9992 rewrote the search (`mft_bitmap_alloc_free_rec()`) to check the found bit against the end. | The same check in v7.1's function: a found bit at or past the end ends the pass, so the search wraps round. `PORT:` comment. Finding 28. |
| U20 | `ntfs_attr_map_cluster()` (`attrib.c`) | When `ntfs_attr_update_mapping_pairs()` fails after the allocator has succeeded and the new run is merged into the run list, `ntfs_cluster_free()` clears the run's bits in `$Bitmap` and leaves the run in the run list, which `__ntfs_cluster_free()` never changes. The file then maps clusters it no longer owns: they read back whatever is on the disk, and the next mapping-pairs update writes them into the attribute, over clusters another file can allocate. Without U14 a contiguous request can come back in two runs, and only the first was freed. Measured: a write into the hole of a file whose base record was full needed an attribute list, whose extent record could not be read; the write returned -EIO, and on the same mount the hole read back 4,096 bytes of a deleted file. `errors=remount-ro` had taken the volume read-only, so nothing reached the disk. | Backport of the `ntfs_attr_map_cluster()` part of upstream 91709ba5d6d7 (mainline, 2026-09-13): a copy of the run list from before the merge, restored once the clusters are freed, then the mapping pairs written again, with `NVolSetErrors()` when either step fails. The rest of that commit is not taken here: the run-list locking came with U30, and `ntfs_attr_update_mapping_pairs_locked()` differs from the plain one only for the `$ATTRIBUTE_LIST` inode, and the second update runs under the locks the callers hold for the first. `PORT:` the free covers everything the allocator returned, not only the run it reported, for 0.4.2's allocator without U14. `test_faults`: `test_failed_mapping_pairs_update` (2 failures without the fix). It reaches neither the `PORT:` part nor the second update: it allocates one cluster at a time, and its first update fails inside `ntfs_inode_add_attrlist()` before any mapping pairs are written. The review checked both with failure hooks in a scratch copy: freeing only the reported run of a two-run allocation leaked the second, and `ntfsck -n` found `$Bitmap` wrong. It closed finding 29's open item about this call. |
| U21 | `ntfs_write_cb()` and `ntfs_compress_write()` (`compress.c`) | Punches the old compression block's clusters out before it allocates the new ones, and gives nothing back when the allocation or the write fails, so a rewrite that fails loses the block it was rewriting. Measured on the `compressed-sparse` fixture filled to its last cluster: random bytes over a block that held 2 clusters of compressed text need 16 clusters. The rewrite returned `-ENOSPC`, and after a remount the block read back as 65,536 zeroes. `ntfsck -n` was clean. The failed write also left the block's pages uptodate with bytes that never reached the disk. A read on the same mount returned them, and the next write into the block put them on the disk. Mainline fixed both. | Mainline's order: the new clusters are allocated while the old block still holds its own, the block is written to them, and only then is the old block punched and the new runs merged in (in one mapping-pairs update since U22). Mainline's page handling: a failed write marks the block's pages not uptodate. `PORT:` comments. Finding 32. |
| U22 | `ntfs_write_cb()` (`compress.c`) | Takes the old compression block out and puts the new one in with two mapping-pairs updates: the punch's, then one after the new runs are merged in. A failure between the two leaves a hole in the run list where the block was. The block reads back as zeroes on the same mount, and the next write of the file's mapping pairs puts the hole on the disk; in this port, before finding 33, the sync at unmount was one, even after an error had taken the volume read-only. A punch whose update fails has already rewritten the compressed size. The punch of a block written with zeroes (U7) had the same single update. Measured with an update that could not get an extent record: block 1 of `text-1m.txt` read back as zeroes after a remount, and `random-1m.bin` kept a compressed size 64 KiB short of its runs, after a rewrite and after zeroes alike. `ntfsck -n` was clean every time. Same in v7.1, and in mainline, whose order finding 32 took. | One mapping-pairs update. The runs are swapped in memory, and if writing them fails, the run list is put back from a copy and the mapping pairs are written again, as mainline's `ntfs_attr_map_cluster()` does since 91709ba5d6d7. If that fails too, no clusters are freed. The old clusters are freed once the new runs are recorded. The U7 punch goes the same way. `PORT:` comments. Finding 32's last open path. |
| U23 | `ntfs_sync_fs()` (`super.c`) | Clears `VOLUME_IS_DIRTY` on every sync, whether or not `NVolErrors()` says the volume has errors. `ntfs_put_super()` leaves a volume with errors marked dirty so that chkdsk runs, but the sync that unmount runs before it, or any sync before that, has already marked it clean. Most `NVolSetErrors()` calls come with `ntfs_error()`, which takes the volume read-only, and then no sync runs (finding 33). Two leave the volume writable: the MFT allocator's, for a record that `$MFT`'s bitmap calls free but that is in use, which only warns ("Unmount and run chkdsk"), and `ntfs_write_mft_block()`'s, when `bio_add_folio()` fails or, with clusters smaller than a page, a run-list lookup does, which until U26 happened on healthy volumes. Measured on the first: the unmount logs "Leaving volume marked dirty" and the flag is clear in both copies. Mainline no longer clears the flag in a sync at all, and sets it there while `NVolErrors()` is set, unless the volume is hibernated. | With `NVolErrors()` set, the sync sets the flag; without, it clears it as before. The port has no `NVolHibernated()`: a hibernated volume stays read-only here, so no sync reaches it, and since finding 34 that holds after a failed discard of its hibernation image too. `PORT:` comment. `test_errors_rw_unmount` in `test_mount.c`. Finding 33. |
| U25 | `check_mft_mirror()` (`super.c`) | Compares every record `$MFTMirr` has room for with `$MFT`'s. The mirror is at least a cluster long, so with clusters above 4 KiB that is 8, 16, 32 or 64 records, but Windows 10 does not keep all of them current. On two disks Windows formatted with 64 KiB clusters (issue #20), the copy of record 24 was stale. The mount took that for damage ("$MFT and $MFTMirr record 24 do not match") and set the volume read-only for errors, while `chkdsk` reported no problem, so nothing cleared it. | Backport of upstream f8b648c1ace8 (mainline, 2026-11-21), identical apart from a `PORT:` comment: the whole mirror is still read, which maps its run list, but only records 0-15, the system files, are compared. ntfs-3g has done the same since 2017. Every record the mirror holds is still written. `test_stale_mirror_records` in `test_geometry.c`: a stale copy of record 16, 24 or 63 must not matter, with 32 and 64 KiB clusters, and one of record 3 or 15 must still refuse a read-write mount. Without the fix it fails 4 checks. No fixture showed the bug, because `mkntfs` and this driver keep the whole mirror current. Mounted by macOS, volumes with 32 and 64 KiB clusters and copies stale from record 24 on are read-only with 0.5.0 Beta 1, with the reporter's message, and read-write with this. One with a stale copy of record 3 stays read-only. Finding 37 is the replay's side of it. |
| U26 | `ntfs_write_mft_block()` (`mft.c`) | The loop over a folio's records tests the VCN of the record before against the end of `$MFT`'s allocation. With clusters smaller than a page, that end can fall inside a folio, and the loop goes on to the first record past it. The run-list lookup fails, and the function returns `-EIO`, drops the writes already queued for the folio and calls `NVolSetErrors()`, so a healthy volume counts as having errors. | Only records below the smaller of `$MFT`'s size and its allocation are written, the limit mainline has since it rewrote the function (1df655bcddc2, mainline, 2026-10-20). The rewrite needs several other changes and is not backported. `test_mft_ends_mid_page` in `test_geometry.c`. Finding 38. |
| U27 | `ntfs_rename()` (`namei.c`) | A rename onto an existing file deletes that file's name first, then links the moved file under it, then deletes the old name. The link needs space: for a while the moved file has two `$FILE_NAME`s, and the folder's index can need another block. When there is no space, the rename fails and the file it was to replace is gone. Measured on full 4 MB volumes: 5 of 1,068 replacements with an MFT record free, all of 440 with none. Mainline still works in this order (2026-12-24). | Ours: `ntfs_rename_over()` first does everything that needs space, in an order that can be undone. Then the folder's entry for the name is handed to the moved file where it is (`ntfs_index_replace_filename()`), which needs none. `test_full_volume_names` and `test_full_volume_many_names` in `test_faults.c`. Finding 39. |
| U28 | `ntfs_resident_attr_resize()` (`attrib.c`) | When an attribute has to grow in an MFT record that is full, a loop converts other attributes of the record to non-resident ones to make room. For any `$DATA` it opens the file's unnamed data, also when it has found a named stream, and converts it with the length of the stream. With 512-byte clusters and one of them free, a 594-byte file went into that one, by the length of its 60-byte attribute, and lost the rest. | The rule of upstream ea04295b4f1f (mainline, 2026-11-21): the file's unnamed data and the attribute being resized are not converted here. Upstream still converts named streams that nobody has open; the port converts none, and what grows can move to a record of its own. The rest of that commit is left out: it protects against a reader that holds a page lock while it waits for the record lock, which nothing in the port does (`core/vfs/aops.c`), and it converts nothing in a file that has been deleted while open. `test_full_volume_small_clusters` in `test_faults.c`. Finding 41. |
| U29 | `ntfs_write_mft_block()` (`mft.c`) | Takes a file's `extent_lock` while it holds a page of `$MFT`; `__ntfs_write_inode()` waits for the page with the lock held. Two threads that write files hang. | Backport of upstream 76bc14c7097f (mainline, 2026-06-05): writing `$MFT` leaves the second records of files alone, since `__ntfs_write_inode()` writes them. `test_threads.c`. Finding 47. |
| U30 | `ntfs_non_resident_attr_expand()`, `ntfs_non_resident_attr_shrink()` (`attrib.c`) | Replace the run list without its lock. A sync at that moment finds no cluster for a page, and the volume goes read-only. | Backport of upstream 768c6f5fab58 (growing; mainline, 2026-10-20) and of the part of 91709ba5d6d7 (shrinking; mainline, 2026-09-13) that U20 had left out. `PORT:` a page beyond the end of a file that was cut short in the meantime is not an error. `test_threads.c`. Finding 48. |
| U31 | `ntfs_ib_write()` (`index.c`) | Does not restore the block after writing it, and `ntfs_delete_object_id_index()` has it written twice. Entries of other files in `$ObjId` are damaged. | **Open.** Fixed upstream by 5b6eedd7cc29 (mainline, 2026-07-06). Finding 49. |
| U32 | `ntfs_attr_update_mapping_pairs()` (`attrib.c`) | When a file's record has no byte left for the next run of its mapping pairs, it builds them all the same. That fails, and the volume goes read-only. | **Open upstream** (2026-12-26). Ours: the extent gets a record with more room first, `ntfs_next_run_mp_size()`. `test_alloc.c`. Finding 50. |
| U33 | `__ntfs_link()` (`namei.c`) | A new name for a symbolic link has no reparse tag. | **Open.** Finding 51. |
| U34 | `__ntfs_rename()` (`namei.c`) | Locks the folder and then the file that is replaced; a write-back has the file and wants its folder. Both wait for good. It also waits, with its locks held, until nobody uses the attributes of the replaced file, and a sync does. | The order of upstream eb94f5a41a19 (mainline, 2026-06-30): the files first, then their folders, an inner folder before an outer one. `PORT:` the attributes are let go of after the locks, without waiting. `test_threads.c`. Finding 45. |
| U35 | `map_extent_mft_record()` (`mft.c`) | Drops the `extent_lock` to read a record, and goes on with the array of records that it had seen before. Another thread can have replaced it. Two threads that read the attributes of the same file for the first time crash the driver, in 8 of 8 runs of the test. | Backport of upstream c44ff2d3f478 and 3b4890b21999 (mainline, 2026-12-11 and 2026-12-12). `test_threads.c`. |
| U36 | `ntfs_test_inode()` (`inode.c`) | Does not match the inode of an attribute that is still being read, so each thread that asks for the attribute at that moment gets one of its own. | **Open upstream** (2026-12-26). Ours: it matches, and the second thread waits for the first. `ntfs_attr_iget()` and `ntfs_index_iget()` take an inode that could not be read out of the hash before they wake anybody, as upstream since 0c32a42fd96a (mainline, 2026-09-07). `test_threads.c`. Finding 56. |
| U37 | `ntfs_mapping_pairs_decompress()` (`runlist.c`), `ntfs_map_runlist_nolock()` (`attrib.c`) | Take a `highest_vcn` of zero for an attribute with a single extent. It is also what a first extent of one cluster has. The clusters after it are missing from the run list, and the file reads as zeros from there on. | **Open upstream** (2026-12-26). Ours: the clusters that the mapping pairs describe decide. `test_first_extent_of_one_cluster` in `test_alloc.c`. Finding 53. |
| U38 | `ntfs_read_locked_inode()` (`inode.c`) | Sets up an inode's locks and counters when it is in the hash already. The write-back of `$MFT` can find it there and use them first. | **Open upstream** (2026-12-26). Ours: they are set up before, in `ntfs_init_locked_inode()`. `test_threads.c`. Finding 55. |
| U39 | `ntfs_reparse_tag_dt_types()` (`reparse.c`), `ntfs_write_cb()` (`compress.c`) | The first reads a file's MFT record for the listing of its folder, the second changes one, and neither takes the `mrec_lock`. A record that is half changed looks damaged, and the volume goes read-only. | **Open upstream** (2026-12-26). Ours: the listing uses the tag that is in memory, and `ntfs_write_cb_swap()` takes the lock. `test_threads.c`. Finding 44. |
| U40 | `ntfs_file_fsync()` (`file.c`) | Writes a file's records and attributes, but not its attribute list, which says where they are. That is left to writeback. If the power goes before, the file cannot be opened. | **Open upstream** (2026-12-26, by reading). Ours: `__ntfs_write_inode()` writes the list along with the records. `test_crash.c`, `test_alloc.c`. Finding 60. |
| U41 | `ntfs_attr_record_rm()` (`attrib.c`) | When a file needs its attribute list no more, frees the list's clusters, and lets go of its inode last, leaving it in the hash. A sync can still have a hold of it. The next list of the file is then taken for the old one and never reaches the record, so the file cannot be opened again; and what a sync writes of the old one goes to clusters that have been given away. | **Open upstream** (2026-12-26, by reading). Ours: the inode leaves the hash and loses its pages before the clusters are freed. `test_alloc.c`. Finding 62. |
| U42 | `__ntfs_clear_inode()` (`inode.c`) | Frees the name of an attribute's inode while the inode is still in the hash. A task that looks for an attribute of the same file compares its name with freed memory. | **Open upstream** (2026-12-26, by reading). Ours: `ntfs_free_big_inode()` frees the name along with the inode. `test_alloc.c`. Finding 64. |
| U43 | `ntfs_index_lookup()` (`index.c`), `ntfs_read_locked_inode()` and `ntfs_read_locked_index_inode()` (`inode.c`), `__ntfs_create()` (`namei.c`) | When a cluster is larger than an index block, a folder numbers its index blocks in units of 512 bytes. These take the sector size as the unit. On a disk with 4096-byte sectors most names in a large folder cannot be found, and other systems cannot read the large folders that the driver makes. | Backport of upstream 15b7bc4067bf (mainline, 2026-10-20), which was checked with a volume from Windows. `test_geometry.c`. Finding 67. |
| U44 | `write_mft_record_nolock()`, `ntfs_write_mft_block()`, `ntfs_sync_mft_mirror()` (`mft.c`) | Write a single file record of 1,024 bytes also to a disk with 4096-byte sectors, which refuses that. | Fixed upstream by 4437d9d78718 and dfe7ed335b68 (mainline, 2026-10-20), not backported. Ours: `ntfs_bdev_write()` completes them to whole sectors. `test_geometry.c`. Finding 66. |

U13 and U14 were backported on 2026-11-24. What was measured here, beyond the
table:

* **U14 was produced in this port, but nothing read the old data.** 0.4.2's
  allocator answered upstream's `fallocate()` with 4 clusters at the end of the
  volume and 16 at the zone position, in one call. But 7.1's
  `ntfs_attr_fallocate()` zeroes every run `ntfs_attr_map_cluster()` maps,
  including the second one, which it is then told was already allocated.
  Mainline zeroes only the runs reported as new, and that is where upstream
  read the old data. The port's write path writes over every run it maps.
  `getattr()` takes its sizes from the mapping pairs, and the port never holds
  dirty clusters, so upstream's `statfs()` miscount cannot arise either. So
  `test_fallocate_hole_zeroes` passes on 0.4.2. It is a guard: with mainline's
  zeroing applied to 0.4.2 it fails, with 16 of 20 clusters reading back a
  deleted file's bytes; with 18d4d2a3ce75 as well, it passes.
* **Since fixed as U18 (finding 30): the compressed writer assumed a single
  full run.** `ntfs_write_cb()` (`compress.c`) asked for contiguous clusters
  with no hint, then wrote the whole compression block from `rlc->lcn`,
  whatever came back. A short run (possible in 7.1 too, when a cluster in use
  ends one) or, before U14, a split one put the end of the block on clusters
  the file does not own. Mainline's writer is the same. U14 turns the split
  case into a short one, so it did not fix this; U18 reproduced it, and the
  writer now asks again for what a block still lacks and writes each run its
  own part.
* **Still not fixed: `$MFT` cannot extend into the MFT zone from a hint past
  it.** With U13 the names test stops with one cluster free: LCN 3, the gap
  mkntfs leaves in front of `$MFT`, inside the MFT zone. The request that fails
  is `$MFT`'s own extension. Its hint (after its last run) lies past the MFT
  zone, so the search skips that zone (`done_zones |= 1`). An `MFT_ZONE`
  request never shrinks the zone either. 0.4.2 behaves the same at 4, 5 and
  6 MB. Upstream has the same code.

U5-U7 were confirmed present verbatim in `upstream/linux-v7.1/fs/ntfs/compress.c`: the only differences between it and `core/ntfs/compress.c` are folio and bio accessors. They are Linux bugs, not porting bugs.

Found 2026-09-12 by the vfs stream; verified by `tools/run-tests.sh write`.

## This port: found 2026-09-14 by the new test suites

In our own code, our ABI or our tooling rather than upstream.

| # | Where | Symptom | Status |
|---|---|---|---|
| 5 **FIXED** | `core/ntfs/time.h` `ntfs2utc()` | Any pre-1970 instant that is not on a whole second comes back **denormalised**: `div_s64_rem` truncates toward zero, so `tv_nsec` is negative. NTFS tick 1 reads back as `tv_sec = -11644473599, tv_nsec = -999999900`. The value is arithmetically right and round-trips, so nothing on disk is harmed, but `struct ntfs_timespec` goes straight out over the public ABI to FSKit, which will assume `0 <= nsec < 10^9`. Hits any file Windows stamped before 1970: restored archives, deliberately backdated files. | **FIXED** 2026-09-14. `core/ntfs/time.h` is byte-identical to upstream, and upstream is not wrong to leave it: in the kernel the value only ever goes back through `utc2ntfs()`, which is exact for either representation. It matters here only because we copy the struct into `struct ntfs_timespec` and hand it over the public ABI, so the fix is port-level and carries a `PORT:` comment. Borrows a second when the remainder is negative; round trip re-verified at the ticks either side of both the 1601 and 1970 epochs, where the sign flips. |
| 6 **FIXED** |`core/include/ntfscore.h` | The `ntfs_setxattr()` comment names `XATTR_CREATE` and `XATTR_REPLACE` and **defines neither**. The core is built against `platform/include/linux/xattr.h`, where they are 1 and 2; Darwin's `<sys/xattr.h>` uses **2 and 4** for the same names, and `fskit/Bridge/NTFSExtension-Bridging-Header.h` hardcodes `0x1`/`0x2` as a third copy. A caller who includes the system header and means CREATE passes 2, which the core reads as REPLACE and fails with `ENOATTR`; one who means REPLACE passes 4, which reads as no flags and silently creates. | **FIXED** 2026-09-14, and there were **five** copies, not three: the fifth was `tools/ntfscli/main.c`, which defined Darwin's 2/4 **and** included `<sys/xattr.h>`, so anyone adding a `--create` option would have reached for the obvious name and got a silent REPLACE. FSKit's own `FSSetXattrPolicy` also numbers mustCreate=1 and mustReplace=2, identical to the core's by coincidence. The numbers now exist once, in `core/include/ntfs_xattr_flags.h` -- a separate file because `platform/include/linux/xattr.h` must derive from it and cannot include `ntfscore.h` (the public names collide with `core/ntfs`'s internal ones). Three guards: `_Static_assert` in `api.c`, which is the one translation unit that sees both spellings; another in `test_names.c` pinning that our values differ from Darwin's and that Darwin's CREATE is our REPLACE; and behavioural checks. Introducing a drift now fails the build. |
| 7 **FIXED** | `core/vfs/namei.c` `__ntfs_link` | **There is no 1023 hard-link cap.** `docs/PORTING.md` and this project's notes have referred to one; no such check exists anywhere in `core/` or `platform/`, and 1100 links were created successfully with `ntfsck -n` clean afterwards. `link_count` is a `__le16` incremented without a bound. Whether NTFS needs a cap is a separate question, but the documented one is not implemented. | **FIXED** 2026-09-14, and the finding was half wrong. No cap existed, correctly. But the 1023 came from `fskit/NTFSExtension/NTFSVolume.swift`'s `maximumLinkCount`, present since the first scaffold commit and enforced nowhere -- `docs/PORTING.md` never mentioned it. The right number is **1024 total**: Microsoft documents `CreateHardLinkW` as capping at 1023 *additional* links, past which Windows returns `ERROR_TOO_MANY_LINKS`. It is driver policy, not structure (`$FILE_NAME` spills into extents via `$ATTRIBUTE_LIST`, and the on-disk field holds 65535). ntfs3 uses 4000 and ntfs-3g has none, so both build volumes Windows cannot extend; we chose Windows interop. Now `NTFS_LINK_MAX` in `ntfscore.h`, enforced in `ntfs_link()` with `-EMLINK`, with the Swift pathconf reading the same constant rather than keeping a second copy. Deliberately **not** in `__ntfs_link()`, which `ntfs_rename()` also uses: a cap there would refuse renaming a file that sits at the limit even though the net count is unchanged, and the test asserts that rename still works. |
| 8 **FIXED** | `core/vfs/api.c` symlinks | `ntfs_write()` on a symlink inode succeeds and writes to its `$DATA` stream, while `getattr` reports `size` as the target length, so the two disagree. Not asserted either way: it was not possible to establish which behaviour is intended. | **FIXED** 2026-09-14. Characterised further first: the write persists across unmount, `ntfsck` stays clean, and `readlink` still works, because the target lives in `$REPARSE_POINT` rather than `$DATA`. So it was not corruption but a stray stream nothing reads plus an ABI self-contradiction. `ntfs_read`, `ntfs_write`, `ntfs_truncate` and `NTFS_SETATTR_SIZE` now return `-EINVAL` on a symlink, which is what Linux gives for an operation a file type does not have; mode and timestamps stay settable. Checked first that nothing legitimate needs the path: macOS resolves symlinks above the extension, and `ntfs_symlink` builds its target through `do_create`. |

## Compressed writes: three data-loss bugs (2026-09-14)

Found by `core/tests/test_compress.c`, the first thing ever to write to a
compressed file through this driver. **All three report success to the caller**,
and all three are pinned by tests marked `BUG:` so that fixing one fails the
test that documents it. `ntfsck` is clean in every case: the results are legal
NTFS, just not what the writer asked for.

Together they meant **appending to a compressed file did not work at all**
through the public ABI. All three are fixed as of 2026-09-14 and appending is
covered end to end by `test_compress.c: append`: 40 sequential 7000-byte writes
at EOF, a size that is no factor of 64 KiB, so the run crosses a block boundary
at every offset within a block -- inside the allocation rounding, exactly on it,
and past it -- compared byte-for-byte after a remount.

| # | Where | Symptom |
|---|---|---|
| 9 **FIXED** (= U5) | `ntfs_compress_write`, `core/ntfs/compress.c` | Expands the attribute only when `pos + count > allocated_size`, never on `> data_size`. A compressed file's allocation is rounded up to the 64 KiB block, so a write into that rounding **returns success, re-encodes the block, writes it to disk, and leaves `i_size` unchanged**. The bytes are on the platter and permanently unreachable. Measured on a 102400-byte file with 131072 allocated: `ntfs_write(ni, buf, 8192, 102400)` returns 8192 and the file is still 102400 bytes. |
| 10 **FIXED** (= U6) | same | `initialized_size` is never advanced on the compressed path. When a write does pass `allocated_size`, `ntfs_attr_expand` moves `data_size` and nothing touches `initialized_size`. Confirmed on disk with `ntfsinfo`: `Data size: 201000 / Initialized size: 102400`. Everything past the old EOF reads back as zeroes, before and after a remount, though the compressed data is correctly written. |
| 11 **FIXED** (= U7) | `ntfs_write_cb`, same file | The `allzeroes` branch does `goto out` with `err = 0` **before** `ntfs_non_resident_attr_punch_hole`. Writing 64 KiB of zeroes over a block that holds data returns 65536 and the previous contents read back byte-for-byte after a remount. Correct and cheap when the block was already a hole; data loss when it was not. |

Minor, not pinned: `ntfs_compress_write` returns `int` but assigns a `size_t`
byte count, so a single write above 2 GiB would overflow the return.

What does work, verified byte-for-byte after remount and `ntfsck`-clean:
in-place overwrite of compressed files (compressible, incompressible via the
store-raw fallback, unaligned tails, writes straddling and spanning compression
blocks) and resident-to-non-resident growth. The sparse read, seek and
`fallocate` paths are consistent.

## Error handling: three findings from fault injection (2026-09-14)

Found by `core/tests/test_faults.c`, the first fault injection this project has
had. All three were pinned as bugs; all three are fixed as of 2026-09-14 and
every pin now asserts the correct behaviour instead. Each one was reproduced
first, inverted and watched to fail, then fixed.

| # | Where | Symptom | Status |
|---|---|---|---|
| 12 **FIXED** | `core/vfs/file.c` `ntfs_fsync`, `core/ntfs/super.c` `ntfs_sync_fs` | **A failed device flush is silently dropped.** With the barrier refused, `ntfs_fsync()` and `ntfs_volume_sync()` both return **0**. fsync's entire contract is broken: the caller is told the data is on stable storage while it sits in a volatile write cache, which is exactly the case a power cut then loses. Both call sites discard the return (`blkdev_issue_flush(...)` with no assignment). | **FIXED** 2026-09-14 by keeping the return at both call sites, with a `PORT:` comment at each. Two corrections to the finding as written. (a) The reason given for it being ours was wrong: `blkdev_issue_flush()` does not return `void` in a 7.1-era kernel, it returns `int`, and ext4 and xfs both check it -- so the dropped return came over verbatim from upstream and is upstream's bug as much as ours. The vendored tree carries only `fs/ntfs`, so this cannot be confirmed against `upstream/` here; it is the reason the divergence is marked `PORT:` rather than silently matched to upstream. (b) Implementing the `errseq_t` path instead would **not** have fixed it: `errseq_t` carries *writeback* errors (`mapping_set_error()` during page writeback), and a refused device barrier never enters it in Linux either. The port already has that path in the simpler per-mapping form -- `address_space.wb_err`, drained by `filemap_write_and_wait()` -- so `sync_blockdev()` already returns writeback errors and nothing was missing there. The live divergence in `docs/progress/platform-review.md` stays, with a note on its scope. |
| 13 **FIXED** | `core/vfs/super_glue.c` | **`ro_reason` is never set when errors force a read-only switch.** After every metadata write is refused the volume correctly drops to read-only, but `ntfs_volume_get_info()` reports `ro_reason = NTFS_RO_NONE`. `NTFS_RO_ERRORS` exists in the ABI for exactly this and nothing assigns it, so the menu bar tells the user their disk went read-only for no stated reason when the true reason is failing hardware and they should copy data off now. | **FIXED** 2026-09-14. The reason ladder runs once, inside `ntfs_mount()`, before anything can fail, so the fix is in `ntfs_volume_get_info()`: a volume that is read-only now with `ro_reason == NTFS_RO_NONE` can only have got there through `ntfs_handle_error()` (`errors=remount-ro`), which is `NTFS_RO_ERRORS` by definition. Checked that this is the only way: every other `s_flags \|= SB_RDONLY` in the tree runs inside `ntfs_fill_super()`, before the ladder, and the port always enters `fill_super` read-only so those branches are dead anyway. The reason is latched into the handle because the switch is one-way for the life of the mount, and a mount that was already read-only for a stated reason keeps that reason. Two changes on the Swift side, because the core reporting it is no use if nothing shows it: `MountStatus.reasonText(7)` now leads with the action ("Copy your files off this volume now, then check it in Windows with chkdsk /f") instead of naming the error, and `NTFSVolume.synchronize()` calls a new `noticeReadOnlySwitch()` -- nothing called back to the extension when the core switched, so the menu bar kept showing the mount-time status forever. A sync is the first thing that happens after a failed write. |
| 14 **FIXED** | mount path | **An I/O error at mount is reported as `-EINVAL`.** A read failure on the boot sector, on `$MFT` record 0, or on the root directory's record all return `-EINVAL`, the same errno as a genuinely non-NTFS partition, and the log says "Not an NTFS volume". A user with a dying disk or a flaky cable is told their partition is not NTFS, which is the sentence that makes people reformat. `-EIO` is the honest answer. `$MFTMirr` is the one case that behaves, returning `-EROFS`. | **FIXED** 2026-09-14. The errno is not lost in one place: `ntfs_fill_super()` funnels every failure through one `return -EINVAL`, and the helpers above it return `bool` (`load_system_files`) or `NULL` (`read_ntfs_boot_sector`), so no errno ever exists to lose. Rather than unwind those signatures through upstream-derived code, the *device* now says whether it failed: `struct ntfs_bdev` gained a sticky `io_err`, set by `ntfs_bdev_read()`/`ntfs_bdev_write()` when `ops->pread`/`pwrite` fails or transfers short, and `ntfs_mount()` clears it before each attempt. `ntfs_fill_super()`'s single exit then returns `-EIO` when the device reported an error during the attempt and `-EINVAL` otherwise, with a `PORT:` comment. Deliberately **not** set by the wrapper's own range check, which means the caller asked past the end of the device -- not that the device is failing. `-EINVAL` staying put for a partition that is not NTFS is the load-bearing half, because Disk Arbitration reads it as "offer this disk to another driver": `test_not_ntfs_is_einval` pins it over a zeroed image and over a FAT-shaped boot sector, both on a device that never fails a read, and it was confirmed to catch an over-broad fix (widening the condition to "any block device" makes both cases fail). |

Verified not to be problems: `ntfs_volume_sync` returning 0 after a data write
failure is correct, because fsync already reported it and errors report once; a
torn buffered write returning the full count is correct, and the following sync
does report `-EIO`. **No injected fault left a volume `ntfsck` called dirty**,
and no failed mount wrote a single byte, checked with a fingerprint of the whole
image before and after.

## Finding 15 **FIXED**: any sector size but 512 destroyed the volume on the first write

The most serious defect found on 2026-09-14, by `core/tests/test_geometry.c`.

A volume whose logical sector size is 1024, 2048 or 4096 bytes mounted, read
correctly, and is then destroyed by the first metadata write. One `mkdir` is
enough: MFT records 0 to 5 come back freshly formatted -- record 0 with
`link_count` 0 and `bytes_in_use` 0x50, record 5 all zeroes -- and `ntfsck`
then says `Failed to load $MFT(0), recover from $MFTMirr`. Reproduced
independently outside the test: format with `mkntfs -s 4096 -c 4096`, confirm
`ntfsck` clean, mount read-write, one `mkdir` returning 0, volume unmountable.

Isolated carefully:

* a read-only mount is clean; a read-write mount that changes nothing is clean;
  the first MFT record allocation is what does it
* **not** the block layer: forcing `logical_block_size` to 512 on a 4Kn volume
  corrupts it identically
* **not** the MFT record size: sector 512 with 1024-byte records is clean,
  sector 1024 with 1024-byte records is not
* the one variable is `vol->sector_size`, which mount hands to
  `sb_set_blocksize()` (`core/ntfs/super.c`)

**FIXED 2026-09-14** (commit 2f7adcc). It was **two** unit errors, both
upstream's, now U8 and U9 in the table above: bio sector numbers divided by the
filesystem block size instead of 512, and the MFT mirror offset dropping the
page index. A single `mkdir` produced 38 device writes stepping by 512 instead
of 4096, straight across `$MFT` records 0-5 -- which is why forcing
`logical_block_size` to 512 changed nothing (mount puts it back) and why the
record size alone looked innocent.

The read-only guard in `super_glue.c` is gone and `write_clean` is true for
every geometry in `test_geometry.c`, so the suite tests the real thing rather
than the protection: 337 checks became 672, including byte-level assertions on
`$MFT` records 0-5 and on `$MFTMirr` against `$MFT`.

Verified three ways, because removing that guard exposes real hardware. At
512/512, 1024/1024, 2048/2048, 4096/4096 and 4096/64K: payload written through
the driver, unmounted, **remounted**, read back byte-for-byte identical, with
`ntfsck -n` clean each time. Then read again with ntfsprogs' own `ntfsls` and
`ntfscat`, a different implementation, which extracted the same bytes -- so this
is not our reader agreeing with our writer. Reverting both helpers to upstream's
shift produces 35 failures including the byte-level MFT assertions.

**Who this affected.** Fewer disks than it appears. NTFS records only the
logical sector size, so a 512e disk -- physically 4 KiB, logically 512, which is
most external SSDs -- is byte-identical to a 512n one and was never at risk. The
exposure was true 4Kn disks and volumes deliberately formatted with a larger
sector. `test_geometry.c` also pins a 512-sector volume on a 4 KiB-block device
as refused at mount with `-EINVAL`, which is the other half of that story.

**What this did not see.** All of it was measured on image files. The app itself
could not mount any disk with 4096-byte sectors until finding 66.

## Finding 16 **FIXED**: an unaligned load in the LZ77 encoder

`ntfs_hash()` in `core/ntfs/compress.c` read `*(const u32 *)p` from an unaligned
pointer, with an upstream comment saying unaligned access is allowed. It is
allowed by the hardware and it is still undefined behaviour by the C standard,
so UBSan reports it -- and once `ctest under UBSan` became a CI stage on
2026-09-14 with `-fno-sanitize-recover`, it aborted `test_compress` and turned
the pipeline red.

**FIXED** the same day with `get_unaligned_le32()`, which is the memcpy form the
compiler folds back into a single load, so it costs nothing and makes the
little-endian assumption explicit rather than implied. Upstream bug, `PORT:`
comment at the divergence.

Worth noting how this was found: the agent that met it said plainly that it had
left it alone and not recorded it. It surfaced only because the whole set of
agent reports was re-read against what had actually been done.

## Finding 17 **FIXED** (one property unproven): journal replay was unreachable, and misreported a refused barrier

Found 2026-09-14 on the first real dirty volume this feature has ever met: a
Windows 10 v2.0 journal on a USB stick. Two distinct defects, one fixed.

### 17a: the one-shot request was eaten by the read-only probe **FIXED**

Disk Arbitration loads the extension **twice** for one mount: a probe instance
with a read-only handle, then a serving instance with a writable one, in a
different process. `loadResource` consumed the app's one-shot replay request in
whichever arrived first. That was always the probe, which then refused the very
work it had claimed, because `ntfs_logfile_replay_device()` returns `-EROFS` on
a read-only device. The serving instance found nothing pending.

Measured: pid 41749 `(ro)` took the request; pid 41750, the one that could have
acted, never saw it. So **the Replay Journal button had never done anything, on
any volume, ever** -- and silently, because the refusal was logged by an
instance that was about to be torn down.

Fixed in `NTFSFileSystem.loadResource`: one-shot requests are only consumed on a
writable handle. The hibernation discard request had the identical bug and the
identical fix. Verified: the writable instance now takes the request and the
core logs its result.

### 17b: a failed *barrier* was reported as a part-way failure — **FIXED**, one part still unproven

Corrected 2026-09-14, a few minutes after it was first written here. The first
account said replay "failed part-way" and "left the volume modified", implying
writes were abandoned mid-flush. **That was wrong**, and the correction matters
because the original reading was considerably more alarming than the truth.

The `-EIO` did not come from a write. It came from the final barrier:

    [bdev] flush: Error Domain=NSPOSIXErrorDomain Code=5 "Input/output error"

`ap_sync` -> `bdev_sync` -> `fskit_flush` -> `metadataFlushWithError:`. Every
redo write had already landed. `chkdsk /f` on the volume afterwards reported no
problems, which corroborates that the replay completed correctly rather than
half way.

And the flush failure is not specific to replay: **20 flush errors in 45 minutes**
on that USB stick. This is the same defect recorded during the performance work
-- `metadataFlush` fails on USB devices on this machine and succeeds on
disk-image-backed ones -- which was deliberately left alone at the time because
"whether a device that refuses to flush should fail the operation or merely warn
is a data-integrity decision for the user". It now also makes a successful
replay report itself as a possible corruption.

Both defects below were fixed on 2026-09-15; the third item is not a defect but
an unproven property, and it is the only part of this finding still open.

The real defects here were:

1. **The message was wrong and frightening.** A failed barrier means "this may
   not be durable yet", not "your volume may be inconsistent; run chkdsk".
   **FIXED**: `struct ntfs_log_replay_result` gained `flush_failed`, set only
   when every write succeeded and the barrier did not, and the repair layer now
   says the replay was written but could not be confirmed, the journal is
   unchanged, and the work will be redone. Covered by
   `test_flush_failure_is_not_a_partial_write`.
2. **The underlying flush failure was unaddressed. FIXED**, and it was ours:
   `FSResource.h` says `metadataFlushWithError:` flushes what was written with
   `delayedMetadataWriteFrom:`, which this bridge never calls -- every write goes
   through the direct `writeFrom:` path. We were flushing a buffer cache we never
   write to, and failing operations on it. The call is kept (correct for the
   delayed path, free), its failure is logged once per device and not
   propagated, which is what Apple's own FSKit FAT driver does. The cost is
   stated in `fskit/README.md`: FSKit exposes no barrier, so `fsync` cannot
   promise the data has left the device's write cache.
3. **Atomicity is still unproven — the one part of this finding still open.** Nothing here demonstrated a partial write,
   but nothing rules it out either: the flush writes records one at a time, so a
   genuine write error mid-way would leave exactly the state this finding
   originally described. The overlay protects the planning phase only.

What is now known to work, on a real Windows 10 v2.0 journal: the request
reaches the writable instance, the dry run accounts for every record, the writes
land, and Windows subsequently finds the volume clean. What is still unknown is
whether the *content* of those writes is correct -- chkdsk validates structure,
not intent -- and that remains the open part of phase 4.

## Finding 18 **FIXED**: replay refused a record Windows accepts

The first end-to-end phase 4 ground-truth run, 2026-09-15, on a real Windows 10
dirty v2.0 journal (`tools/phase4-capture/captures/run2-dirty.img`, kept).

**The good half.** Our analysis identified exactly the right work. It planned
`InitializeFileRecordSegment` on MFT records 43 and 44; before replay both were
all zeros, and after Windows replayed the same journal record 43 was an in-use
**directory** and record 44 an in-use **file** -- matching the directory and file
created on Windows before the stick was yanked. The engine's understanding of
this journal is correct.

**The bad half.** We never applied any of it. The dry run refused:

    redo: malformed client record at lsn 0x204c8d:
    redo data runs past the end of the record

and `needs_chkdsk` was set, so `--apply` correctly wrote nothing -- verified by
diffing our output against the input: **0 changed regions**. That refusal is also
the `-22` the driver reports when mounting this volume.

**The record, exactly:**

    redo_off 40  redo_len 4  undo_off 40  undo_len 0  data_len 40  lcns 1  target 0x18

`NR_HEADER_SIZE` (32) + `8 * lcns` (8) = 40, so the redo payload begins
immediately after the LCN array, which is sensible framing. But `data_len` says
the record ends at 40, so `40 + 4 > 40` and `lfs_check_client_rec()` rejects it.

**Windows replayed this record without complaint**, so the record is not
malformed -- our validator is too strict, or our `data_len` is short by at least
four bytes.

Two candidate causes, not yet distinguished:

1. **Our reassembly truncates a record that spans a page boundary.**
   `docs/LOGFILE.md` §5 already lists "v2.0 multi-page tail transfers --
   simplified vs fslog.c (page-by-page through `file_off`), inferred" as a known
   simplification. This is the shape that simplification would produce.
2. **Windows' own framing permits redo data beyond the declared length**, and
   reads it from the page buffer without checking. Then the check itself is
   wrong rather than the input.

### Fixed 2026-09-15

`data_len` turned out to be Windows' own `client_data_length`, read straight
from the record header, so the first candidate (our reassembly truncating a
page-spanning record) was **ruled out**. Windows simply writes records whose
redo payload starts at or past the length it declared, and reads that payload
from the page buffer without bounding it by the declared length.

**The first attempt at this fix was wrong, and the way it was caught is worth
keeping.** It extended the buffer and *read* the extra bytes from the page. The
record at `0x204c8d` is 88 bytes -- 48 of header plus the 40 it declares -- and
the next record begins at lsn `0x204c98`, exactly 88 bytes later, so those extra
bytes are the next record's header. Replay duly wrote `0x00204c98`, that
record's own LSN, into the user's file `d/i.txt`, where Windows had written four
zero bytes. Every summary check passed: the directory appeared, the MFT records
matched Windows on every field, `ntfsck` called the volume clean. Only reading
the file's contents showed it.

The payload is not there to be read. **The extension is zero-filled**, which
reproduces Windows byte for byte and never touches a neighbouring record.

The fix reads as far as the record actually reaches instead of as far as it says
it is: `struct lfs_record` gains `data_avail`, the read path sizes the buffer to
`max(client_data_length, redo_off + redo_len, undo_off + undo_len)` under the
same log-size bound the declared length already had, and the two payload checks
bound against `data_avail` rather than `data_len`. The check is not relaxed --
it becomes true by construction, and still refuses anything the log could not
hold.

**Result on the real journal.** The plan went from 6 operations to 8: the record
at `0x204c8d` decodes as `UpdateResidentValue` on MFT record 44, and `0x204cae`
as `UpdateFileNameRoot` on record 43. `--apply` then wrote 2 MFT records and 2
clusters and rewrote the restart pages clean, and `ntfsck -n` calls the result
clean.

**Compared against Windows' replay of the same journal**, our output matches:

| | ours | Windows |
|---|---|---|
| record 43 | seq 1, links 1, in-use **dir**, 432 bytes used | identical |
| record 44 | seq 1, links 1, in-use **file**, 296 bytes used | identical |

Record 44 is the decisive one: **only 2 bytes differ, at +0x1fe and +0x3fe**,
which are the two update-sequence fixup slots and differ on every write by
definition. Everything else is byte-identical, including the `$LogFile` LSN
stamp of `0x204c8d`. `d/i.txt` reads back `00 00 00 00` on both. Record 43 differs more because Windows mounted the volume after
replaying and wrote the directory again -- its LSN advanced to 0x20508b and its
USN bumped from 2 to 3, which is ordinary mount activity rather than a
disagreement about the journal.

**Do not simply delete the check.** It exists to stop a read running off the end
of a buffer. The fix has to either recover the missing bytes (if they are in the
page) or treat the payload as absent rather than failing the entire replay.

Also fixed here, and worth keeping regardless: `lfs_check_client_rec()` now
reports **which** of its six checks failed. It previously said only "malformed
client record", which was the sum total of the evidence for a rejection that
turned out to be wrong.

## Finding 19 **FIXED**: replay refused an index block it had written itself

Phase 4 scenario C, 2026-09-17. The first capture to exercise directory index
recovery, and it found a real limit.

**The capture.** 25 deletes and 25 creates issued against an 80-entry directory
on Windows 10, with the stick pulled mid-loop. 448 records, ten operation types,
including 28 `AddIndexEntryAllocation` and 26 `DeleteIndexEntryAllocation` --
against scenario A's three types. Saved as `scenC2-dirty.img` with its metadata.

**What we do.** Replay applies 148 records and then refuses:

    lsn 0x1806de5: index block torn

The record is `AddIndexEntryAllocation`, a 120-byte insert at offset 0x478 into
the index block at VCN 8. The block fails its update-sequence check, so its
contents cannot be trusted, and patching 120 bytes into an untrustworthy block
is refused. Nothing is written.

**What Windows does.** Applies all 50 operations. The directory comes back with
55 originals and 25 new entries, 80 total, and the journal clean. Windows
recovers a torn index block; we do not.

**The naive fix is worse than the refusal, which is the useful part.** Tolerating
the failed fixup and applying the insert anyway was tried: it produces **79
entries where Windows produces 80** -- one `zz-new-entry` missing. A silently
incomplete directory is worse than a loud refusal, so the check stays.

### Fixed 2026-09-17

**The block was not torn.** On disk, `attr 0x68 vcn 8` (lcn 190055) is **all
zeros** -- a cluster Windows had allocated and never written. The record at that
page's own `oldest_lsn`, `UpdateNonresidentValue`/2000, lays down its `INDX`
header. The *next* record reads the block back out of the replay's overlay, sees
`INDX`, checks the update sequence array, and finds no USNs -- because nothing
ever wrote them.

The cause is one line of asymmetry. `deprotected` was set only when a block
**arrived** as `INDX` from disk, and the outgoing `lfs_fixup_pre_write()` was
gated on it. A record that is the first thing ever written into a fresh cluster
therefore produced an `INDX` block with no update sequence array, and every
later read of it failed.

The fix protects on the **result** rather than the origin: if what we are about
to store is an index block, it gets its update sequence array, whatever was
there before.

**Two wrong turns on the way, both recorded because they were instructive.**
Tolerating the failed check gave 79 entries of 80 with one filename truncated.
Skipping the *inbound* deprotection for blocks already dirty in the overlay was
worse still -- names came back as `a-deliberately-long-fie-name` and
`...-to-fill-"ndex-blocks-78.txt`, which is USN bytes left sitting in the data.
Both confirmed that the asymmetry, not the check, was the fault.

**Result: byte-identical to Windows.** 80 entries, 25 of them new, `ntfsck`
clean, from the same journal Windows replayed. Scenario A still reproduces
Windows exactly, so the fix is not a trade.

**What this used to mean.** Our replay was not correct for index-heavy crash
recovery. The likely gap is dirty-page handling: a torn page has to be rebuilt by
replaying every update to it from its own `oldest_lsn` in the dirty page table,
rather than by patching whatever is on disk. We start from a single global
`redo_lsn` (0x1804af9 here) and treat the on-disk block as a base, which is only
valid when the block is intact.

Until this is understood, replay of a crash that caught a directory index
mid-update will refuse rather than half-apply. That is the right failure, and it
is why replay stays opt-in.

## Finding 20 **FIXED**: our symlinks were correct, and Windows could not follow them

Measured on Windows 10, 2026-09-17, against the phase 2 test tree.

**Hard links are fine.** `fsutil hardlink list` returns all four paths for a file
this driver hard-linked three times. Nothing to do.

**Extended attributes are fine.** `dir /r` shows them as ordinary NTFS alternate
data streams -- `hardlink-0.txt:com.apple.provenance:$DATA`, 11 bytes -- so the
xattr-to-ADS mapping round-trips to Windows correctly.

**Symlinks are structurally correct and practically unusable on Windows:**

    fsutil reparsepoint query symlink-relative
    Reparse Tag Value : 0xa000001d
    Reparse Data: 02 00 00 00 "link-target.txt"

`0xA000001D` is `IO_REPARSE_TAG_LX_SYMLINK` -- the **WSL** symlink tag, version 2,
target stored as UTF-8. The record is well formed and `chkdsk` accepts it. But:

* `type symlink-relative` fails with "The file cannot be accessed by the system".
  Native Windows does not follow WSL symlinks; only WSL does.
* plain `dir` does not list them at all. `dir /a` does. That is ours:
  `core/vfs/namei.c` sets `FILE_ATTR_SYSTEM` on every non-regular, non-directory
  inode, and `dir` hides system files by default.

**Two separable questions, and neither should be changed casually.**

*The tag.* **The first version of this paragraph was wrong, and the error was
load-bearing.** It said the WSL tag "is what Linux's ntfs3 and ntfs-3g write",
and used that to argue for keeping it as round-trip fidelity. Read from source
on 2026-09-17, neither half is true:

* **Linux ntfs3 writes the native tag**, `IO_REPARSE_TAG_SYMLINK` (0xA000000C),
  always, with no option (`fs/ntfs3/inode.c:1336`). Its `readlink` has **no
  case for the WSL tag** -- it falls to "Unknown Microsoft Tag" (`inode.c:2220`)
  and returns `-EINVAL`. So on an ntfs3 mount our symlinks stat as symlinks and
  cannot be read. That is a broken link, not fidelity.
* **ntfs-3g writes no reparse point at all by default.** It writes an *Interix*
  file: `FILE_ATTR_SYSTEM` plus a `$DATA` stream holding the magic `IntxLNK\1`
  and a UTF-16 target. It writes the WSL tag only under `-o special_files=wsl`,
  and its own man page says of both modes: *"Neither mode are interoperable with
  Windows."* Our driver cannot read Interix links at all -- a separate gap.
* ntfsprogs-plus 1.0.0 (local, `libntfs/reparse.c:1354`) and the vendored
  ntfsplus (`upstream/.../reparse.c:519`) do write the WSL tag. That is where we
  inherited it, and it is the minority position.

The corrected matrix: **`IO_REPARSE_TAG_SYMLINK` is followed by every reader
that exists** -- Windows, WSL, ntfs3, ntfs-3g, and our own native-read branch in
`core/vfs/api.c` (exercised for the first time during this research; it works).
`IO_REPARSE_TAG_LX_SYMLINK` is followed by WSL, ntfs-3g and us, refused by
Windows, and broken on ntfs3.

So the argument for the current tag does not survive contact with the source.
The real cost of switching is narrower than "fidelity": POSIX targets containing
`: * ? " < > |` cannot be expressed natively, and a Unix-absolute target like
`/usr/bin/foo` would be written the way ntfs3 writes it (`\usr\bin\foo`,
RELATIVE), which Windows resolves against the drive root -- wrong target, but a
well-formed link that was unopenable before.

**Microsoft itself chooses per link.** WSL's DrvFs writes a native symlink when
the target is relative and exists, and the WSL tag otherwise (documented, WSL
release notes build 17046). That is the strongest precedent for a per-link rule.

### Fixed 2026-09-17, and measured on Windows the same day

Symlinks are now written with `IO_REPARSE_TAG_SYMLINK` whenever the target can
be expressed in it, and with the WSL tag otherwise (commit 5355969). Verified on
the Windows 10 machine against a set written through the real FSKit path:

    dir
      <SYMLINK>   n-deep    [sub\deep.txt]
      <SYMLINK>   n-dir     [dir1]
      <SYMLINK>   n-rel     [target.txt]
      <SYMLINK>   n-unixabs [\usr\bin\foo]
      <JUNCTION>  w-bslash  [...]
      <JUNCTION>  w-colon   [...]
      <JUNCTION>  w-star    [...]

    type n-rel   -> the target
    type n-deep  -> deep target

    fsutil reparsepoint query n-rel
      Reparse Tag Value : 0xa000000c   Tag value: Symbolic Link
      00 00 14 00 14 00 14 00 01 00 00 00 t.a.r.g.e.t...t.x.t. t.a.r.g.e.t...t.x.t.

    chkdsk /f -> found no problems. 10 reparse records processed.

The three unknowns, answered:

1. **Windows follows a native symlink that also carries our WSL `$EA`.** `type`
   opens the target through it. The EA coexistence was not a blocker, so the
   EAs stay and nothing has to be dropped for `S_ISLNK`.
2. **`chkdsk` accepts the native tag with our `$Reparse` index layout.** No
   problems, and the reparse count is exactly right.
3. **A `\`-rooted RELATIVE target is a well-formed link.** `n-unixabs` lists as
   `<SYMLINK> [\usr\bin\foo]`. Nothing there to open, but it is a link, where
   before it was unopenable and hidden.

Also learned: a *file*-type symlink whose target is a directory (`n-dir`) lists
as `<SYMLINK>`, not `<SYMLINKD>`, and `dir n-dir` shows the link itself rather
than the directory contents. Windows distinguishes the two at creation and we do
not. Harmless for reading; worth a follow-up if `cd n-dir` matters to anyone.

The plain `dir` listing shows the native links unhidden -- that is the
`FILE_ATTR_SYSTEM` fix landing. The three WSL-tagged links still render as
`<JUNCTION> [...]`, which is Windows' way of saying "a reparse point I do not
follow"; those targets could not have been expressed natively, so that is the
intended outcome, not a defect.

**One procedural lesson worth more than the rest.** The first stick handed to
Windows carried WSL tags despite the new code, because the mount was served by
a stale extension instance that `fskitd` had kept resident across the reinstall.
It was diagnosed only after Windows reported the wrong tag. The tags should have
been read back from the MFT through the mount before the stick left the desk --
that takes ten seconds and needs no root -- and now they are.

What used to be here: "Three things must be measured on Windows before any
switch, none of them in the spec: whether Windows follows a native symlink whose file also carries the WSL
`$EA` we write; whether `chkdsk` accepts our `$Reparse` index layout under the new
tag; and what Explorer does with a `\`-rooted RELATIVE target. Also required
first: our `getattr` reports **size 0** for native symlinks after a remount,
because `ni->target` is only populated for the WSL tag. That must be fixed
before we write any, or every link we make will stat at zero bytes.

*The SYSTEM attribute.* Making symlinks invisible to `dir` is a smaller and more
clearly unhelpful side effect. Upstream sets it for device nodes and FIFOs, where
hiding them is reasonable; a symlink is an ordinary thing a user expects to see.
Dropping `FILE_ATTR_SYSTEM` for `S_ISLNK` specifically would cost nothing and is
worth doing on its own.

**User-visible today:** copy a tree containing symlinks from macOS to an NTFS
disk, open it on Windows, and the symlinks are invisible in Explorer and
unopenable from the command line. The data they point at is fine; the links are
not usable.

## Finding 21 **FIXED**: Windows directory symlinks and junctions read as empty folders

Inherited from upstream. `core/vfs/inode.c` decided an inode's type by
`MFT_RECORD_IS_DIRECTORY` before looking at the reparse point, and looked at the
reparse point only for file records. A `mklink /D` symlink or a `mklink /J`
junction is a directory record *with* a reparse point, so every one of them
loaded as an empty directory -- including the junctions Windows plants on every
system disk (`Documents and Settings` -> `Users`, `Application Data`, and so on).
`ntfs_reparse_tag_mode()` also had no case for `IO_REPARSE_TAG_MOUNT_POINT`, so
even a reparse-first check would have called a junction "unknown".

ntfs3, ntfs-3g and WSL all present them as symlinks. ntfsplus fixed the same bug
out of tree in June 2026 (commit 5e47664782 and two follow-ups); mainline v7.1
still has it.

**The trap the research found by trying it.** The obvious fix -- move the reparse
check ahead of the directory check -- makes every junction *unreadable*: a
junction tag mapped to mode 0, mode 0 falls into the file branch, the file
branch demands an unnamed `$DATA`, and the whole inode load fails on "$DATA
attribute is missing". The `$INDEX_ROOT` branch must stay keyed on the record
flag; only the *mode* decision moves. Done that way in `e1200b9`.

**Also fixed in the same change**, because the decoder had to be rewritten:

* An absolute native symlink (`\??\C:\target`) was returned as `/target` -- a
  host-absolute path against the Mac's root -- by the decoder written that
  morning. A volume-absolute target now drops its meaningless drive letter, and
  `readlink` prefixes one `../` per level between the link and the volume root,
  computed on demand from `$FILE_NAME` parent references. A junction one level
  deep to `\??\C:\sub` reads as `../sub`. `Volume{GUID}` and UNC targets are
  returned verbatim with slashes flipped: honest and dangling.
* The decoder read the PrintName; Windows reparses with the SubstituteName, and
  a `mountvol` mount point has an *empty* PrintName. SubstituteName first now.
* `readdir` typed a directory-record link as `DT_DIR` while `stat` said
  `S_IFLNK`. Reparse-first now, taking the tag from the index entry (which is
  what Windows' own `FindFirstFile` serves) and opening the inode only when that
  reads zero.
* `ntfs_vfs_link` refused hard links on `S_ISDIR` alone; a junction presented as
  `S_IFLNK` would have slipped past, and NTFS forbids hard-linking a directory
  record. A new `NI_DirRecord` inode flag, set at load, guards it.

**The sharp edge is safe.** `unlink` on a junction removes only the junction: the
emptiness check keys on the record flag, not the presented mode, so the target
and its contents survive. `rmdir` gets `ENOTDIR` from the kernel. Verified on a
byte-patched image with `ntfsck` clean afterwards.

**Test.** Nothing on macOS can create a junction, so
`tools/mkfixtures/patch_reparse.py` (the research agent's byte-patcher, checked
in) rewrites directories made by our driver into the exact bytes Windows leaves.
`test_windows_dir_links` covers both tags, relative and absolute, a
`Volume{GUID}`, a junction one level deep, and a cross-volume one, plus the
delete and hard-link edges. Restoring the directory-first check fails 26
assertions with "mode 40755 is not S_IFLNK".

**Verified against real Windows-made links, 2026-09-18.** The fixture above was
built from the spec and from reading other implementations; this is the same
read path against what Windows 10 actually wrote on the stick:

| Windows made | Mac sees | resolves |
|---|---|---|
| `mklink /J j-dir dir1` | link -> `../rt2/dir1` | yes |
| `mklink /D s-dir dir1` | link -> `dir1` | yes |
| `mklink /D s-abs F:\rt2\dir1` | link -> `../rt2/dir1` | yes |
| `mklink s-file target.txt` | link -> `target.txt` | yes |

The two absolute ones exercise the drive-letter drop and the `../`-per-level
prefix on real bytes. `cd` through the junction lands in `/rt2/dir1`; `find
-type l` lists all of them, so `stat` and `readdir` agree; `st_size` equals the
`readlink` length. `rm` on the real junction and the real absolute directory
symlink removed the link and left `dir1/file.txt` intact; `rmdir` refused with
ENOTDIR. All through the FSKit mount.

## Finding 22 **FIXED**: a symlink to a directory was written as a file-type link

Windows has two kinds of symbolic link and demands the choice at creation
(`mklink` vs `mklink /D`); POSIX has one. We always wrote file-type. Windows
followed those to a directory, but listed them as `<SYMLINK>` rather than
`<SYMLINKD>`, and `cd` through one from cmd failed (measured 2026-09-17).

Now, as WSL's DrvFs does (release notes, build 17046: the target "must be
relative, must not cross any mount points or symlinks, and must exist"), the
target is resolved at `symlink(2)` time and a directory record is written --
`MFT_RECORD_IS_DIRECTORY`, empty `$I30`, no unnamed `$DATA`, the index-present
bit in every `$FILE_NAME` -- when it names an existing directory here by a
relative path through no other link. Everything else stays file-type, which is
what every open implementation writes. Verified on Windows 10: `<SYMLINKD>`,
`dir d-link` lists the target's contents, `cd d-link` works, `chkdsk /f` clean.

Limits stated up front: a link created before its target (tar, git checkout,
cp -R ordering) is file-type, and a later rename of the target is not tracked.
Windows does not track it either. `88afa50`.

## Finding 23 **FIXED**: `$FILE_NAME`'s union held the EA size where the reparse tag belongs

`$FILE_NAME` has a four-byte union: packed EA size for an ordinary file, the
reparse tag for a reparse point. Upstream wrote the EA size unconditionally, so
the MFT-resident copy of every symlink we created claimed a reparse tag of
`0x2d` (45, the packed size of `$LXUID`/`$LXGID`/`$LXMOD`). The index copy was
corrected later by `ntfs_inode_sync_filename()`, which reads the real tag from
the attribute. So the two on-disk copies of one name disagreed. `ntfsinfo`
prints the MFT copy as `Reparse point tag: 0x0000002d`; `chkdsk` never counted
it as a problem.

**How it surfaced.** After a Windows round trip on 2026-09-17 -- `chkdsk /f`,
then a read-write session on the Mac -- symlinks on the test stick that had
listed as `<SYMLINK> [target.txt]` listed as zero-byte plain files, while links
created minutes earlier by the new build listed correctly. Windows reads the tag
from the directory index; the disagreement had been resolved in favour of the
wrong copy. Not data loss -- the reparse attribute was intact -- but Explorer and
`dir` stopped recognising every link on the volume.

**What is proven and what is not.** The MFT copy being wrong is measured. The
index copy could *not* be made to degrade through our own API: stat, readlink,
create, unlink, mkdir, a second symlink and setxattr all leave it correct. That
points at the Windows side of the trip reconciling from the MFT, most likely
`chkdsk`; the exact step is unproven and stays so. The root defect is not in
doubt, and writing the tag at create time removes the inconsistency that
anything could resolve the wrong way.

`test_symlink_filename_union_is_the_tag` reads the MFT copy back with `ntfsinfo`;
restoring the unconditional EA-size write fails it with "reads 0x0000002d".
`d95d728`.

### Confirmed, and the real cause found (2026-09-18)

The union fix above was necessary and **not sufficient**: links written by
`d95d728` -- both copies of the union correct -- degraded on the very next
round trip. Reading the damaged index block off the stick gave the answer:

    index entry union: 2d 00 0f 00   (packed_ea_size 0x2d, reserved 0x0f)
    MFT copies:        intact, tag 0xa000000c throughout

Nothing in this driver writes the EA form into an index entry. **`chkdsk`
does.** [MS-FSA] states that reparse points and extended attributes are
mutually exclusive; `chkdsk` recomputes each index entry's duplicated
`$FILE_NAME` from the MFT record, sees `$EA_INFORMATION`, and writes the EA
form of the union over the tag. By its rules the file cannot be a reparse
point, so it reports no problems. Windows then reads a reparse flag with an
unrecognisable tag and lists a zero-byte file.

Every symlink we ever wrote carried `$LXUID`/`$LXGID`/`$LXMOD`, because
upstream writes them on every inode. The research had flagged the coexistence
as outside the spec; it was set aside because Windows *follows* such links.
It does. `chkdsk` is what objects.

Fix, `e045c2e`: no `$EA` on symlinks, as Linux ntfs3 does. A symlink's mode is
0777 by definition and uid/gid are mount-wide under noowners, so nothing is
lost. Verified on Windows 10 with the exact sequence that had broken three
previous sets -- `dir`, `chkdsk /f`, a Mac read-write session in the same
directory, `dir` again: `<SYMLINKD>`, `<SYMLINK>`, `<SYMLINK>` all intact.

This also explains the very first observation in this thread: the 500 GB
disk's links listing as zero-byte files on 2026-09-17, after its `chkdsk /f`
three days earlier.

**Migration.** Links created by builds before `e045c2e` still carry `$EA` and
the next `chkdsk` will still rewrite their index entries. The reparse
attribute survives, so they still work on the Mac; only Windows' listing is
affected. A repair pass that strips `$EA` from existing symlinks would fix
them; not written.

## Finding 24 **FIXED**: a compressed folder took the volume read-only on first use

Two upstream defects, one cause. Inode load sets `NInoCompressed` on a directory
whose `$INDEX_ROOT` carries the compression flag and documents it as an
inheritance marker -- "newly created files in that directory should be created
compressed". Two other places read the same flag as "this inode holds compressed
data":

* `ntfs_attr_truncate()` refused with `EOPNOTSUPP`. The first create in a
  compressed folder that had to grow the directory's `$INDEX_ROOT` failed inside
  `ntfs_ir_truncate()`, which reported through `ntfs_error()`, and
  `errors=remount-ro` took the volume read-only. One `echo > file`. `126042f`.
* `ntfs_resident_attr_resize()` stored the new index-root size through the
  compressed side of the `itype` union -- straight over `itype.index.block_size`.
  The next lookup compared an INDX block's 4096 against 480, called the directory
  corrupt, read-only again. Third file. On disk nothing was wrong. `a2a5eec`.

A directory's own attributes are never compressed data. Both sites now skip
`S_ISDIR`. Measured on a folder Windows had marked compressed, 2026-09-18,
reproduced against the fixture's `/compressed/inherit`.

**Test trap, recorded because two versions passed with the bug present:** the
second defect needs real-sized children AND short names. One-byte files never
grow the index root; long names overflow it into an INDX block at once, after
which inserts stop resizing the root. Short names grow it in several resident
resizes first. `test_create_in_compressed_directory` does that.

## Finding 25 (gap, not fixed): files we create in a compressed folder are not compressed

`compact` on the round-trip folder: `1 are compressed and 12 are not`. The one is
Windows'. Ours carry attributes `0x00000000` where Windows and ntfs-3g inherit
`COMPRESSED` from the parent. The files are valid and `chkdsk` is clean; the
space saving the folder promises is simply not delivered for anything written
from the Mac. Feature gap. Implementing it means setting the flag and the
compression unit at create and routing the first write through the compressed
path, which exists and is now verified (below).

## Finding 26 (three paths open): a full volume made create() fail with EPERM, or set the volume read-only

Found 2026-11-24, during the review of PR #8. How a create fails on a full disk
depends on what it needs that the disk no longer has. Measured on 4 MB
`make_image()` volumes whose clusters were all filled with 4 KiB files first.
`free_clusters` was 0 before the names:

| what the create needs | 0.4.2 | now | cause |
|---|---|---|---|
| a cluster to split a full index block (MFT records still free) | EPERM after 277 names, nothing logged | ENOSPC, still writable | U10, fixed |
| an `$MFT` record, with no cluster for `$MFT` to grow into | ENOSPC after 11 names, then read-only: every later write, unlinks included, gets EROFS | ENOSPC, still writable | U11, fixed |
| a new folder's first index block (6 MB volume, 4th name in the folder) | EPERM, then read-only | **ENOSPC, then still read-only** | `ntfs_ir_make_space()`, open (below) |

`ntfsck -n` was clean every time. The bug was in what the user is told and in
losing write access, not in what was written.

The test is `test_enospc_names` in `core/tests/test_faults.c`, which covers the
first two rows. It asserts that no cluster is free before the names are
created. It then requires:
* ENOSPC, and no other error;
* that the volume stays writable: free the last eight names, and the same
  create succeeds;
* that after a remount, the file written before the fill and the re-created
  name are both there;
* that `ntfsck -n` is clean.

On 0.4.2 it fails in both ways. With only one of the two fixes, only the other
case fails. With upstream's allocator fix 18d4d2a3ce75 added, both cases hit
the same walls and pass.

The first version of this test filled a 2 MB volume with names alone. It
reported ENOSPC there with 70 of 511 clusters still free. That wall was the
allocator (U13, since fixed), not a full disk.

A one-record `$MFT` bitmap leak was also noted here at first. It was not a
leak but a lost file: finding 27, below.

### Renames, links, deletes and small writes: fixed 2026-12-26

Creating was not the only way. Found 2026-12-25: a rename or a hard link whose
name does not fit in the folder's index took a full volume read-only as well,
and so did other changes to files that were already there. Measured with 4 KiB
clusters, 220 of each operation, every one on a fresh copy of the volume.
"Before" is 0.5.0 Beta 1's code. Before, every refusal set the volume read-only.
Now none does.

| what is missing | operation | refused before | refused now |
|---|---|---|---|
| a cluster to split an index block; names of 10-40 characters | rename, hard link | 57 each | 57 each |
| | rename that changes only upper and lower case | 55 | 36 |
| | rename onto an existing file | 1, and the old file was lost | 0 |
| a cluster and an MFT record; files of 500 bytes, their records nearly full | rename, also in upper and lower case only, move, hard link, 500 more bytes, an extended attribute | 132 each | 132 each |
| | rename onto an existing file | 220, and the old file was lost | 220 |

The lost files are finding 39.

Since finding 33 an error costs more than the rest of the session. The unmount
writes the dirty mark and nothing else, so what had not been synced is gone, and
the next mount is read-only until `chkdsk` or Mount R/W Anyway. Through macOS
with Beta 1, 13 renames worked, the 14th got ENOSPC, and the big file could no
longer be deleted to make room. After reconnecting, the volume was still
read-only and none of the 13 renames was there. With a signed build of the fix
the 14th gets ENOSPC too, the big file can be deleted, and all 13 are kept
(macOS 26.6.2, 2026-12-26).

The rule is U11's: -ENOSPC is not a filesystem error, so it goes to
`ntfs_debug()`. That holds only where a failure leaves nothing half done. These
places did leave something, and had to be made whole first:

* **An attribute list is grown before the attribute is added**
  (`ntfs_attrlist_reserve()`). Upstream adds the attribute first. When the list
  then had no room to grow, attributes were moved out of the base record to make
  some, and the undo worked with positions that were no longer right. On a full
  volume the file could not be opened afterwards.
* **One extent record can take several `$FILE_NAME`s**
  (`ntfs_attr_record_move_to()`). Upstream takes the second for a duplicate of
  the first, so each name needed a record of its own. With one record free, the
  first name had been moved when there was nowhere to put the second.
* **An attribute list that grows in the MFT record gets the room it needs**
  (`ntfs_resident_attr_resize()`). Without a free cluster it cannot leave the
  record. Upstream makes room for 72 bytes, the header of an attribute outside
  the record, whatever the list needs. If that much was free already, nothing was
  moved and the function called itself again, until the stack was used up. This
  crashes the extension in both released versions; with Beta 1's code in 9 of 600
  random cases with the attributes macOS sets, and in 20 of 600 with longer
  names.
* **`$EA_INFORMATION` goes again when `$EA` does not fit** (`ntfs_set_ea()`), as
  the comment on that function promises. Left behind, it made the next chmod of
  the file take the volume read-only. Only files that Windows made get there,
  since ours have both from the start.
* **A write that does not fit is taken back under the lock of the file's record**
  (`do_write()`, port only). A thread that asked for the file's details meanwhile
  saw a record that was half changed, and the volume went read-only after 30 ms
  to 1 s, in 3 of 3 runs each with 0.4.2 and Beta 1. Now nothing happens in 10
  seconds and 1.7 million writes.

What can still be left half done stays an error, on purpose:
`ntfs_ih_takeout()`, `ntfs_attr_update_meta()`, `ntfs_mft_attr_extend()`,
`ntfs_write_ea()` and the rollback in `ntfs_inode_add_attrlist()`.

Five tests in `test_faults.c`. `test_full_volume_names` runs every operation of
the table on full volumes, with files that have a long and a short name as well.
`test_full_volume_many_names` does it for files with one, two, three and six
names, with no, one and two MFT records free, and adds attributes until none
fits. One free record has to be enough for any new name. A refusal must be
ENOSPC, leave the volume writable and every name and byte where it was, also
after a remount, and `ntfsck -n` must be clean.
`test_full_volume_attribute_list` adds attributes to files that have from 0 to
352 bytes to spare in their records, `test_full_volume_mode` changes the mode of
files that `ntfscp` made. The write that is taken back is in `test_names.c`
(`test_in_children`). With one part of the fixes of findings 26, 39, 41 and 42
taken out at a time, the tests notice 18 of 19 parts. The last one only matters
when another thread frees a cluster between two attempts (U28).

Checked by hand as well, with random work on volumes that are filled up again as
it goes, compared with a model in memory. Before, 60 of 60 volumes with 4 KiB
clusters were read-only after about 6 operations. Now about 90 of 220 get
through all of about 1,300 (83 to 100 in six batches); the others end in the
open paths below. With the other cluster sizes, about 270 of 280 get through. No
name, byte or link count was wrong in about 1.7 million operations, and
`ntfsck -n` found nothing on any volume that stayed writable. Through macOS, 29
of 30 volumes stayed writable, and all 30 were right.

Still open, not pinned by a test:

* **A folder whose index outgrows its place in the folder's own MFT record still
  sets the volume read-only when no cluster is free.** `ntfs_ir_make_space()`
  (`index.c`) reports any failed `ntfs_ir_reparent()` through `ntfs_error()`. A
  new folder gets there with its first few names. So does a small one when a
  file in it is renamed or linked: in folders of two files 35 of 36 times, of
  three files 18 of 54, and never with one file or with four to eight (names of
  10-40 characters). In a big folder it can happen when the top level grows,
  which is what ended nearly all of the random runs above. It is not silenced
  here on purpose. When the root has to grow, v7.1's `ntfs_ir_reparent()` rewrites
  the root header before it resizes. It can then return -ENOSPC with that
  rewritten, inconsistent root still in memory, and treating -ENOSPC as harmless
  would hide a corrupted directory. Upstream 0bb508fb resizes first, and 9badcfb
  puts back a root that was moved to another record when a later step fails. PR
  #8 has both. Once it is in, each path on which `ntfs_ir_reparent()` returns
  -ENOSPC should be checked again before this call treats it like the ones
  above. Tried in a scratch copy on 2026-12-26: with PR #8 alone nothing changes
  (128 of 220 runs end read-only). With PR #8 and -ENOSPC silenced here, 8 do,
  none of them at this call, no rename or link in a small folder does, and
  nothing was wrong. A refused attempt then leaves a `$BITMAP` and an empty
  `$INDEX_ALLOCATION` beside a root that is still small. `ntfsck` accepts that;
  `chkdsk` has not seen it.
* **`ntfs_attr_update_meta()` and `ntfs_attr_update_mapping_pairs()` can run out of
  space halfway** ("Can not add attrlist", "Failed to move attribute", "Failed to
  allocate extent record"): an attribute whose mapping pairs grow, in a record that
  is full to the last byte. It ended 2 to 5 of the 220 runs and 2 of the 280. Long
  attribute names get there more often: 39 of 600 files with names of up to 206
  characters, and none of 600 with the names macOS uses. So do volumes without any
  free MFT record. With at most three free clusters, files with names of 20 to 250
  characters and up to 24 attributes of up to 3,000 bytes, and writes at random
  places, it ended 27 of 30 runs of up to 3,000 operations with 512-byte clusters
  and 13 of 30 with 4 KiB. It is an error on purpose.
* **`ntfs_ih_takeout()` can fail to put an entry back.** Removing a name from an
  upper index block takes the next name in order out of its block to replace it.
  If that one does not fit, and does not fit back either, both names are gone
  from the mounted volume. Seen about once in 300,000 operations on full
  volumes. The volume goes read-only, and since finding 33 the disk itself keeps
  both names. 0.4.2 loses them.
* `ntfs_mft_bitmap_extend_allocation_nolock()`'s change has no test (see U11).

## Finding 27 **FIXED**: a create that failed on a full folder lost the next file given its record

Found 2026-11-24, following up the leak noted under finding 26, and found
independently the same day by the review of PR #8. Present in 0.4.2.

The sequence: fill a 2 MB volume's root with empty names until a create fails
because the root's index cannot grow (846 names). That create had already taken
MFT record 910 and written the new file's attributes, and it freed the record
again. Unlink 40 names, `mkdir d`, and fill `d`. Its 40th name, `n00039xx`, is
given record 910 and created without error. After the next sync and a remount,
`n00039xx` is still listed in `d` but cannot be opened, and looking it up sets
the volume read-only (`ntfs_iget()` fails through `ntfs_error()`). `ntfsck -n`
exits 4: first the dangling index entry, then the `$MFT` bitmap bit set for a
record not in use. The bitmap line is the last one printed, which is why it was
first read as a leak.

The review's form is shorter, and the file had data in it. Free three names
instead of forty, `mkdir d`, and create `z0`, `z1` and `z2` in it with 30
bytes each. `ntfs_volume_sync()` and the unmount both return 0. After a
remount `z0` and `z1` read back intact; `z2`, which was given record 910, is
the one that is gone.

The device writes to record 910 at that sync show the cause: `n00039xx`'s record
(in use), then the failed create's (`e00846xx`, not in use), then the page around
them with the same stale bytes. The failed create's inode was still alive:

* `__ntfs_create()` writes `$LXUID`, `$LXGID` and `$LXMOD` through
  `ntfs_write_ea()`, which uses attribute inodes for `$EA` and
  `$EA_INFORMATION`; the error path's own `ntfs_attr_remove()` calls add two
  more, for `$SECURITY_DESCRIPTOR` and `$DATA`. An attribute inode stays cached
  after its last `iput()`, since it is hashed and has the file's link count, and
  holds a reference on its base inode until it is evicted.
* So the error path's final `iput()` did not evict the failed file's inode. It
  stayed on the dirty list with its freed copy of the record.
* When record 910 was reused, `n00039xx`'s EA writes asked for record 910's
  `$EA` and `$EA_INFORMATION` and got the cached ones, which are matched by
  record number, type and name only. The writes went into the dead inode,
  re-dirtying it, and the sync wrote it after the new file.

The misrouted EA writes damage the new file even when the overwrite does not
happen. With the dead inode's write suppressed by hand, `n00039xx`'s record has
an `$EA_INFORMATION` of all zeroes beside an `$EA` holding only `$LXUID`. Every
other file's `$EA_INFORMATION` gives 60 bytes, the size of its three entries.
ntfsck does not compare the two and the ABI does not show EAs, so nothing
reported it.

FSKit syncs about every second operation, which might have hidden this behind an
early, harmless write of the freed record. It does not: with a sync after every
create the file is still lost, because the reused file's EA writes re-dirty the
dead inode in the same window.

The allocator, the first suspect, is not involved: instrumenting
`ntfs_mft_record_alloc()` showed no undo path running, and record 910 was
allocated and freed correctly both times.

The fix evicts the record's attribute inodes in the error path before the record
is freed. It is the loop `ntfs_delete()` runs when a file's last name goes, where
the record is likewise freed only after its attribute inodes are gone. Running
it before the free also means no other create can be given the record while
they still match it.

The test is `test_failed_create_record_reuse` in `core/tests/test_faults.c`.
Its first version ran both sequences above. Before the fix, ntfsck exited 4 in
both, `n00039xx` and `z2` were gone, and `z0`/`z1` read back; on a 0.4.2 tree
they failed the same way. With only the dead inode's write suppressed, ntfsck
was clean and every name survived, and the EA check alone failed, on record
910.

Those sequences reach their failed create at the 2 MB allocator wall that
upstream's 18d4d2a3ce75 moves (U13). The allocator backport's own run found
that with it applied, the failing create dies extending `$MFT` before it has
a record. `reuse_fill()` then passed without reaching the bug, and
`reuse_data()` failed on an unrelated ENOSPC. The test now fills the volume
first, as finding 26's does, and pins the record:

1. With MFT records free but no cluster, names go into the root until a
   create takes a record and then fails to split the index.
2. Names go into a folder with index room until `$MFT` has no record left.
3. One of them is unlinked. Its record K is then the only one free.
4. The root's failing name is tried again: it takes K and fails as in 1.
5. The next file must be given K, and the test checks that it was.

Every file in the folder holds 30 bytes. After an unmount, `ntfsck -n` must be
clean and every in-use record's `$EA_INFORMATION` query length must equal its
`$EA` size (`ea_disagreements()`, a scan of the unmounted image, since ntfsck
does not compare them). After a remount every name must be there with its
bytes. Without the fix the test fails, with and without U13 and U14 applied:
ntfsck exits 4, and two files are gone. One is the folder's name that was
given the record freed in step 1, the other the file given K. With the fix,
both trees pass. Filling `$MFT` exposed finding 28, without whose fix step 2
stops early and the test cannot pin a record.

## Finding 28 **FIXED**: on a full volume, a create got ENOSPC while an MFT record was free

Found 2026-11-24, while rebuilding finding 27's test. The search is the same
in 0.4.2.

The search for a free MFT record starts just above the last record it handed
out. Take a 4 MB volume with every cluster in use, where every record from that
start to the end of `$MFT` is in use. Unlink a small file whose record is below
the start, and not in the bitmap byte that holds `$MFT`'s last records, then
create another: the create fails with ENOSPC although that record is free. (A
record in that last byte is found on the search's second pass.) `$MFT` had 780 records allocated, so the bitmap byte that holds
records 776-779 also holds bits for records 780-783, which do not exist and are
zero. The search stops at the first zero bit after its start, bit 780.
`ntfs_mft_record_alloc()` takes it as a new record past the end and extends
`$MFT`, which needs a cluster, so ENOSPC. The free record below the start (475
here) is never reached, because the search wraps round only when it finds
nothing.

With clusters free, the same search grows `$MFT` instead of reusing a free
record, which wastes space but is harmless. On a full volume, deleting small
files does not make room for new ones until something frees clusters, or until
a remount resets where the search starts.

The fix (U19) is the check mainline added in 6d8c197c9992, in v7.1's function:
a found bit at or past the end ends the pass, and the search wraps round. The
test is the probe in `test_failed_create_record_reuse`, step 3: with K the only
free record, a create must be given K. Without the fix it fails with ENOSPC,
with record 475 free, with and without U13 and U14 applied. The probe reaches
the bug only while `$MFT`'s record count is not a multiple of 8 and K lies below
the bitmap byte that holds its last records. The test checks both first, and
fails if a layout change breaks either.

## Phase 2 compressed round trip: CLOSED (2026-09-18)

The last hole in phase 2. Three data-loss bugs had been fixed in the
compressed-write path this week, all upstream's, all verified only by our own
tools -- circular for a format we might misunderstand the same way twice.

Windows' verdict on a folder it had compressed, after twelve files written from
the Mac and its own compressed file modified in place and extended:

    chkdsk /f     -> no problems
    compact       -> win-made.bin  1048592 : 1033728  C   (still compressed)
    certutil      -> win-made.bin, c3-random.bin, c11-overwritten.bin: all match

`win-made.bin` is the row that matters: a Windows-compressed file that our
compressed-write code appended to and overwrote mid-stream, read back by
Windows byte for byte and still compressed. First independent confirmation of
that code path.

## Finding 29 **FIXED**: a write into a hole read back a deleted file's data

Found 2026-11-24 beside the allocator backports. Present in 0.4.2. A
data exposure, and `ntfsck -n` is clean throughout.

Sparse files have holes inside `initialized_size`: Windows' sparse files, disk
images and download managers all make them. A write into such a hole that did
not cover whole clusters got new clusters, and nothing zeroed them. After a
remount the file read back, around the written bytes, whatever those clusters
held before. Measured with 4 KiB clusters: 100 bytes written, 3,996 bytes of a
deleted file around them. With 64 KiB clusters it was 65,436.

Cause, `core/vfs/api.c`: `do_write()` maps the hole with `alloc_range()` and
zeroes nothing there. The pages at the edges of the write then go through
`cached_write()`, whose `read_mapping_folio()` reads each page through the new
mapping, from the disk. The page goes back out with the caller's bytes in the
middle of the old ones. Where a cluster is larger than a page, the pages of it
that the write does not touch are never written at all. A page-aligned 4 KiB
write into a 64 KiB cluster takes the direct path and reads nothing, and still
left 60 KiB. A write just past an `initialized_size` that a truncate left inside
a hole exposed the cluster's bytes below it: `do_write()`'s zeroing of the gap
up to the write had read them off the disk.

Upstream's write path does not read the new clusters. It takes buffered writes
into a hole as delayed allocation (`ntfs_write_simple_iomap_begin_non_resident()`).
The mapping is `IOMAP_F_NEW`, so iomap zeroes the folio around the write instead
of reading it, and `ntfs_zero_range()` zeroes the rest of the first and last
cluster in the page cache. Its direct I/O path allocates at once and zeroes
those two clusters on the device with `ntfs_dio_zero_range()`. The port
allocates at once for every write, so `alloc_range()` now zeroes as upstream's
direct I/O does. It fills one hole at a time and zeroes the hole's first and
last cluster when the write leaves part of that cluster below
`initialized_size`, before anything can read them. `PORT:` comment. Clusters
wholly past `initialized_size` read as zero, and the gap zeroing clears them
before `initialized_size` passes them. So an append costs nothing extra. A
write into a hole costs one more cluster write at each end it leaves unaligned,
as upstream's does.

What counts as new is what was a hole before the allocation, not what
`ntfs_attr_map_cluster()` reports. The first version of this fix trusted the
report, and the independent review found the gap. Without U14, a contiguous
request can come back in two runs: `ntfs_attr_map_cluster()` merges both into
the run list and reports the first alone, so the second looked allocated
already and its cluster was never zeroed. The review's white-box repro asks
for 6 clusters with the hint 4 before the end of the volume, on 0.4.2's
allocator. HEAD left 4,006 stale bytes, the first version 3,996, and this
version none. With the allocator branch the request is not split, so the case
cannot be reached through the public API once U14 lands. The repro needs the
allocator branch's crafted-`$Bitmap` setup and is not in the tree.

The test is `test_hole_write_zeroes` in `core/tests/test_geometry.c`. It runs on
all seven geometries mkntfs can build, because the cluster size decides how the
old bytes get through:

* Every free cluster is filled with `D` through a file that is then deleted.
* Five writes go into the hole of a sparse file: inside a cluster, across two,
  a whole page, from a cluster's start, and just past an `initialized_size` that
  a truncate left inside the hole.
* After a remount, every byte outside the writes must read back zero, and
  `ntfsck -n` must be clean.
* Each write is found on the image afterwards, and the cluster it landed on must
  have held something before. A fill that missed it fails instead of passing.

Without the fix there are 37 failures, and every stale byte is a `D`. With it
there are none. The same holds with the allocator branch's `lcnalloc.c` and
`runlist.c` (U13-U17): 37 failures without the fix, none with it.

### A write that fails part way (fixed 2026-11-24)

The fix above left one path open, and the review measured it. `alloc_range()`
fills every hole in the range before anything is written, and zeroes only the
edges. When a later hole could not be filled (`-ENOSPC`), or the zeroing or a
data write failed, `do_write()` rolled back the sizes only. The clusters mapped
so far stayed under `initialized_size` with their old contents. A write of 299
clusters into two holes, on a volume with 200 free clusters, returned
`-ENOSPC`, and after a remount the first hole read back 36,864 bytes of a
deleted file. `ntfsck -n` was clean. Pre-existing, and the same with the
allocator branch. Upstream does not map ahead of the data: its buffered write
allocates at writeback, and its direct I/O maps one extent per `iomap_begin`
and submits that extent's data before it maps the next, so `-ENOSPC` leaves
nothing of it unwritten. Its `write_iter` rolls back only the sizes, though,
so from reading v7.1 its direct I/O leaves the extent in flight the same way
when that extent's edge zeroing or data write fails. Not reported upstream.

Fix, `core/vfs/api.c`: `alloc_range()` records the ranges it maps in holes.
After each `ntfs_attr_map_cluster()` call a range takes in all that is mapped
from its start, so a second run that the allocator returned without the call
reporting it (no U14) is in it too. For a failed write, `do_write()` hands the
record to `release_holes()` before it rolls back the sizes. For each range,
`forget_range()` takes it out of the page cache without writing anything back:
the pages wholly inside go, and a page that also holds clusters that stay keeps
their bytes, dirty or not, with zeroes over the range. `punch_clusters()` then
makes the range a hole again and frees its clusters. It does the steps of
`ntfs_non_resident_attr_punch_hole()` itself, because that function refuses an
attribute inode, and its closing `mark_mft_record_dirty()` would warn for one.
`PORT:` comments.

The first version wrote the pages back and dropped them, as `cache_sync_range()`
does. The independent review showed the cost where clusters are smaller than a
page. With the device refusing writes for a while, the page that held an
earlier write's dirty bytes, in a cluster that stays, failed to write and was
dropped all the same, and the writeback error went with it. The earlier write
was lost, and a later `fsync()` returned 0.

Before a range's clusters are freed, a page at one of its two ends can still be on
its way to them, for `forget_range()` kept it. The second review found that by
reading. `punch_clusters()` used to wait for the locks of these pages. Since
finding 59 every page that is written holds the lock of the run list, which
`punch_clusters()` takes to make the hole, so it waits there.

Where a range cannot be given back, the file keeps its clusters, zeroed on the
device. When the mapping-pairs update fails after the run list was punched, the
punched runs go back into the run list and the update is tried again, so that
`$Bitmap` and the attribute agree. Only if that merge fails too, for want of
memory, are the clusters left allocated to nothing: zeroed, reported by
`ntfs_error()`, and reclaimed by chkdsk. Upstream's punch hole leaves the hole
in the run list and the clusters allocated, and the next update that succeeds
leaks them. A consistent outcome is logged as a warning, anything else with
`ntfs_error()`, which can take the volume read-only. Both fallbacks were run
with the review's failure hooks in a scratch copy: the holes read zero on the
same mount and after a remount, the file keeps two zeroed clusters, and
`ntfsck -n` is clean. No test in the tree reaches them.

A range never takes in what a call that fails may have left behind. That is
the call's to clean up, which it does since U20, and freeing it here could free
clusters another file has taken since.

Two tests. Each fails without the fix and passes with it, on main's allocator
and with the allocator branch's `lcnalloc.c` and `runlist.c` (U13-U17):

* `test_failed_hole_write` in `core/tests/test_geometry.c`, on all seven
  geometries. The free clusters hold `D`, as in `test_hole_write_zeroes`. A
  write then covers a hole of 8 clusters and 64 clusters more of a second hole
  than are free. After a remount both holes must read zero and be holes again
  (`ntfs_seek_data_hole()`). The free count and the file's allocation must be
  what they were. The first hole's first cluster, which `zero_new_edges()`
  zeroes, must have held `D`, or the case fails as having tested nothing.
  Without the fix, 35 failures, 5 per geometry. The 8 clusters stay allocated
  and 7 of them read back as `D`.
* `test_write_fail_into_hole` in `core/tests/test_faults.c`, the zeroing-or-data
  half of the path, on 4 KiB clusters and on 512-byte ones. After the hole is
  mapped, the device refuses the write's data, and only that: the injector
  fails transfers that begin with the `W` the case writes. The cluster the
  refused data was aimed at must have held `D`. A second file takes a write
  that starts inside its hole and runs past its end, so that the release comes
  before `do_write()`'s truncate. The holes are read on the same mount as well,
  a page at a time through the cache. On 512-byte clusters an earlier write's
  `W` shares the first page and is refused while the fault is armed: it must
  reach the disk, or `fsync()` must say it did not. Without the fix, 18
  failures, 9 per cluster size. On 4 KiB clusters 11 clusters stay allocated,
  the first file's hole reads back 28,672 bytes of `D` and 3,996 of the failed
  write's `W`, and the second file's hole 4,096 and 3,996. The first version of
  the fix fails the earlier write's check, and a release that leaves the page
  cache alone fails the same-mount reads.

Both tests also write a named stream through `ntfs_setxattr()`, the other
caller of `do_write()`. Through the API a stream cannot show the exposure.
`ntfs_setxattr()` writes a whole value into an emptied stream, and
`do_write()`'s truncate back to the empty size frees whatever was mapped. The
stream cases are there to run `release_holes()` on an attribute inode and check
that the volume is clean afterwards. They pass with or without the fix. On an
idle volume only the device fault reaches the release for a stream: the
allocator fills the stream's one hole entirely or, with `-ENOSPC`, refuses it
before anything is mapped. Another file allocating between the calls could
leave it part filled.

`ntfs_attr_map_cluster()` itself, when its mapping-pairs update failed, freed the
clusters (before U14, only the first of two runs) and left them in the run list,
where `release_holes()` could write them into the attribute. Found by reading while fixing this path; it is U20, fixed by
backporting mainline's rollback.

Still open:

* **From reading the code: `ntfs_attr_fallocate()` drops a failed zeroing.** It
  tests `if (err > 0)` after `ntfs_dio_zero_range()`, which returns a negative
  errno, so on an I/O error the clusters it maps under `initialized_size` keep
  their old contents. Same in v7.1. Mainline checks the error.

## Finding 30 **FIXED** (= U18): a compressed block was written over another file

Found 2026-11-24 by reading the code beside the allocator backports, and
reproduced here. Present in 0.4.2, v7.1 and mainline. The U18 row has the
mechanism.

The reproduction uses the `compressed-sparse` fixture:

1. Write 64 files of 8 clusters, fill the rest of the volume, then delete every
   other small file. That leaves 32 gaps of 8 clusters and nothing else free.
2. Rewrite block 1 of `/compressed/text-1m.txt` (2 clusters, compressed) with
   random bytes. They do not compress, so the block is stored raw and needs 16
   clusters.
3. The allocator returned the first 8-cluster gap, `ntfs_write_cb()` wrote
   64 KiB from it, and the write returned 65536.

After a remount the block had 8 of its 16 clusters, so it read as compressed,
and it failed with `-EILSEQ`. The next small file held the block's second half.
`ntfsck -n` was clean.

Before U14 a contiguous request could also come back in two runs, which the
same code wrote from the first cluster too. U14 turns that into a short run, so
the fix has to cover both.

The writer now asks again for whatever the block still lacks, and writes each
run its own part (`ntfs_write_cb_runs()`). A block in several runs is valid
NTFS, and the reader maps it a cluster at a time. Only a concurrent allocation,
or a memory or I/O error, can make a later request in the loop fail, because
the allocator refuses up front unless the whole count is free. As first
committed, the runs were merged into the attribute's run list and looked up
there, and any failure after the allocation punched the block again, leaving
it a hole. Finding 32 changed both: the runs stay in a run list of the block's
own until the old block is punched, and a failure before the punch gives the
new clusters back and keeps the old block.

The test is `test_fragmented_rewrite` in `core/tests/test_compress.c`: the
reproduction above, then after a remount:

* the whole file is compared: the new block, and every other byte unchanged;
* the 32 remaining small files are compared;
* `ntfsck -n` must be clean.

Before the write it checks the free count: the 32 gaps, plus less than one gap
more. After it, the block's 16 clusters are found on the image by their
contents, and must lie in two runs at least. A block that got 16 contiguous
clusters would have tested nothing, and the free count alone cannot rule that
out. Without the fix it fails four ways, on 0.4.2's allocator and on the
allocator branch's. With the fix it passes on both.

Still open, found beside it, not fixed:

* **From reading the code, not reproduced: the compressed reader can see
  device pages older than the last write.** `ntfs_read_compressed_block()`
  reads clusters through the device's page cache (`bd_mapping`). The port's bio
  layer invalidates that cache on every write, but `ntfs_write_cb()` writes
  with `ntfs_bdev_write()`, which does not, before this fix and after it. A
  block written onto clusters whose device pages are still cached from an
  earlier compressed read would then decompress from the old bytes. This
  happens only when the file's own pages have been evicted, since reads are
  served from those first. Nothing on the disk is wrong, and a remount clears
  it.

## Finding 32 **FIXED** (= U21): a compressed rewrite that failed lost the block

Found 2026-11-24 beside finding 30, and reproduced here. Present in 0.4.2 and
v7.1. Mainline has the fix. The U21 row has the mechanism.

The reproduction uses the `compressed-sparse` fixture:

1. Fill the volume until a fresh file cannot get one cluster. That leaves none
   free.
2. Rewrite block 1 of `/compressed/text-1m.txt` (2 clusters, compressed) with
   random bytes. They do not compress, so the block is stored raw and needs 16
   clusters.
3. `ntfs_write_cb()` punched the block, which freed its 2 clusters, and then
   asked for 16. The allocator refused, and the write returned `-ENOSPC`.

After a remount the block read back as 65,536 zeroes where it had held text,
and 2 more clusters were free. `ntfsck -n` was clean.

A device that refuses the block's write loses it as well. In 0.4.2 and v7.1
the write is the last step, after the new clusters are mapped and their
mapping pairs written. A refused write therefore leaves the block mapped to 16
clusters that were never written. Measured: 14 fewer free clusters (2 freed, 16
kept), and `ntfsck -n` clean. From the code, the block then reads back
whatever those clusters held, which can be a deleted file's data, as in
finding 29. Finding 30's fix punched the block again instead, which left a
hole.

The failed write got a second thing wrong. `ntfs_compress_write()` copies the
new bytes into the block's pages before it calls `ntfs_write_cb()`, and it left
them uptodate when that failed. On the same mount the block read back as the
refused bytes, whatever the order of the punch. A later write into the block
took the rest of the block from those pages and put the refused bytes on the
disk.

The fix is mainline's, in both functions:

* `ntfs_write_cb()` asks for the new clusters while the old block still holds
  its own, writes the block to them, and only then punches the old block and
  merges the new runs in. Until then the new runs are kept in a run list of
  their own, because the attribute's run list still maps the old block. A
  failure before the punch gives the new clusters back and leaves the old block
  as it was.
* `ntfs_compress_write()` marks the block's pages not uptodate when the write
  fails, so the block is read from the disk again.

U7's punch of a block that compresses to nothing is unchanged. So are finding
30's allocation loop and `ntfs_write_cb_runs()`, which now looks the runs up in
the new block's run list instead of the attribute's.

A rewrite now needs room for both blocks at once. On a volume with fewer free
clusters than the new block needs, it fails with `-ENOSPC` even when the new
block would have fitted in the old block's clusters. That is mainline's choice
too: reusing them means discarding the old block before the new one is safe.

A write of data to a compressed named stream is still refused, with
`-EOPNOTSUPP` from the punch, which does not handle named streams. It is now
refused only after its block has been allocated and written, and on a volume
without room it gets `-ENOSPC` instead. (Since U22 the refusal comes first,
before anything is allocated: see below.)

The tests are in `core/tests/test_compress.c`:

* `test_full_volume_rewrite` is the reproduction above, on a volume that must
  have no cluster free. The write must fail
  with `-ENOSPC` and leave the free count as it was. The block must read back
  unchanged on the same mount and after a remount, and `ntfsck -n` must be
  clean. A second rewrite follows with one repeated byte, which compresses to a
  single cluster that the block's own 2 could hold. It must be refused the same
  way, which pins the trade-off above. Last, the block is zeroed to count its
  clusters. The free clusters and the block's must come to fewer than the 16
  the first rewrite needs, or the old order would have succeeded and the case
  tested nothing.
* `test_rewrite_write_error` makes the same rewrite with room to spare, on a
  device that refuses the write that carries the block. The device must refuse
  it once, and the new clusters must be given back. A small write into the
  block follows on the same mount. The file must read back as before with only
  that write in it, on the same mount and after a remount.

Before the fix they fail 12 checks, and the old order lets the small rewrite
through. With the new order alone they fail 4: the three same-mount reads, and
the small write that put the refused bytes on the disk. With the page change
alone they fail 12.

### A failure after the punch (fixed 2026-11-25, U22)

The fix above punched the old block out and then merged the new runs in, with
a mapping-pairs update each, as mainline does. A failure between the two lost
the block. That was finding 32's last open path. A block of zeroes written over
one that holds data is punched on its own (U7), and that punch had the same
single update.

Three cases reach it. In each, the file's base record is filled with the
largest resident xattr, so that more mapping pairs need an attribute list, and
with it an extent record. Every read of `$MFT` is refused during the rewrite,
on a fresh mount, so that record cannot be mapped. The update then fails inside
`ntfs_inode_add_attrlist()`, before any mapping pairs are written, and
`ntfs_error()` takes the volume read-only.

* Block 1 of `random-1m.bin`, which is one run of 256 clusters. Taking the
  block out splits the run, so the punch's own update failed. The run list
  kept the hole, and the block read back as zeroes on the same mount. The
  failed update had also rewritten the compressed size, and that reached the
  disk: 983,040 bytes where the runs hold 1,048,576, after a remount too. The
  runs on the disk were still the old ones, so the data read back.
* The same block, rewritten with zeroes. The U7 punch failed the same way,
  with the same results.
* Block 1 of `text-1m.txt`, 2 clusters and a hole, with the free space in
  2-cluster gaps, so that the new raw block lies in 8 runs. The punch
  succeeded, and the second update failed. The block read back as zeroes on
  the same mount and after a remount, with 2 more clusters free and the
  compressed size 8 KiB smaller.

`ntfsck -n` was clean after all three. It does not compare a compressed size
with the runs, and the hole was recorded consistently. The read-only volume did
not keep the hole off the disk. `ntfs_unmount()` skipped its own sync on a
read-only volume, but `ntfs_glue_teardown()` then called `sync_filesystem()`,
and the platform's, unlike Linux's, did not return early for one: it wrote
every dirty inode, the file's record included, and `ntfs_sync_fs()` cleared
`VOLUME_IS_DIRTY`. That was an issue of its own, fixed as finding 33: now
nothing but `VOLUME_IS_DIRTY` reaches the disk at that unmount.

The fix is `ntfs_write_cb_swap()`. The old block's runs are swapped for the new
ones in memory (`ntfs_rl_punch_hole()`, then `ntfs_runlists_merge()`), and the
mapping pairs are written once. If that fails, the run list is put back from a
copy taken first, and the mapping pairs are written again, so that the record
describes the old block again, sizes included. That is what mainline's
`ntfs_attr_map_cluster()` does since 91709ba5d6d7. The old block's clusters are
freed only once the new runs are recorded, and any failure before that gives
the new clusters back. If writing the old pairs back fails too, the record may
map either set of runs or part of one. Then neither set is freed, a leak
rather than clusters that another file can take while a record maps them.
`NVolSetErrors()` flags the volume too, and since finding 33 and U23 that
reaches the disk as `VOLUME_IS_DIRTY`, so Windows runs chkdsk. The
U7 punch goes through the same function, with no new runs. `attrib.c` is
unchanged. `PORT:` comments.

The punch was also what refused a compressed named stream. The swap does not
use it, so `ntfs_write_cb()` now refuses one itself with `-EOPNOTSUPP`, before
anything is allocated. Writing a compressed named stream has never been
tested.

The tests are `test_split_run_update_fails`, `test_zero_block_update_fails` and
`test_fragmented_update_fails` in `core/tests/test_compress.c`, the three cases
above. The rewrite must fail with `-EIO`, and the device must have refused a
read of `$MFT`, or the case tested nothing. Then, on the same mount and after a
remount, the block must read back as it was, and the free count and the
compressed size must not have moved. `ntfsck -n` must be clean. Without the
fix they fail 12 checks on their own, and 7 with finding 33 in: its unmount
no longer writes the hole after the error, so the five checks after a remount
no longer see it, while the same-mount checks still do. With the fix, none.
They check that the run list and the
sizes are put back. Without the second write of the pairs, the zero-block and
fragmented cases fail on their compressed size, the only part of the record the
failed update had changed, and the split case passes: a raw block for a raw
block leaves the size as it was.

The other failure points were driven with hooks in a scratch copy, on the
rewrite and on the U7 punch:

* the copies of the run lists, the mapping of the run list, the punch in
  memory, the merge, and an allocation failing part way through the loop;
* the update failing before it writes anything, and after it has written
  everything, with the second write of the pairs succeeding.

Each left the old block, the free count and the compressed size as they were,
on the same mount and after two remounts, and `ntfsck -n` was clean. The two
cases where the second write of the pairs fails too are the first open item
below.

Still open, not fixed:

* **A failure that comes after the update, or on top of a failed one, leaks
  clusters.** If freeing the old clusters fails once the new runs are recorded,
  the new block is complete and the old clusters leak. If the update and its
  retry both fail, neither set of clusters is freed. In the two shapes the
  hooks made, the block read back as the old data on the same mount and as
  the old or the new data after a remount, and a later write elsewhere did not
  change that. One of them left the new compressed size on the disk with the
  old runs, which `ntfsck -n` does not flag. A record left half written could
  read as neither. `ntfs_error()` takes the volume read-only in both cases, and
  `ntfsck -n` reports a cluster bitmap that differs from the disk's. No order avoids
  the first, because freeing first would let another file take the clusters
  while the old block still points to them. The first takes a `$Bitmap` page
  that cannot be read when it is needed, and the mount reads the whole bitmap
  through the page cache. The second takes two failures in a row.
* **`ntfs_non_resident_attr_punch_hole()` keeps the single-update form.**
  `ntfs_write_cb()` no longer calls it, but the punch hole of `fallocate()` on
  an uncompressed file does. When its mapping-pairs update fails, the run list
  keeps the hole, the old clusters stay allocated, and the sizes may already be
  rewritten. Mainline has the same function.
* **Fixed as finding 33: a volume that an error took read-only was still
  synced at unmount.** The sync wrote every dirty inode and cleared
  `VOLUME_IS_DIRTY`, so Windows was not asked to run chkdsk. Skipping the sync
  alone was not enough: in the review, the dirty inode was then written back
  after `ntfs_put_super()` had freed the volume, and the process crashed.
  Found while measuring this case.
* **No CI test reaches a failure inside the driver other than the update, nor
  an update that fails after it has written pairs.** The device wrapper can
  refuse reads and writes, but the bitmap and the run lists are in memory by
  the time they are used, and the only update failure it reaches comes before
  anything is written. Only the hooks reached the rest.

## Finding 33 **FIXED**: unmounting a read-only volume wrote to it

Found 2026-11-25 while measuring U22, and reproduced here. Present in 0.4.2.
U23 is the upstream half.

`ntfs_unmount()` skips its sync on a read-only volume, but
`ntfs_glue_teardown()` then called the platform's `sync_filesystem()`, which,
unlike Linux's, does not return early for a read-only super block. It wrote
every dirty inode, and `ntfs_sync_fs()` cleared `VOLUME_IS_DIRTY`.

* **A read-only mount of a volume marked dirty.** `VOLUME_IS_DIRTY` is still
  set after a session on this Mac that was cut off mid-write, or one that hit
  an error, and Windows sets it when it flags a disk for chkdsk. The mount
  keeps such a volume read-only ("run chkdsk in Windows") when asked with
  `NTFS_MOUNT_RDONLY_FALLBACK`, as the app always asks. Its unmount wrote
  `$Volume`'s record and its `$MFTMirr` copy with the flag cleared, so Windows
  would not run chkdsk. Measured on `empty.img` with the flag set: 2 device
  writes at unmount, and the flags went from 0x0001 to 0x0000. The same with a
  read-only mount by request, and when the flag made a read-write mount fail,
  since the failed mount's teardown synced as well.
* **A probe.** `ntfs_probe()` mounts read-only by request and unmounts, and the
  extension's check runs it. So in 0.4.2, merely checking a volume marked
  dirty cleared the mark.
* **A read-write volume that an error took read-only.** Its unmount wrote
  whatever was dirty in memory, including what the failed operation had left
  half done, and cleared the flag. U22 measured the cost: a compressed block
  that a failed rewrite had punched out reached the disk as a hole.

The teardown also left the inodes nothing held to `sb_free()`, which evicted
them after `put_super` had freed the volume. Evicting a clean inode does not use
the volume, so this did no harm while the sync came first. Skipping the sync
alone leaves dirty inodes to that eviction, which writes them through
`ni->vol`, and the process crashed.

The fix is in `core/vfs/super_glue.c`, with one change in
`platform/src/inode.c`; U23's is in `core/ntfs/super.c`:

* The teardown of a read-only volume skips the sync. After the sync of a
  read-write volume it tests for read-only again, since an error in that sync
  takes the volume read-only.
* If the mount had ended read-write, so that an error took the volume
  read-only, `ntfs_glue_stop_writes()` sets `VOLUME_IS_DIRTY` and writes
  `$Volume`'s record alone, with its mirror copy, through
  `__ntfs_write_inode()`. It writes the record even when it is not marked
  dirty: the error may have been that record's own write failing part way,
  which leaves the record torn on the disk.
* `NVolSetShutdown()` then makes `__ntfs_write_inode()` and the `$MFT` and
  page-cache writeback refuse, which is how `ntfs_put_super()`'s commits and
  the evictions write.
* The inodes nothing holds are evicted before `put_super`, as Linux's
  `generic_shutdown_super()` does. The platform's `evict_inodes()` now skips
  an inode still held without a warning, as Linux's does, since the volume
  still holds its system inodes then; `sb_free()` reports any left at the end.
* A read-write unmount is unchanged.

Untouched: the read-write cycle and the journal. A read-write session sets
`VOLUME_IS_DIRTY` on its first write and clears it when it syncs or unmounts
cleanly, as upstream's `ntfs_put_super()` does and as 0.4.2 was checked to
match on Windows. The journal is still marked clean on a read-write mount, and
Replay and Close Journal are unchanged. Windows itself does not use this flag
for an unsafe removal, a crash or Fast Startup: in every phase-4 capture of
such a disk (`tools/phase4-capture/captures`, record 3), `$Volume`'s flags were
0x0080 with the dirty bit clear, and Windows marked the disk dirty through the
journal only. So the read-only mounts this fix concerns are of a disk whose
session on this Mac was cut off mid-write, a session that hit an error, or a
disk Windows itself flagged for chkdsk.

The read-write unmount was measured against main, on `empty.img`, in three
sessions: a file written and fsynced; a file written and left dirty for the
unmount; and a directory made, a file written into it with an xattr, renamed
out, and a second file written and deleted. Each unmount made the same device
writes as main's, in offset, length and order (4, 23 and 25 writes). The
images matched byte for byte except for timestamps, in records, in their
index entries, and in the third session in 16 bytes of an index block's slack,
where the deleted file's entry had been.

After an error, the unmount adds nothing to the disk but the flag, and chkdsk
is asked to check what is there. Changes not yet on the disk are lost, as in a
crash, and what is there need not be consistent: see the first item under
"Still open". The old unmount completed the picture by writing everything,
whatever a failed operation had left half done included, and then marked the
volume clean.

What the user sees: after an error of ours, the next mount is read-only, and
the app shows read-only reason 3, whose advice ("Run chkdsk /f in Windows, or
eject it properly there") assumes that Windows set the flag.

The tests are in `core/tests/test_mount.c`:

* `test_ro_unmount_keeps_dirty`: `empty.img`, with `VOLUME_IS_DIRTY` set in both
  copies of `$Volume`'s record, opened four ways: mounted with
  `NTFS_MOUNT_RDONLY_FALLBACK`, mounted with `NTFS_MOUNT_RDONLY`, refused a
  read-write mount, and probed with `ntfs_probe()`. None of them may make a
  device write, the flag must still be set in both copies, and `ntfsck -n`
  must be clean.
* `test_error_ro_unmount`: a read-write mount, a file written and synced, then
  more of it written and a second file created, with no sync. The device
  refuses the next write into `$MFT`, during an fsync, which must fail and
  leave the volume read-only for `NTFS_RO_ERRORS`. The image is copied when
  the fsync has returned. The unmount must then write `$Volume`'s record and
  its copy and nothing else: two device writes, no byte changed outside those
  records, and the flag set in both. The second file's inode is dirty and
  unreferenced at the unmount, so the eviction order is exercised: a teardown
  that skips the sync but evicts after `put_super` crashes here, with a
  segmentation fault, or an abort under UBSan. The test also runs with
  `MallocScribble=1`, so that a quieter use of freed memory is likely to crash
  too.
* `test_errors_rw_unmount`, for U23: x.bin's bit is cleared in `$MFT`'s bitmap
  on the image, so the next create is offered x.bin's record, finds it in use,
  and takes another. The volume stays writable with `NVolErrors()` set. A sync
  and the unmount must both leave the flag set, in both copies, and `ntfsck -n`
  must be clean.
* The whole of `test_mount` counts the warnings that an inode outlived its
  unmount, and there must be none. Evicting before `put_super` without the
  quieter `evict_inodes()` logged 231 of them.

Without the fix they fail 19 checks, 3 of them U23's.
`test_write_fail_midtransfer` in `test_faults.c` passes as before. Its torn
transfer is `$Volume`'s own record, which the unmount now writes whole again.

A consequence for tests that inject an error and then remount: the volume now
comes back marked dirty, and a read-write mount of it is refused unless
`NTFS_MOUNT_RDONLY_FALLBACK` is set (see `docs/TESTING.md`).

Not taken from mainline: its `ntfs_sync_fs()` no longer clears the flag on a
healthy volume either. The flag then stays set on the disk from the first write
until a clean unmount, so a crash or a removal without eject asks Windows for
chkdsk. That is a change of policy, left for a decision of its own.

Still open:

* **Writes after an error, before the unmount.** Left as in 0.4.2 on purpose,
  by the user's decision of 2026-11-26. Stopping them can leave a disk that
  chkdsk must repair where finishing them would not.
  `test_write_fail_midtransfer` (`test_faults.c`) showed it with a barrier that
  refused every write after the error: its sync stopped at the torn write,
  leaving root's index naming a record past the end of `$MFT`, while a sync
  allowed to finish leaves an image that `ntfsck -n` finds clean. Either way
  the dirty mark makes Windows check the disk. None of these paths tests the
  read-only state: the page-cache and `$MFT` writeback test only
  `NVolShutdown()`, which the teardown sets, and `write_mft_record()` tests
  neither. Measured on a volume an error had taken read-only:
  * The rest of the failing operation. In `test_error_ro_unmount` the device
    refused a.bin's record, and the fsync made 8 more writes after it, root's
    index among them. That index names b.bin, whose record never reached the
    disk: `ntfsck -n` reports "Index entry is corrupted" and offers to remove
    the entry.
  * The page cache's background writer wrote another file's dirty page 3 s
    after the error.
  * The last put of a deleted file that was still open freed its record
    through `write_mft_record()`. FSKit's reclaimItem makes that last put.
  * The inode cache's shrink past `NTFS_INODE_CACHE_MAX` writes back each
    dirty inode it drops: 1 write for one dirty inode.
* **The inode cache's shrink can deadlock, before any error.** Fixed, see finding 63.

## Finding 34 **FIXED**: a failed discard of the hibernation image left the volume writable

Found 2026-11-25 by the review of finding 33. Present in 0.4.2. It is in the
port's own code, `core/vfs/super_glue.c`, so it has no U number.

With `NTFS_MOUNT_DISCARD_HIBERNATION`, `ntfs_mount()` discards the saved Windows
session of a hibernated volume that is otherwise clean. It switches the volume
read-write with `ntfs_glue_make_rw()`, which retires the journal, then zeroes
the header of `hiberfil.sys`. When the zeroing failed, a comment said the
read-only decision below would keep the volume read-only. That decision only
names the reason, and nothing switched the volume back:

* With `NTFS_MOUNT_RDONLY_FALLBACK`, as the app always asks, the mount
  succeeded with the volume writable, while the log said "staying read-only".
  `ntfs_volume_get_info()` reported it read-write, with no reason. Measured: a
  create and a write both went through, and 12 device writes followed the
  refused one, among them the hibernation header and `VOLUME_IS_DIRTY`.
* Without the fallback, the mount failed, and its teardown synced the
  read-write volume. With U23 that sync set `VOLUME_IS_DIRTY` on the
  hibernated volume: 2 writes.

The fix puts `SB_RDONLY` back when the zeroing fails. The volume is then
read-only for `NTFS_RO_HIBERNATED`, and nothing more reaches it.

`test_failed_discard_stays_read_only` in `test_mount.c` makes its own
hibernated volume: `empty.img` with a `hiberfil.sys` whose header starts
"hibr". The device refuses the header's write, which the discard makes
straight to the disk. With the fallback, the mount must succeed read-only for
`NTFS_RO_HIBERNATED` and refuse a create and a write with `-EROFS`. Without
it, the mount must fail with `-EROFS`. Either way no device write may follow
the refused one, the header must still read "hibr", and `VOLUME_IS_DIRTY` must
stay clear in both copies. Without the fix the test fails 11 checks.

Still open:

* **The journal stays retired.** Before the zeroing is tried,
  `ntfs_glue_make_rw()` rewrites the journal's two restart pages, or erases
  the whole journal when it cannot parse it, and a failed zeroing puts neither
  back. Windows then resumes onto a journal it did not write.
* **A successful discard hides other errors found at load.** The discard
  clears `NVolErrors()`, which the hibernation check sets to keep a hibernated
  volume read-only. But the `$MFTMirr` comparison (`super.c:1462`) and the
  `$Quota` load (`super.c:1719`) set it too, so a hibernated volume with one of
  those errors mounts read-write once its image is discarded. The review of
  this finding reproduced it: with one byte flipped in `$MFTMirr`'s copy of
  record 3, a mount with `NTFS_MOUNT_DISCARD_HIBERNATION` came up read-write,
  with reason `NTFS_RO_NONE`, and a create succeeded. Without the discard flag
  the same volume stays read-only. Present in 0.4.2; deferred on 2026-11-26.
* **A failed discard leaves its request behind.** `discardHibernation()` in
  `fskit/NTFS/DiskInventory.swift` does not withdraw its one-shot request when
  the unmount or the remount fails, and the request is keyed by BSD name, which
  macOS reuses. A different disk that later gets the same name would have its
  saved Windows session discarded at its first writable mount, without anyone
  agreeing to it. Mount R/W Anyway withdraws its own request for that
  reason. Present in 0.4.2; deferred on 2026-11-26.
* **Discard Session is offered where the discard cannot succeed.** The menu
  offers it for every hibernated disk mounted read-only, but `ntfs_mount()`
  discards only when the disk is not marked dirty and its journal is clean,
  and otherwise does nothing and says nothing. Measured: a hibernated disk that
  is also dirty, or has an unclean journal, or both, stays read-only for reason
  4 with no device write and its header kept, and the user only sees "Still
  read-only". Replay and Close Journal are not offered for a hibernated disk
  either. Present in 0.4.2; deferred on 2026-11-26.

## Finding 36 **FIXED**: the root folder was reported hidden, so disks were missing from the Desktop

Reported in issue #7. Present in every release up to 0.5.0 Beta 1. It is in the
extension, `fskit/NTFSExtension/NTFSItem.swift`.

Windows marks the root folder of every NTFS volume hidden and system, and
`mkntfs` does the same. The extension reports `FILE_ATTR_HIDDEN` as `UF_HIDDEN`,
and did so for the root folder too, whose flags are the mount point's. macOS
leaves a hidden mount point out of the disks it shows: the disk was mounted,
opened from the sidebar and from `/Volumes`, and was missing from the Desktop
and from Finder's Computer window. Measured with 0.5.0 Beta 1 on two copies of
`basic-4k.img`, one with the root's bit cleared on the disk beforehand:
`mountedVolumeURLs(options: .skipHiddenVolumes)` lists that one and not the
other.

Apple's own NTFS driver never reports the root folder as hidden, and ignores a
change to its flags. The extension now does the same:

* `bsdFlags()` leaves `UF_HIDDEN` out for the root folder. Every other hidden
  item is reported as before.
* `fileAttributes()` returns the root folder's attributes unchanged, so
  `chflags` on the mount point succeeds and writes nothing. Without this, a
  program that reads the flags and writes them back would clear Windows' bit on
  the disk.

`FileFlagsTests` pins both, through `fillAttributes()`, the one function that
fills in an item's flags; it fails with either half taken out. `mount-test.sh`
checks the same on a real mount: the mount point is not hidden, and with `--rw`,
`chflags` on it changes neither what it reports nor the attributes on the disk.
Both checks fail on 0.5.0 Beta 1. With a signed build of the fix they pass, on 4
and 64 KiB clusters (macOS 26.6.2, 2026-12-25), and a disk that macOS mounts by
itself is among the visible volumes. Nobody has looked at the Desktop itself.

Still open:

* **Windows recovery partitions show up on the Desktop too.** macOS mounts them
  by itself, because the extension claims their type so that the app's Mount
  button works, and it ignores the attribute that keeps Windows from giving them
  a drive letter. Measured with 0.5.0 Beta 1 on a GPT image laid out like a
  Windows disk: both partitions mounted, read-write. Only the hidden root folder
  kept them off the Desktop: with the fix, macOS lists both among the visible
  volumes.
* **`chflags nohidden` on the mount point, the workaround until now, leaves two
  copies that disagree.** It cleared the bit in the root folder's
  `$STANDARD_INFORMATION` and not in its `$FILE_NAME`, and such a disk stays
  that way. Whether `chkdsk` minds has not been checked.

## Finding 37 **FIXED**: a journal replay left `$MFTMirr` out of date

Found 2026-12-25 while fixing U25. Present in every release up to 0.5.0 Beta 1.
It is in the port's own code, `core/logfile/logfile_replay.c`, so it has no U
number.

The replay copies the MFT records it changed to `$MFTMirr`. It did so for
records 0-3, and wrote one cluster for each, which is right only when a cluster
holds between one and four records:

* **Clusters above 4 KiB: copies left stale.** The mirror holds a cluster's
  worth of records there, up to 64, and the mount that follows the replay
  compares the first 16 (U25). So a replay that changed record 5, the root
  folder, went well, and the volume then came up read-only for errors, on that
  mount and on the next one. ntfs-3g refuses such a volume. Measured with one
  change to record 5: read-only with 64 KiB clusters, read-write with 4 KiB.
* **512-byte clusters: half a copy, and a write past a buffer.** A record is two
  clusters long there. Its copy went into a buffer of one cluster, 512 bytes
  past the end of it, and only the first half reached the disk. This driver did
  not notice, because the mount compares only the bytes a record uses, and those
  fit in the first half. ntfs-3g refuses the volume, because the two halves
  carry different update sequence numbers.

`$MFT` itself was right in both cases. Only the backup copy was not.

The replay now reads the mirror's run list and size before it writes the first
record, then writes every changed record the mirror holds, cluster by cluster.
That is the rule the driver's own MFT writes follow (`mft_no < mftmirr_size`).
If the run list is damaged, it writes no copy at all; before, it used the runs
in front of the damage. Reading the list first also removes a use after free:
the old code read the mirror's record inside the loop over the changed ones,
which can move the table that the loop holds a pointer into.

`test_mirror_keeps_up_with_replay` in `test_logfile.c` replays changes to
records 2, 3, 5, 15 and 16 with 512-byte, 4 KiB, 16 KiB and 64 KiB clusters, and
compares the mirror with `$MFT`, then once more with a damaged run list, which
must leave the mirror alone. Without the fix it fails 9 checks, and under Guard
Malloc it crashes. Checked by hand as well, on fresh volumes with the same four
cluster sizes: a journal with a change to record 3 or 5, mounted with the
replay. All eight mount read-write, twice, and their mirrors equal `$MFT`.
ntfs-3g mounts them, and `ntfsfix -n` and ntfsprogs-plus's `ntfsck -n` find
nothing wrong. All three reject the volumes the old code left with 64 KiB and
512-byte clusters.

The same eight were mounted by macOS itself, through a signed extension in which
a test-only line stands in for the app's Replay Journal button (macOS 26.6.2).
All came up writable after the replay, and again after a remount. With 0.5.0
Beta 1's code the volumes with 16 and 64 KiB clusters and a change to record 5
came up read-only both times.

Still open:

* **A volume replayed by an earlier version keeps its stale copies**, and with
  clusters above 4 KiB it stays read-only until something else rewrites them.
  The app points to `chkdsk /f`; whether that repairs a copy past the first four
  was not tried.
* **A crash between a record and its copy** can leave one of the first 16 stale,
  at any cluster size, and the next mount is then read-only for errors. Linux's
  driver writes the two the same way. Nobody has reported it.

## Finding 38 **FIXED**: with clusters under 4 KiB, a healthy disk could come up read-only

Found 2026-12-25 by running `mount-test.sh --rw` on a volume with 512-byte
clusters. U26 is the cause, in upstream's code.

When `$MFT`'s allocation ended inside a 4 KiB page and that page had to be
written, the sync returned `-EIO` and the volume counted as having errors. What
followed depends on the version:

* **0.4.2:** the unmount cleared the dirty mark all the same, so the next mount
  was read-write.
* **0.5.0 Beta 1:** since U23 a volume with errors stays marked, so the next
  mount is read-only until `chkdsk` or Mount R/W Anyway clears the mark.

Which volumes:

* **512-byte and 1 KiB clusters:** every one that `mkntfs` formats. Its `$MFT`
  has 27 records and grows by 16, so it always ends three records into a page.
  Through macOS, Beta 1 left a fresh volume read-only after three saved files.
* **2 KiB clusters:** once the disk has been nearly full, when `$MFT` grows by
  one cluster at a time.
* **4 KiB and larger, the usual size:** never.
* Whether Windows makes such an `$MFT` was not checked.

No file was lost in any run.

`test_mft_ends_mid_page` makes files one at a time, with a sync after each, on
fresh volumes with 512-byte and 1 KiB clusters and on nearly full ones with
those and with 2 KiB. No sync may fail, the next mount must be read-write, every
file must read back, and `ntfsck -n` must be clean. It checks that the last page
was partly allocated on the way. Without the fix it fails 10 checks, and the
syncs that fail are exactly the ones with a record in such a page.

Checked by hand as well: a random workload on eight volumes with 512-byte to 4
KiB clusters (8,688 syncs, 1,016 remounts), and through macOS with a signed
build (26.6.2), 36 mounts with a file saved in each for all three small sizes.
Every mount was read-write and every file was right.

Still open:

* **The same function can read a run list that has been freed.** With 512-byte
  clusters it still uses the run-list element after dropping the lock, and a
  create that extends `$MFT` at that moment replaces the list. Mainline has
  fixed this (81fe702ff176). It is not backported, and it has not been seen
  here.

## Finding 39 **FIXED** (= U27): replacing a file on a full disk could lose it

Found 2026-12-25, while fixing the renames of finding 26. Present in every
release up to 0.5.0 Beta 1.

Most programs save by writing a new file and renaming it onto the old one.
Upstream's `ntfs_rename()` deletes the old file's name first and then gives that
name to the new file, which needs space:

* the new file has two names for a while, so its MFT record needs room for a
  second `$FILE_NAME`, or an extent record;
* deleting an entry from the folder's index and adding one can need another
  index block. An entry in an upper block is replaced by the next name in order,
  which may be longer.

When there was none, the rename failed and the old file was gone. Measured with
4 KiB clusters, every replacement on a fresh copy of a full volume:

| what is missing | replacements | refused before | old file lost | refused now | old file lost |
|---|---|---|---|---|---|
| a cluster; names of 10-40 characters | 440 | 2 | 2 | 0 | 0 |
| a cluster; names of 6-250 characters | 628 | 3 | 3 | 0 | 0 |
| a cluster and an MFT record; files of 500 bytes | 440 | 440 | 440 | 440 | 0 |

After a failure with Beta 1, the name was still in the folder and led to
nothing. 0.4.2 loses the file too.

`ntfs_rename_over()` now does this in another order: the new file gets its
second `$FILE_NAME`, the old name of the new file is deleted, and only then does
the folder's entry change hands, where it is. The first two steps can run out of
space, and are undone if they do. The last one needs none. One free MFT record
is enough, however many names the two files have.

One visible consequence: the name keeps the upper and lower case it had, as on
APFS. `mv new README.TXT` onto `readme.txt` leaves `readme.txt`.

The tests are `test_full_volume_names` and `test_full_volume_many_names`
(finding 26).

A power cut in the middle leaves what it left before. Checked by hand with the
power cut after each write of 17 replacements and renames, 166 cuts: both
versions left the same, and the old or the new contents were always whole under
one of the two names.

Still open: a failure of the last step, which takes a disk error, leaves the two
files sharing the name. It is reported as an error.

## Finding 40 **FIXED**: a name typed in another case could not be deleted or renamed

Found 2026-12-25 while testing finding 39's fix. Present in every release up to
0.5.0 Beta 1. It is in the port's own part of `core/vfs/namei.c`, so it has no U
number: in Linux these operations get the name as it is stored.

Looking a name up ignores upper and lower case, as in Windows. Deleting and
renaming looked for the name exactly as typed, except for names that Windows had
written. With `readme.txt` made on the Mac, through macOS:

| done through macOS | 0.5.0 Beta 1 | now |
|---|---|---|
| delete `README.TXT` | No such file or directory | deleted |
| rename `README.TXT` to `other.txt` | the same, and the disk is read-only | renamed |
| rename `new` onto `README.TXT` | No such file or directory | replaced |
| rename `README.TXT` to `ReadMe.TXT` | the same, and the disk is read-only | renamed |
| remove the folder `folder` as `FOLDER` | No such file or directory | removed |
| rename a hard link `a` onto `b`, another name of the same file | File exists, the disk is read-only, and `a.ntfstmp` is left behind | nothing changes, as POSIX has it |

0.4.2 does the same. These operations now find the name first, as a lookup does,
and go on with the stored spelling (`ntfs_lookup_uname()`).

The test is `test_changes_in_another_case` in `test_names.c`.

## Finding 41 **FIXED** (= U28): with 512-byte clusters, a small file could lose its end when it grew

Found 2026-12-26 by random work on full volumes of every cluster size. Present
in every release up to 0.5.0 Beta 1, in upstream's code.

It takes a small file whose data is still in its MFT record, an extended
attribute on it (a named stream), and a disk with 512-byte clusters and one of
them free. When the file grows past its record, U28 moves the file's data out by
the length of the attribute, into one cluster, and goes on as if it were still
in the record. With 594 bytes of data and an attribute of 60:

* **0.4.2:** the volume goes read-only for the session. After the next mount,
  all but the first 512 bytes of the file are gone. If it was to grow to between
  937 and 960 bytes, the file cannot be opened at all.
* **0.5.0 Beta 1:** the volume goes read-only, also on the next mount. The file
  on the disk is intact, because nothing is written after an error (finding 33).

With larger clusters the data fits into one, and nothing was lost.

Without the check, finding 42's fix would have made this worse. An attribute
that grows reaches the same loop, and there the file would have lost its end
without any error.

The same loop had a harmless effect on any disk. When an attribute grew, it
could move the file's data out of the record without updating the size that the
folder keeps, and `ntfsck -n` complained: 32 times in 60 random runs on a volume
with room, and not once now.

`test_full_volume_small_clusters` lets the data of a file grow to 945, 974 and
1,094 bytes, and an attribute of it, with one cluster free. The growth has to
work or be refused with ENOSPC, with every byte in place, also after a remount.
Through macOS, with a signed build and 512-byte clusters, three such files get
"No space left on device" and the disk stays writable; with Beta 1 the second
attempt takes it read-only.

## Finding 42 **FIXED**: an extended attribute that could not be replaced was lost

Found 2026-12-26, from random work on full volumes. Present in every release up
to 0.5.0 Beta 1. It is in the port's own `ntfs_setxattr()` (`core/vfs/api.c`).

macOS keeps a file's color label, its download mark and the like in extended
attributes, which are named streams on NTFS. To replace one, `ntfs_setxattr()` emptied the stream and
then wrote the new value. When the disk had no room for it, the old value was
gone, and a new attribute was left behind empty. The volume stayed writable, so
nothing else pointed to it.

Measured with old and new values of up to 40,000 bytes and up to five clusters
free: with 4 KiB clusters, 133 of 150 refused replacements lost the old value,
in 0.4.2 and in Beta 1 alike. Through macOS with Beta 1, three of three did.

Now the new value is written first, and what is left of a longer one is cut off
afterwards. Only the write needs space, and when it fails the old value is still
there. A stream made for a new attribute is removed again. In 549 refusals on
volumes with 512-byte, 2 KiB and 4 KiB clusters no value was lost, and through
macOS all three old ones stay.

A stream that Windows has encrypted or compressed is refused before anything is
changed. Replacing a compressed one failed before as well.

The test is `test_full_volume_attribute` in `test_faults.c`: old and new values
of six sizes, from none to 40,000 bytes.

Still open: a disk error partway through the write can leave the start of the
new value in front of the rest of the old one.

## Finding 43 **FIXED**: a file written to while its name changed could be damaged

Found 2026-12-26 with several threads at work, while checking the fixes of
findings 39 to 42. Present in every release up to 0.5.0 Beta 1. Port only: the
kernel's VFS holds the file's `i_rwsem` for both, but `core/vfs/api.c`, which
stands in for the VFS, locked only the folders for a change of names.

A file's names are in its MFT record, next to its data and its extended
attributes. When one thread renamed a file while another set an attribute on it,
both moved things about in the same record. Within a tenth of a second the
driver found the record corrupt and took the volume read-only. 0.4.2 still wrote
the record afterwards. In 40 runs with it, the file could not be opened after the
next mount in 3 and had the wrong contents in 1; 6 more crashed or hung. When the
file was being replaced, the rename could also wait for good, for an attribute
that was being set or for a flush of the file.

Deleting, renaming, replacing and linking now take the lock of the file itself
as well, after those of the folders. `rmdir` and renames exclude each other: a
rename locks two folders in the order of their numbers, a removal always the
outer one first. With that, 127,000 attributes and name changes in three mixes,
one of them on a full disk, ran without an error, and so did 171,000 replacements
of a file that was being flushed (before: hung after 27 to 59, in 3 of 3 runs).

The kernel's VFS also refuses to rename a folder onto the one it is in. Without
it the driver locked that folder twice, and the call never came back. It now
fails with `ENOTEMPTY`. Whether macOS passes such a rename on is not checked.

`test_in_children` in `test_names.c` covers the three mixes and the folder, each
in a process of its own. Without the change all four fail, in each of three runs,
with Beta 1's code too.

## Finding 44 **FIXED** (in part = U39): an attribute set on a new file while its folder was listed took the volume read-only

Found 2026-12-26, like finding 43. Present in every release up to 0.5.0 Beta 1.

An extended attribute is a stream with an inode of its own. Writing it locked
that inode's `mrec_lock`, but the change is made in the file's record. Listing a
folder with details, as Finder does, and `ntfs_getattr()` read that record under
the file's `mrec_lock`, so nothing kept the two apart. The reader found a record
that was half changed ("Attribute list wasn't found", "type 0 is corrupt"), and
that error took the volume read-only. The file itself was not damaged.

It happened when the record overflowed into a second one, for which a few
attributes or one long one are enough. One thread made new files with 100 to 600
bytes and four attributes, another listed the folder: read-only after 1 to 75
files, in 6 of 6 runs, with 0.4.2, Beta 1 and the code of that day. The same when
the other thread only asked for the file's details. With nobody looking, 77,000
files and more went through.

Everything that reads or changes the value of an attribute now takes the file's
`mrec_lock` (`base_of()` in `core/vfs/api.c`). With that fixed, two more ways to
the same error showed, both in the Linux code (U39):

* **Symbolic links that had been renamed.** Their entry in the folder does not
  say what kind of link they are (finding 51), so the listing read the link
  itself, without its lock: read-only after 126 and 3,282 changes to such links.
  It now uses what the driver remembers of the link. In four runs with 75,750 to
  142,044 changes there was no error.
* **Files that Windows compressed.** A block that is rewritten goes to another
  place, and the file's record was changed for that without its lock: read-only
  after 899 blocks. With the lock, 38,110 blocks and 1.7 million listings went
  through.

`ntfs_vfs_parent_ino()`, for `..` and for a folder that is moved, also read the
folder's record without its lock. It takes it now, as upstream's export code does
since 0d9dc4ba9089 (mainline, 2026-11-18).

Tests in `test_threads.c`: "new files with attributes in an open folder" and
"links in an open folder" fail in 8 of 8 runs without the fix they are for, "a
compressed file in an open folder" in 6 of 8.

## Finding 45 **FIXED** (in part = U34): flushing a file while its folder was listed could hang the volume

Found 2026-12-26, like finding 43. Present in every release up to 0.5.0 Beta 1.

Listing a folder with details held the folder's `mrec_lock` and took each file's
in turn (`readdir_actor()`, port only). Flushing a file holds the file's and
takes the folder's (`ntfs_inode_sync_filename()`, `ntfs_vfs_fsync()`). When they
met, each waited for the other for good, and with them everything else that
needed the folder.

The extension flushes a written file when it is closed, and Finder lists with
details, so copying files into a folder that is open in Finder could get there.
The same calls against Beta 1's library, without a mount: 5 of 6 runs hung, after
2.8 to 11.4 seconds and 196 to 921 files. With a listing every 5 ms it took 0.2
seconds and 50 files.

A sync of the whole volume had the same problem with a rename that replaces a
file: the rename locked the folder and then the file it replaces. That hung in 3
of 3 runs, with Beta 1's code and that of the day, after 93 to 849 renames. The
rename also waited, with all its locks held, until nobody used the attributes of
that file, and a sync does. This part is the Linux code (U34).

Now all of them take the `mrec_lock`s in one order, from a file to the folder it
is in, and from there outwards. It is written down at the top of
`core/vfs/api.c`:

* `ntfs_readdir()` collects up to 16 KB of names, and looks at the files after
  the driver has let go of the folder. The names cannot change in between,
  because the folder's `i_rwsem` is held all the time. The next batch goes on from
  the very entry where the last one ended (`ntfs_same_way()`).
* A rename takes the locks of the files first, then those of the folders, an
  inner one before an outer one.
* The attributes of a deleted file are let go of after the locks, and without
  waiting for whoever still uses them (`ntfs_cleanup_deleted_inode()`).

With this, 1,206 to 1,300 files were copied into a folder while it was listed
1,684 to 1,917 times, in 12 seconds, and 339,778 renames went through next to
7.67 million syncs. A version of the platform layer that notes in which order
each thread takes its locks found no two that contradict each other, in seven
runs with everything mixed.

Tests: "a copy into an open folder", "two copies into an open folder" and "a file
replaced during a sync" in `test_threads.c`. Each fails in 8 of 8 runs without
the part of the fix it is for. Two cases in `test_bigdir.c` are for the batches, in
a folder that is damaged. In `test_names_out_of_order` the driver cannot find the
entry where the last batch ended, and has to walk there. Without that, 1,209 of
1,500 names were missing. In `test_names_twice` it finds another entry with the
same name, and going on from there the listing did not come to an end. A folder
that is in order never needs the walk: 0 of 1,316 times in 1,638 listings.

## Finding 46 (not fixed): a file's record can run out of attribute numbers

Found 2026-12-26 from renaming one file over and over. The Linux driver numbers
attributes in the same way.

Every attribute in an MFT record has a 16-bit number of its own, and each rename
adds a name with the next one. After 65,536 the numbers start again, without a
look at which are in use. For a file whose attributes fill more than one record,
the driver then finds the wrong one of two with the same number and takes that
for damage: the volume goes read-only, and `ntfsck` finds the file's list of
attributes wrong. The contents could still be read after the next mount. A file
with a single record is not affected here. Few files get that many new names or
attributes in their life.

## Finding 47 **FIXED** (= U29): two threads that wrote files could hang the volume

Found 2026-12-26 by a review of the changes above, like findings 48 to 51. All
five are in the vendored source and in every release up to 0.5.0 Beta 1.

`__ntfs_write_inode()` writes the records of a file that has more than one while
it holds the file's `extent_lock`, and needs the page of `$MFT` they are in.
`ntfs_write_mft_block()` held such a page and took the `extent_lock` of every
file with a second record in it. When the two met, both waited for good, and so
did everything else that wrote.

Two threads did what a copy does, each in a folder of its own: create, write, set
two or three attributes, flush. They hung in 3 of 3 runs, after 128 to 3,537
files, with Beta 1's code and that of the day. One thread that copied and one
that synced now and then could be enough (1 of 6 runs). In macOS the first case
is two copies to the same disk at a time.

Fixed with upstream's 76bc14c7097f (mainline, 2026-06-05): writing `$MFT` leaves
such second records alone, since `__ntfs_write_inode()` writes them anyway. The
same two threads now copied 103,888 to 105,321 files in 30 seconds, in 3 of 3
runs, and with a sync every 2 ms as well.

Test: "two copies into one folder" in `test_threads.c`, which hangs in 7 of 8 runs
without the fix.

## Finding 48 **FIXED** (= U30): a sync while a file grew or shrank could take the volume read-only

`ntfs_non_resident_attr_expand()` replaced a file's run list, the map of its
clusters, without holding the lock for it. A page of the file that was written out
at that moment found no cluster ("Write beyond allocation"). The volume went
read-only, and what had not been synced was lost.

A program that writes a log was enough: one thread added 1 to 300 bytes at a time
to a file, another synced every 2 ms. Read-only after 2 to 4 syncs, in 7 of 7 runs
with Beta 1's code and that of the day, within a tenth of a second. Large files,
new files and a database that grew page by page went through 10 seconds of the
same without an error. On a real mount with Beta 1 it did not come up: 655,772 such
pieces and 218 syncs in 15 seconds, and 65,807 and 199 with 512-byte clusters, went
through.

Fixed with upstream's changes: the lock is held while a file grows (768c6f5fab58)
and while it shrinks (the part of 91709ba5d6d7 that U20 had left out). Port only:
when a file is cut short just before one of its pages is written, that page is
left out, and this is not an error. The log then took 15.4 million writes and
1,281 syncs in 10 seconds.

Tests in `test_threads.c`: "a file that grows during a sync", and the same with
512-byte clusters. Without the lock for growing both fail in 8 of 8 runs, without
the port's part the second does, and without the lock for shrinking it does in 1
of 8.

## Finding 49 (not fixed, = U31): deleting a file with an object ID damages the list of object IDs

Windows gives a file an object ID when a shortcut to it is made, among other
things, and keeps a list of them in `$Extend\$ObjId`. When such a file is deleted
here, its entry is taken out and the block it was in is written.
`ntfs_delete_object_id_index()` then marks the block dirty, so it is written once
more. `ntfs_ib_write()` leaves the block the way it goes to the disk, with the
last two bytes of each 512 replaced by a check value, and the second time these
are taken for the contents.

On a volume with 150 such files, 4 were deleted. Of the 146 entries that were
left, 16 or 17 were wrong, with Beta 1's code and the current one. A list that is
short enough for its MFT record is not affected. The files themselves are not
touched. What can be lost is the way from a shortcut to a file that has been
moved. `ntfsck` does not look at the list. Not tried with `chkdsk`.

Upstream restores the block after writing it since 5b6eedd7cc29 (mainline,
2026-07-06).

## Finding 50 **FIXED** (= U32): a file whose record was full could not grow

Found 2026-12-26 while the renames on full disks were tested (finding 26). Present
in every release up to 0.5.0 Beta 1, and in Linux.

When a file grows, the map of its clusters needs more room, or has 8 bytes less,
because the file is sparse for a moment and its header is longer then. What does
not fit goes to another record. But the first part stayed where it was even when
no byte was left for it (`ntfs_attr_update_mapping_pairs()`).
`ntfs_mapping_pairs_build()` then returned `-EINVAL`, and the volume went
read-only.

The sizes have to fit exactly. Of 5,760 files that were written, given two
attributes and then made longer by a hole, 16 did it, with names of 128 to 131
characters. The other ways to write a file and other numbers of attributes went
through, with one exception. Large files on a disk of 110 GB, 140 MB each and
without a hole, failed once in 121. It came up once more in the random runs for
findings 44 to 48, in about 20 million operations.

Now the driver looks at how many bytes the next run of clusters takes
(`ntfs_next_run_mp_size()`). When there is no room even for that, this part of the
map moves to a record that has some. Only the `$MFT` keeps its own where it is.
With this, none of the 5,760 files failed, and none of 1,620 large ones.

Test: `test_grow_with_a_full_record` in `test_alloc.c`, both ways. Without the fix
both fail at the first name that fits.

## Finding 51 (not fixed, = U33): a renamed symbolic link loses its reparse tag

A name in a folder's index says what kind of link a file is. Finding 23 made
`__ntfs_create()` write that. A new name for an existing link does not:
`ntfs_new_file_name()`, and `__ntfs_link()` upstream, leave it 0. Renaming,
moving or hard-linking a symbolic link here therefore writes a name without it,
in the MFT record and in the index. macOS does not look at it, so the link goes
on working there. By finding 23, Windows then lists the link as an empty file.
Not tried on Windows for this case.

## Finding 52 **FIXED**: flushing a folder could let go of somebody else's lock

Found 2026-12-26 while reading the code for finding 45. Port only, in every
release up to 0.5.0 Beta 1.

`ntfs_fsync()` locked a folder and then called `ntfs_dir_fsync()`, which locks it
itself. The second lock was refused, which nobody looked at, and at the end both
were released. The second release let go of the lock of whoever had it by then,
so a name could be added or removed in the middle of a listing. One thread flushed
a folder, one listed it and one made changes to it: in 4 of 8 runs a change came
in the middle of a listing, and the other 4 hung.

The folder is now locked once. Test: "a folder flushed while it is in use" in
`test_threads.c`.

## Finding 53 **FIXED** (= U37): a file whose first part was one cluster read as zeros after it

Found 2026-12-26 by random operations on one file, with one thread. Present in
every release up to 0.5.0 Beta 1, and in Linux.

The map of a file's clusters can be in several parts, in several MFT records. Each
says which cluster is its last. When the first part said cluster 0, the driver
took that for a file with a single part. The other parts were then missing from
the map in memory whenever the file was loaded. Reading gave zeros from the second
cluster on, without an error, and the next write there failed and took the volume
read-only. The data stayed on the disk, and is read right again with the fix.

A first part of one cluster comes about when the file's record is almost full and
the file has holes. Of 180 random sequences 6 got there, with 1 to 8 clusters that
read as zeros.

The clusters that a part describes now decide, not the number of the last one. The
check that the whole map is in memory left such files out as well
(`ntfs_attr_map_whole_runlist()`). On a damaged disk, where the other parts are
missing, the driver now refuses to change the size of the file.

Tests in `test_alloc.c`: `test_first_extent_of_one_cluster`, 5 failures without the
fix, and `test_first_extent_alone` for the damaged disk.

## Finding 54 **FIXED**: a sync could crash the extension

Found 2026-12-26 with several threads at work. Port only, in 0.4.1, 0.4.2 and
0.5.0 Beta 1.

`for_each_dirty_mapping()` in the page cache let go of a file before it had taken
its last look at it. When the file left the memory at that moment, it looked at
memory that was free, or in use for something else. The extension crashed, and
with it the disk went away.

It lets go of the file last now. Test: `test_destroy_during_sync` in
`test_pagecache.c`. It crashed in 5 of 6 runs without the fix.

## Finding 55 **FIXED** (= U38): the locks of a file were set up when it could be found already

Found 2026-12-26, like finding 54. In the vendored source, in every release up to
0.5.0 Beta 1, and in Linux.

When a file comes into memory, its inode first goes where it can be found, and
then its locks and its counter of users were set up. Writing a page of `$MFT` looks
for the owners of all the records in it. If it found the file between the two, it
took a lock that was then set up again under it. The lock was free for the next
one to take, and the counter was off by one for good.

A wrong counter came up in most runs with everything mixed. What it can do is let
two threads change a file's record at the same time. That was not seen on its own.

The locks are set up before the inode can be found. Test: "files loaded while
$MFT is written" in `test_threads.c`, which sees it in 16 of 20 runs.

## Finding 56 **FIXED** (= U36): an attribute that several threads asked for was loaded several times

Found 2026-12-26, like finding 54. In the vendored source, in every release up to
0.5.0 Beta 1, and in Linux.

An attribute in memory has an inode of its own. While it was being read, another
thread that asked for it did not find it and made one more. A change to the
attribute then went to one of the two, and whoever had the other one worked with
what had been there before.

Three threads read an attribute of each of 1,000 files at the same moment, and it
was then removed. For 165 to 267 files, asking for it afterwards gave an input/output
error instead of "no such attribute". Set again, it took the volume read-only at
the 16th and at the 69th file.

The second thread now waits until the first has read the attribute. An attribute
that cannot be read is taken out first, so that whoever waits tries for itself.
That also goes for the index of a small folder, which used to leave one more inode
in the cache whenever it was opened.

Test: "an attribute opened by several threads" in `test_threads.c`, which failed in
6 of 6 runs without the fix.

## Finding 57 (not fixed): a program that changes a folder while it reads it can miss files

Found 2026-12-26 on a real mount. Port only, in `ntfs_readdir()` (`core/vfs/api.c`),
in every release up to 0.5.0 Beta 1.

A large folder is read in parts. Where the next part starts is counted in bytes
from the start of the list, so a name that is added or removed before that point
moves it. A program that reads the names and deletes each file as it goes misses
others: of 1,000 files 491 were left, of 5,000 files 2,451, with Beta 1 and with the
current code. On the Mac's own disk none were left. With 100 files the first part
holds them all, and `rm -r` and `find -delete` left none in any case. In the same
way a file that is there all the time can be listed twice, or not at all, while
others come and go.

The driver can go on from a name instead: it keeps the one it stopped at with the
open file, as in Linux. `ntfs_readdir()` has no open file that stays from one call
to the next. To fix it, the name that belongs to a position has to be remembered,
and when that name is gone the list has to go on with the one after it. The driver
takes that for the end of the list.

## Finding 58 (not fixed, follows from a decision): Finder tags cannot be stored, and `cp` reports an error

Found 2026-12-26 on a real mount. Port only, in every release up to 0.5.0 Beta 1.

An extended attribute with a colon in its name is refused with EINVAL, because
Windows does not allow one in the name of a stream (`PORTING.md` §6, and "xattr
name containing a colon" in `test_names.c`). macOS uses such names for the tags of
a file (`com.apple.metadata:_kMDItemUserTags`) and for the address it was
downloaded from (`com.apple.metadata:kMDItemWhereFroms`).

Copying a file that has one, `cp` writes the contents and the other attributes, but
says "Invalid argument" and ends with an error. `ditto` and `rsync -E` leave no
copy. Copying with the Finder was not tried.

To keep them, the colon would have to be written as another character that Windows
allows. On Windows servers macOS itself does that, with characters from the private
range of Unicode (Samba's `vfs_fruit` manual). It changes the decision, so it is left
open.

## Finding 59 **FIXED**: a page on its way to the disk could land in another file

Found 2026-12-26 by the independent review of the fix for finding 48. Port only, in
every release up to 0.5.0 Beta 1.

To write a page of a file, the driver looks up its clusters and then writes to
them. In between, the file could be cut short and its last clusters given to
another file. The page then overwrote that file's data. Only the page in which the
file ends is still written after a cut, and the driver's pages have 4 KB, so it
takes clusters smaller than that. A disk with the usual 4 KB is not affected. The
same goes for an extended attribute that gets a shorter value.

It was never seen on its own. With 0.3 ms put between the two steps, another file
got foreign data in 3 of 3 runs. In 3 of 3 runs with a longer way to the lookup
the volume went read-only, because the page was taken for one beyond the end.

Now the lock of the run list is held until the page is on the disk. Whoever takes
clusters away from a file needs it, so the clusters cannot have another owner
before. None of up to 34,489 rounds went wrong with delays of 0, 0.3 and 2 ms.
Adding to a file while another thread does nothing but sync got slower by a tenth
to a third. Copying, reading, listing and deleting did not.

Test: `test_cut_during_a_page_write` in `test_alloc.c`. It cuts the attribute short
while the device has the page, and fails in 3 of 3 runs without the lock.

## Finding 60 **FIXED** (= U40): a file that was closed could be lost when the disk was pulled out

Found 2026-12-26 in the sweep for finding 50. In the vendored source, in every
release up to 0.5.0 Beta 1, and by reading in Linux.

Extended attributes, which macOS gives most files, and long names fill a file's
MFT record. It then has more records, and a list that says what is in which. When
a file is closed, the extension flushes it: its data, its attributes and its
records. The list was not among them. The page cache wrote it a little more than a
second later, like anything that has changed. If the disk was pulled out before
that, or an error made it read-only, the file was there, but could not be opened:
"Corrupt attribute list", an input/output error. `chkdsk` was not tried.

80 files with names of 1 to 240 characters were written and flushed, and then the
disk was gone. With 0.4.2 and Beta 1 all could be opened as long as they had no
more than two attributes. With three, 39 could not, those with names from 124
characters on. With four it was 52, from 85 characters on, with five 67, with six
79, and with seven all 80. That is when the disk goes at once or within a second:
after one second all 12 of 12 files with seven attributes were lost, after one and
a half none.

On a real mount (macOS 26.6.2) files with seven attributes were written and closed,
and the disk's contents were copied at once and up to 0.8 seconds later. With
Beta 1 none of 24 could be opened in the copy, and all 6 of those copied after two
seconds could. With the fix all 60 were complete.

The list is now written along with the records (`ntfs_write_attr_list()`), for a
file as well as for the folders it is in. All files can be opened now, with up to
seven attributes and on two cluster sizes. So can those that were added to folders
of up to 80,000 files. During an unmount the list is left alone: it has been
written then, and the thread that lets go of it would wait for itself.

Tests: `test_closed_file` in `test_crash.c`, 16 failures without the fix, and
`test_change_during_unmount` in `test_alloc.c`, which hangs without the exception
for the unmount.

## Finding 61 **FIXED**: a sync read a file's record while another program changed it

Found 2026-12-26 by random work of three threads: one of 64 runs of 15 seconds
turned the volume read-only ("LCN >= nr_clusters in mapping pairs array"). Port
only, by reading in every release up to 0.5.0 Beta 1.

To write a page of a file, the driver looks up its clusters. The map of them, the
run list, is read from the file's MFT record a part at a time, when it is first
needed. A program that reads or writes the file keeps others from changing it
meanwhile. A sync, and the page cache's own thread, do not, and could read the
record while an attribute in it was being added or moved. In 32 runs they read
4,878 parts of run lists that way. In the run that failed the driver saw that what
it had read was no run list. One that is wrong and looks right would send the page
to the wrong place; that was not seen. Linux takes the lock of the record here.
The port cannot wait for it with the page locked, since others lock a page while
they have the record.

Now a page's clusters are looked up before the page gets dirty
(`ntfs_vfs_map_page()`), by the one who is allowed to read the record. The same 32
runs read none when they wrote pages.

Test: `test_sync_while_a_record_changes` in `test_alloc.c`. It locks the record of a
file, spoils it, and puts it right again after a sync has had time to write a page.
Without the fix the volume goes read-only.

## Finding 62 **FIXED** (= U41): a file could not be opened after it lost names during a sync

Found 2026-12-26 by random work of three threads: one of 56 runs of 15 seconds
turned the volume read-only ("Base inode 0xc9 contains corrupt attribute").
`ntfsck` then said "Corrupt attribute list entry in MFT record 201", and the file
could not be opened under any of its names. The test fails the same way with 0.4.2
and with 0.5.0 Beta 1.

A file whose names and attributes do not fit in its MFT record has an attribute
list, which says in which other records they are. When enough of them are gone the
list goes too, and `ntfs_attr_record_rm()` gave its clusters back, removed it from
the record and then let go of the inode the list has in memory. That inode only goes
with its last reference, and a sync takes one to all that it is going to write. Two
things could happen until the sync was done:

* The file gets a list again, because it gets more names. It found the old inode,
  which was still in the hash and still said that the list has clusters of its own.
  The new list went to a page of that inode. The record kept a list of zeroes, and
  the page was thrown away with the inode.
* The sync writes the old list. Its clusters were free by then, and can be another
  file's: in the test 4,096 bytes of one are overwritten.

The fix for finding 60 did not cause this. It has a sync take hold of a file's list
once more, though, and would have made this a little more likely.

Now the inode leaves the hash first and its pages are dropped, which waits for one
that is being written. Only then are the clusters given back.

Checked under load, too, with a build that compares the list in each record with the
one in memory: in 80 runs of 6 seconds, mostly links, renames and syncs, 12 had a
wrong list in a record before the fix, and none has now. Most of these are put right
by the next change of the file, which is why the damage was so rare.

Test: `test_list_replaced_during_a_sync` in `test_alloc.c`, which holds the inode of
the list as a sync does. Without the fix all 20 names of the file are lost, and so
are the 4,096 bytes of the other file.

## Finding 63 **FIXED**: the inode cache could crash the extension, or hang the disk

Port only (`iput()` in `platform/src/inode.c`), and in every release up to 0.5.0
Beta 1. The hang was recorded on 2026-11-26, as an open point of finding 33.

The driver keeps up to 4,096 inodes that nobody uses any more
(`NTFS_INODE_CACHE_MAX`). When one more came in, `iput()` dropped the oldest, there
and then: on the stack of whoever called it, with the locks that caller had.

**The crash.** Found 2026-12-26 by the review of findings 50, 60 and 61. An
attribute that has been read has an inode of its own in the cache, which holds the
inode of its file. When it was dropped, the file's inode came into the cache, so
`iput()` dropped the next one, further down on the same stack. With one attribute's
inode for each file, that went on through the whole cache. About 2,100 files were
enough for the 512 KB of stack that the extension's threads have. Files that were
downloaded in Windows are like that, since they carry a mark
(`Zone.Identifier`), and so are symlinks. Files made by this driver have more
attributes, which breaks the chain.

It took files that macOS had let go of. macOS does that by itself, because it
keeps a fixed number of files in memory for all disks together. On a real mount
(macOS 26.6.2, a test copy of the code before the fix) 4,000 such files were copied
from the disk, a program looked at 600,000 other files on the Mac, which took 18
seconds, and the next copy crashed the extension: "Thread stack size exceeded due to
excessive recursion". It happened again with 2,500 files. The disk was gone from
the Mac. It could be mounted again, read-write, and `ntfsck -n` found nothing. 5,000
symlinks that were made and then listed went through, since macOS still had them.
With the library, reading 4,700 such files one after the other was enough: 0.4.2,
Beta 1 and the code before the fix crash at file 4,092.

**The hang.** Dropping a changed inode writes it, and that needs the lock of its
folder's record. The thread could have that lock already, further up. Measured on
main (`bfd3eb1`): creating more than 4,096 files in one directory, each written to,
with no sync in between, hung at about file 4,096, with no progress for 60 s and 2 s
of CPU in 10 minutes. It did not need that many changed ones, as was written here
first: two of one folder among the oldest did. Up to Beta 1, a request for an
extended attribute that is not there also left an inode in the cache. With 20
changed files in a folder and no sync, the volume hung at about the 8,100th such
request. Since the fix of finding 56 none is left.

Measured 2026-12-26, with the library before the fix. In one folder the everyday
jobs of one thread went through: copies of 9,000 and 40,000 files with the flush at
close that the extension does, new files with three attributes each, and 9,000
changed times, attributes, renames and deletions. A copy without that flush hung at
file 963 with Beta 1 and at 1,476 with the later code, and not at all with a sync
every 500 files. Two threads in one folder of 5,000 files were worse. One looked
files up, the other changed their times, and a sync ran next to them: most runs hung
within about a second.

One thread is enough when folders are nested. Making a tree with 20 folders to a
level and two files in each, flushed at close, hung after 2,474 folders and files. A
tree of 800 folders went through, and one of 9,000 with a sync every 500 folders and
files. So did 20,000 nested folders without files, and 9,000 folders side by side.
The thread waited for a lock that it held itself, or for an inode that it was just
loading itself.

On real mounts the hang was not seen. A test copy of the extension counted how often
a thread would have waited for itself. There were none while 8,420 folders with
16,840 files were copied, none with a second program reading the system's files at
the same time, and none while 9,000 nested folders were made, archived, copied,
renamed and deleted. The cache did drop changed files in that last run, 7,899 of
them, so nothing ruled it out there.

**The fix.** `iput()` only puts an inode into the cache. `shrink_inode_cache()` cuts
the cache back to its size at the end of each public call, when the thread has no
lock any more. A listing does it after each entry, too, because one call can go
through any number of files. It has only the `i_rwsem` of the folder then, which
dropping an inode never takes.

With it the 4,700 files, 5,000 links, the tree of 9,000 folders, the copy of 40,000
files without a flush and the two threads in one folder all go through. On the real
mount the copies went through with 4,000 and with 2,500 files. A stress test with
room for only 40 inodes, so that they are dropped all the time, had nothing wrong in
48 runs (18.1 million operations by three threads), and the lock checker found no
cycle in 24 more. Listing, copying, looking up and writing take as long as before.

Checked by `platform_inode` (`test_lru_cap`, `test_lru_chain`) and by four cases of
`threads`. With the old way put back, the first three fail in every run. The fourth
sees whether the cache has a limit at all: it fails in every run when one of the
places that cut it back is left out.

## Finding 64 **FIXED** (= U42): the name of an attribute was freed while it could still be looked at

Found 2026-12-26 by the review of the fix for finding 63. In the vendored source, in
every release up to 0.5.0 Beta 1, and in Linux up to its current version, by reading.

An attribute of a file, such as its download mark, has an inode of its own in
memory. Whoever opens an attribute goes through the inodes of that file and
compares names. When the driver let go of such an inode, `__ntfs_clear_inode()`
freed the name first, and the inode left the hash later. A thread that looked for
an attribute of the same file in between compared with freed memory. It could crash
if macOS had taken that memory back by then.

That was not seen. With Guard Malloc, which takes freed memory away at once, three
threads that read one attribute of each of 60 files crashed in 3 of 3 runs, with
room for 40 inodes in the cache.

The name is now freed along with the inode, in `ntfs_free_big_inode()`, when nobody
can find it any more. The same 3 runs went through, with a million reads each.

Test: `test_name_of_a_dying_attribute` in `test_alloc.c`, which finds 3 of 5 names
gone without the fix. It runs with `MallocScribble=1`, which overwrites freed
memory.

## Finding 65 (not fixed): a sync can return before a file that leaves the memory is written

Found 2026-12-26 by the same review. Port only (`snapshot_inodes()` in
`platform/src/inode.c`), and in every release so far.

When the cache lets go of a changed inode, it marks it first and then writes it. A
sync of the volume leaves out what is marked, so it can return before that write is
done. If the disk is pulled out at that moment, the last change to the file is
missing, although the sync said that all was written. An unmount is not affected,
since no other call is at work then.

Not seen on its own: in 1,300 rounds of a sync next to a thread that pushed changed
files out of a cache of 40 inodes, nothing was missing. With 1 ms put between the two
steps it was, in 75 of 200 rounds with 5 changed files and in 173 of 200 with 30.
Linux has no such gap, because it does not let go of an inode as long as it is
changed.

## Finding 66 **FIXED**: the app could not mount a disk with 4096-byte sectors

Reported 2026-12-27 (issue #24) for an NTFS partition on the internal SSD of an
Apple Silicon Mac. Port only, and in every release up to 0.5.0 Beta 1.

A disk takes whole sectors only. On most disks that is 512 bytes, and the driver
never asks for less. On a disk with 4096-byte sectors it does: for the first 512
bytes of the boot sector, for the header of a page in the journal, and for one
file record at a time, which has 1,024 bytes on some of these disks. The app's
device (`fskit/Bridge/ntfs_bdev_fskit.m`) refused such requests. The first of them
comes from the probe, which then failed, so macOS gave the disk to its own driver,
which only reads. Nothing on the disk was changed.

No test could see it. The tools and the tests have a device of their own
(`platform/src/bdev_file.c`), and that one completed such requests without a word.
So `test_geometry` passed from 2026-09-14 on, and the README, the website and the
release notes said that these disks work.

Now `ntfs_bdev_read()` and `ntfs_bdev_write()` make whole sectors out of any
request, for every device (`platform/src/bdev_blocks.c`). A device refuses anything
else, in the tests as in the app. To write part of a sector, the driver reads the
sector, changes it and writes it back, and keeps other writes to the disk out
meanwhile. The journal code, which called the device directly, goes through these
functions too.

Correcting only the probe would have been worse than the bug. On a volume with
records of 1,024 bytes, as in the report, the first write of a record then failed
and turned the volume read-only. What had been written was lost, and `ntfsck` found
errors.

Measured on 2026-12-29 with real mounts (macOS 26.6.2, images attached with
`hdiutil attach -blocksize 4096`). With Beta 1, the message from the report and
Apple's driver. With this fix and the one for finding 67, volumes with records of
1,024 and of 4,096 bytes and with clusters of 4 and 64 KiB mount read-write. Three
programs at once wrote 356 files and folders each to every one of them. After two
unmounts and mounts all of it was right, no request had been refused, and
`ntfsck -n` was clean. Replaying a journal works as well. The volumes were made with
`mkntfs`. A disk formatted by Windows, or the disk from the report, has not been
tried.

**Still refused:** a volume whose sectors are smaller than those of its disk, which
is what a copy made sector by sector from a normal disk is. Before, the probe would
have claimed it and the mount refused it. Now the probe refuses it, so that macOS
can offer it to Apple's driver. That did not mount it in our test either.

**`diskutil` does not work on these disks if they have a GPT.** It fails to unmount,
eject and mount a volume that the extension serves, and `diskutil unmountDisk`
reports success although the volume stays mounted. The cause is in macOS. Its
storage service (`storagekitd`) only touches a volume whose file system it knows by
name, and macOS does not name file systems from other makers to it. Then it looks at
the disk itself (MediaKit), and with 4096-byte sectors it does not recognise NTFS.
On disks with 512-byte sectors it does, and on a disk with an MBR the type of the
partition is enough. `umount`, the calls of the app's menu and the one that the
Finder's library uses do not need that service. All of them work, and so does
`hdiutil detach` for an image.

Tests: `test_bdev.c` for requests of any size, also side by side, on a device that
takes whole sectors only. Section 14 of `test_geometry.c` makes the calls of the app
on such a device, for four volumes, and counts what was refused. In the last case of
`test_threads.c` several threads work on one. For a real mount,
`mount-test.sh -b 4096`, which fails with Beta 1.

## Finding 67 **FIXED** (= U43): large folders on disks with 4096-byte sectors and clusters above 4 KiB

Found 2026-12-29 while testing the fix for finding 66. In the vendored source. In
the releases it needs an image file with such a volume, because the app could not
mount the disks (finding 66).

A folder with many names is a tree of index blocks of 4,096 bytes, which refer to
each other by number. When a cluster is larger than an index block, these numbers
count units of 512 bytes, whatever the sector size of the disk. The driver counted
sectors. With 512-byte sectors that is the same.

Measured with 4096-byte sectors and clusters of 32 KiB. In a folder of 300 files with
the right numbers, the driver listed all 300 and could open 1 of them. Creating a
file there turned the volume read-only. The other way round, `ntfsck` could not read
the large folders that the driver made: "VCN (1) is different from expected VCN (8)".

Windows takes clusters above 4 KiB by itself for disks from 16 TB on. The unit is the
one from upstream 15b7bc4067bf, which was checked with a volume from Windows; ntfs3
and ntfs-3g use the same.

Test: section 14 of `test_geometry.c`, on two volumes with clusters of 32 and 64 KiB.
