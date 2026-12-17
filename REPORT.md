# What local APFS guarantees to a file index

Native results for macOS 15.8.3 on Apple silicon, tested at commit `dd275e21b08bcb5712d58f088b308efd1fcf9787` in
[this run](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50051051696), twice without a failed check. Each time: 465 observed, 381 pass, 16 unsupported. Later commits change only documentation and when the workflow runs.

Each statement is marked by where it comes from: **documented** (Apple's manual pages or SDK
headers), **observed** (these runs), **model** (arithmetic or an injected condition) or
**inference**. An observation holds for the tested system and volumes only.

## Main findings

1. **The 64-bit file ID is a sound identity on local APFS.** The volumes report a capability that
   Apple documents as "object IDs on this file system are persistent and not recycled". No ID came
   back in 3,000 create and delete cycles per volume format, and IDs survived a remount.
   Birth time is not an identity: ordinary calls can change it.
2. **Events alone can leave a deleted file in an index.** If a file had a second hard link earlier,
   deleting its last name produced no event (0 of 144 reported, against 48 of 48 for files that
   never had one). After a remount the same delete was reported. An index that remembers which
   files had a second name, and checks them again, recovered every time.
3. **Recovery from a saved event ID worked** for every other tested change, and usually re-read only
   the places that changed. It needs a cursor taken before the scan, and a marker file to know when
   the replay has caught up: `HistoryDone` alone is too early.
4. **`getattrlistbulk` returns everything an index needs** without a call per file. One flag also
   says that a file has no extended attributes at all, which avoids most attribute reads.
5. **An exclusive rename protects the destination, not the source.** If another program swaps the
   source first, the wrong file moves. This can be detected afterwards, not prevented.

## What was tested

GitHub `macos-15` runner: macOS 15.8.3 (24H241), Darwin 24.6.0 arm64, Apple M1 (Virtual), 3 cores,
7 GiB, SDK 15.5 (24F74), Apple clang 17.0.0. An ordinary user, without extra permissions.

| Label | Volume | Event history |
|---|---|---|
| `ci` | Case-insensitive APFS image, mounted hidden | none offered |
| `cs` | Case-sensitive APFS image, mounted visibly | yes |
| `browse` | Case-insensitive APFS image, mounted visibly | yes |
| `host` | A temporary folder on the runner's own volume | yes |
| `benchN` | Case-insensitive APFS image with N files | not used |

Identity, attribute and bulk cases ran on `ci` and `cs`, event cases on the first four. A hidden
image has no event history, so `ci` can only be scanned again. Those cases are recorded as
`unsupported`, not as a pass.

Complete runs:

| Commit | Run | Records |
|---|---|---|
| `dd275e2` | [50051051696, attempt 1](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50051051696/attempts/1) | 465 observed, 381 pass, 16 unsupported |
| `dd275e2` again | [50051051696, attempt 2](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50051051696/attempts/2) | 465 observed, 381 pass, 16 unsupported |
| `00aaad1` | [50047689000, attempt 1](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50047689000/attempts/1) | 468 observed, 376 pass, 14 unsupported |
| `b122194` | [50045568385, attempt 1](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50045568385/attempts/1) | 405 observed, 328 pass, 14 unsupported |

Two earlier runs failed on recovery cases. Both failures were real gaps in the recovery rules, a
case-only rename and the folder of a silently deleted file. The rules below include the corrections.

## A. Identity and names

| Case | Expected | Observed |
|---|---|---|
| `A.identity.reuse-attempt` | unknown | 3,000 cycles per format: no ID reused, each higher than the last |
| `A.identity.remount` | ID kept | Volume UUID, file ID and birth time kept. A deleted file's ID did not come back |
| `A.rename.*` | ID kept | Kept within a folder and across folders |
| `A.replace.*` | New ID | New ID at the same path, at another path, and after saving through a temporary file |
| `A.identity.birth-time-mutable` | unknown | Setting an older modification time moved the birth time back, and `setattrlist` sets it directly |
| `A.identity.clone` | New ID | New ID, but birth time and attributes are copied |
| `A.identity.path-vs-fd` | unknown | `st_gen` is always 0 for an ordinary user. The published kernel source hides it on purpose |
| `A.identity.path-from-id` | Follows the file | `fsgetpath` found a renamed file, and gave `ENOENT` after deletion, also with a new file at the old path |
| `A.hardlink.*` | One object | Same file ID for all names. `ATTR_CMNEXT_LINKID` differs per name, but is documented only for the duration of a mount |
| `A.hardlink.former-marker` | unknown | Nothing tells a file that once had a second name from one that never did |
| `A.rename.exclusive-occupied` | Refused | `EEXIST`, both files untouched |
| `A.action.rename-source-race` | unknown | After a swap, `RENAME_EXCL` moved the wrong file |
| `A.action.descriptor-write-stays-bound` | Bound | A write through an open descriptor never reached the file that replaced the path |
| `A.symlink.rejected` | Refused | `O_NOFOLLOW` checks only the last component. `O_NOFOLLOW_ANY` also refuses a link in a parent folder |

**References.** The probe's reference holds the volume, file ID, birth time and an index generation.
It accepted a rename, and rejected a replacement made before or after it was issued, and any
reference from an older index generation. The birth time only helps against a reused ID, which was
never observed here, and it makes the reference refuse the right file if its birth time changes
(**inference**). Looking up the ID only when the reference is issued bound it to the replacement
(`A.reference.negative-on-demand-issue`). The ID has to be the one the index already stored.

**Names.**

| Pair | Case-insensitive APFS | Case-sensitive APFS |
|---|---|---|
| Composed and decomposed accent | same name | same name |
| Upper and lower case, also accented | same name | different |
| `ß` and `ss`, `ﬁ` and `fi`, `ſ` and `s`, Kelvin sign and `k`, `ς` and `σ` | same name | different |
| `ı` and `i` | different | different |

Both formats keep the spelling they were given. Colon and backslash are legal at this level, and
invalid UTF-8 is refused (errno 92). A simple case-insensitive comparison does not reproduce these
rules, so ask the volume instead of folding names in the program (**inference**).

## B. Extended attributes

| Case | Observed |
|---|---|
| `B.xattr.states` | Absent, empty, malformed and oversized values can be told apart, and reads were byte-exact |
| `B.xattr.denied` | `EACCES` for a read-only mode, `EPERM` for an immutable file, also through a descriptor opened earlier |
| `B.xattr.size` | Every size up to 16 MiB worked. A size-dependent limit was not found |
| `B.xattr.timestamps` | A write changes the change time only |
| `B.exit.single-value-replacement` | No mixed value in over 70,000 reads per format during rewriting, and no damage after 25 killed writers per format |
| `B.authors.*` | Two processes using `flock` through different hard links lost none of 800 updates. Without the lock an update was lost |
| `B.authors.lock-does-not-cover-replacement` | A lock belongs to the file, not the path. Checking the path again after locking detects a replacement |
| `B.exit.*-holder` | The lock was free again after the holder exited or was killed |
| `B.xattr.copy` | Kept by `cp`, `cp -p`, `cp -c` and `ditto`. Lost by `cp -X`, `rsync -a` and saving through a new file |

The killed writers show what happens when a process dies. They say nothing about power loss.

## C. Events and recovery

**Live events.** Every required change named the path it touched, on all four volumes. Flags add up
over the life of a file, so a later event can still say `Created`. Read an event as "look here",
never as "this happened". A new hard link reports the new name and the folder, not the other name,
so the other entry must be found by file ID.

**The silent delete.** How often the operation was reported, over both runs:

| Operation | Never linked | Once linked | Never linked, after remount | Once linked, after remount |
|---|---|---|---|---|
| write | 8 of 8 | 8 of 8 | 6 of 6 | 6 of 6 |
| chmod | 8 of 8 | 8 of 8 | 6 of 6 | 6 of 6 |
| xattr-set | 8 of 8 | 8 of 8 | 6 of 6 | 6 of 6 |
| rename | 8 of 8 | 8 of 8 | 6 of 6 | 6 of 6 |
| delete | 8 of 8 | 0 of 8 | 6 of 6 | 6 of 6 |
| replace-by-rename | 8 of 8 | 8 of 8 | 6 of 6 | 6 of 6 |
| delete-with-folder | 8 of 8 | 8 of 8 | 6 of 6 | 6 of 6 |

The kernel source creates an event for this delete and marks it as the last hard link, so it is
lost later (**inference**). Deleting the whole folder is reported through the folder.

**Recovery after a stop.** A new process compared the volume UUID and history UUID, replayed from
the saved event ID, read the named places again, and compared the result with a fresh scan.
Ranges cover both runs on the volumes with history.

| Changes while stopped | Replays | Scope | Events | Entries re-read | Folders listed | Entries in full scan | Reconcile ms | Full scan ms | Wrong rows | Wrong rows, naive | Wrong rows, with recheck |
|---|---|---|---|---|---|---|---|---|---|---|---|
| none | 6 | none | 1 | 0 | 0 | 1063 | 0.0 | 8.52 to 12.83 | 0 | 0 | 0 |
| ordinary | 6 | path | 8 | 11 | 1 | 1065 | 0.44 to 1.39 | 8.14 to 21.74 | 0 | 0 | 0 |
| rename | 6 | path | 12 | 66 | 2 to 3 | 1064 | 1.45 to 2.57 | 12.4 to 21.21 | 0 | 0 to 1 | 0 |
| parent | 6 | path | 7 to 8 | 60 | 3 | 1014 | 1.13 to 3.01 | 12.88 to 18.85 | 0 | 0 | 0 |
| hardlink | 6 | path | 6 | 14 | 0 | 1014 | 0.46 to 1.31 | 7.88 to 19.55 | 0 | 2 | 0 |
| former-link | 6 | none | 1 | 0 | 0 | 1013 | 0.0 | 8.29 to 12.85 | 2 | 2 | 0 |
| short-link | 6 | path | 3 | 3 | 0 | 1012 | 0.06 to 0.13 | 8.5 to 12.15 | 1 | 1 | 0 |
| burst | 6 | path | 7049 to 7068 | 5001 | 0 | 3512 | 169.14 to 307.65 | 29.76 to 84.41 | 0 | 0 | 0 |
| revoke | 6 | path | 2 to 3 | 3 | 0 | 3460 | 0.16 to 0.47 | 29.47 to 71.03 | 0 | 0 | 0 |
| restore | 6 | path | 2 | 55 | 2 | 3512 | 0.9 to 4.85 | 30.09 to 76.24 | 0 | 0 | 0 |
| mmap | 6 | path | 2 to 3 | 2 | 0 | 3512 | 0.11 to 0.14 | 29.67 to 69.51 | 0 | 0 | 0 |
| changed-during-checkpoint | 6 | path | 3 | 3 | 0 | 3513 | 0.16 to 0.74 | 29.14 to 56.55 | 0 | 0 | 0 |
| changed-during-checkpoint (late cursor, control) | 6 | none | 2 | 0 | 0 | 3513 | 0.0 | 28.44 to 40.79 | 3 | 3 | 3 |
| remount | 2 | full | 7 | 3515 | 41 | 3515 | 122.26 to 165.14 | 42.06 to 66.17 | 0 | 0 | 0 |

- **Naive** reads only the named path. It leaves wrong rows after a case-only rename, where the old
  spelling still opens the file, and after hard-link changes. The correct version checks the stored
  spelling and looks up other names by file ID.
- **Recheck** also reads every file known to have, or to have had, a second name. The index must
  remember this, or take it from the hard-link flag and file ID of an event.
- **Late cursor** is the control: an event ID saved after the scan misses what changed during it.
- In 35 of 80 replays, events for earlier changes arrived after `HistoryDone`. Creating a marker file
  and waiting for its event closed that gap.
- After the burst, reading 5,001 places one by one took longer than a full scan of 3,512 entries. Switch to
  a scan above a limit.
- A remount reports a mount event, which the probe answers with a full scan. Reading only the named
  places would also have been correct here, but nothing changed the volume while it was detached.
- Right after 2 of 10 remounts of a visible image, over all runs, macOS offered no history UUID. The
  probe then scanned fully, which was correct. Whether waiting a moment would help is not tested.

**When a full scan is needed:** another volume UUID, a missing or changed history UUID, a saved ID
newer than the current one, dropped events at the root, wrapped IDs, a moved root, a mount event, or no
`HistoryDone` before the deadline. Events dropped below one folder need only that folder scanned. The different volume, missing history, moved root and mount were
exercised. The others are **model** tests with injected conditions.

## D. Bulk metadata

`getattrlistbulk` on both formats. The numbers count entries with a valid value, and entries equal
to an independent `lstat` or single-file read.

| Attribute | Files | Folders | Other | Equal to reference |
|---|---|---|---|---|
| `CMN_DEVID` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_FSID` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_OBJTYPE` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_OBJID` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_OBJPERMANENTID` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_PAROBJID` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_CRTIME` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_MODTIME` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_CHGTIME` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_ACCTIME` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_OWNERID` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_GRPID` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_ACCESSMASK` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_FLAGS` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_GEN_COUNT` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_DOCUMENT_ID` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_USERACCESS` | 47/47 | 1/1 | 2/2 | no reference |
| `CMN_FILEID` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_PARENTID` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMN_ADDEDTIME` | 47/47 | 1/1 | 2/2 | no reference |
| `DIR_LINKCOUNT` | 0/47 | 1/1 | 0/2 | 0/1 |
| `DIR_ENTRYCOUNT` | 0/47 | 1/1 | 0/2 | no reference |
| `DIR_MOUNTSTATUS` | 0/47 | 1/1 | 0/2 | no reference |
| `FILE_LINKCOUNT` | 47/47 | 0/1 | 2/2 | 49/49 |
| `FILE_TOTALSIZE` | 47/47 | 0/1 | 2/2 | 49/49 |
| `FILE_ALLOCSIZE` | 47/47 | 0/1 | 2/2 | 49/49 |
| `FILE_DATALENGTH` | 47/47 | 0/1 | 2/2 | 49/49 |
| `CMNEXT_PRIVATESIZE` | 47/47 | 1/1 | 2/2 | no reference |
| `CMNEXT_LINKID` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMNEXT_CLONEID` | 47/47 | 1/1 | 2/2 | no reference |
| `CMNEXT_EXT_FLAGS` | 47/47 | 1/1 | 2/2 | 50/50 |
| `CMNEXT_RECURSIVE_GENCOUNT` | 47/47 | 1/1 | 2/2 | no reference |
| `CMNEXT_CLONE_REFCNT` | 47/47 | 1/1 | 2/2 | no reference |

For `DIR_LINKCOUNT` the one folder compared differed from the `lstat` link count. An index does not
need it.

`EF_NO_XATTRS` in `CMNEXT_EXT_FLAGS` is **documented** as "the file has no extended attributes". It
never hid an attribute, not even an empty one. It cannot say which attribute exists, so a file with
any attribute still needs a read. It stays off after the last attribute is removed, which costs one
needless read.

**Warm timings.** Five repeats in rotating order, with nothing else running. All modes produced
identical inventories. One file in 100 has the tag, one in 20 another attribute.

| Files | Mode | Median ms | Range | Median, `dd275e2` again | Median, `00aaad1` | Median, `b122194` | Metadata calls | xattr reads | Peak MiB |
|---|---|---|---|---|---|---|---|---|---|
| 1,000 | names, `readdir` | 0.51 | 0.51 to 0.53 | 0.50 | 0.67 | 0.57 | 0 | 0 | 2.5 |
| 1,000 | names, bulk | 0.53 | 0.51 to 1.50 | 0.61 | 0.67 | 0.59 | 24 | 0 | 2.5 |
| 1,000 | identity, `readdir` + `fstatat` | 1.73 | 1.69 to 6.80 | 1.88 | 2.31 | 1.95 | 1,013 | 0 | 2.5 |
| 1,000 | identity, bulk | 0.63 | 0.62 to 0.68 | 0.71 | 0.82 | 0.71 | 24 | 0 | 2.5 |
| 1,000 | identity + tag, `readdir` + `fstatat`, read every file | 8.42 | 8.29 to 12.77 | 8.31 | 10.38 | 9.07 | 1,013 | 1,002 | 2.5 |
| 1,000 | identity + tag, bulk, read every file | 7.14 | 6.99 to 7.67 | 7.05 | 8.82 | 8.11 | 24 | 1,002 | 2.5 |
| 1,000 | identity + tag, bulk, read only flagged files | 1.10 | 1.09 to 1.12 | 1.19 | 1.51 | 1.29 | 24 | 60 | 2.5 |
| 1,000 | same, through a descriptor | 1.47 | 1.46 to 1.49 | 1.70 | 1.92 | 1.62 | 24 | 60 | 2.5 |
| 10,000 | names, `readdir` | 4.96 | 4.95 to 5.08 | 6.94 | 6.13 | 5.13 | 0 | 0 | 2.5 |
| 10,000 | names, bulk | 5.21 | 5.18 to 5.65 | 7.59 | 6.25 | 5.29 | 206 | 0 | 2.5 |
| 10,000 | identity, `readdir` + `fstatat` | 17.15 | 17.11 to 19.74 | 20.71 | 20.28 | 17.31 | 10,122 | 0 | 2.6 |
| 10,000 | identity, bulk | 6.42 | 6.35 to 6.52 | 7.57 | 7.40 | 6.72 | 206 | 0 | 2.5 |
| 10,000 | identity + tag, `readdir` + `fstatat`, read every file | 87.33 | 86.28 to 170 | 109 | 94.44 | 87.73 | 10,122 | 10,020 | 2.6 |
| 10,000 | identity + tag, bulk, read every file | 76.49 | 76.21 to 79.77 | 89.96 | 76.81 | 76.42 | 206 | 10,020 | 2.5 |
| 10,000 | identity + tag, bulk, read only flagged files | 12.42 | 11.96 to 14.47 | 15.28 | 14.35 | 12.52 | 206 | 600 | 2.5 |
| 10,000 | same, through a descriptor | 15.64 | 15.37 to 15.84 | 17.44 | 18.51 | 15.88 | 206 | 600 | 2.5 |
| 100,000 | names, `readdir` | 145 | 130 to 193 | 172 | 194 | 248 | 0 | 0 | 2.6 |
| 100,000 | names, bulk | 134 | 80.31 to 815 | 99.03 | 185 | 156 | 2,042 | 0 | 2.5 |
| 100,000 | identity, `readdir` + `fstatat` | 205 | 181 to 1,449 | 239 | 317 | 341 | 101,220 | 0 | 2.6 |
| 100,000 | identity, bulk | 101 | 82.13 to 105 | 94.48 | 131 | 170 | 2,042 | 0 | 2.5 |
| 100,000 | identity + tag, `readdir` + `fstatat`, read every file | 2,097 | 1,892 to 2,266 | 2,310 | 2,692 | 3,804 | 101,220 | 100,200 | 2.6 |
| 100,000 | identity + tag, bulk, read every file | 2,124 | 2,037 to 7,494 | 2,628 | 3,749 | 4,282 | 2,042 | 100,200 | 2.6 |
| 100,000 | identity + tag, bulk, read only flagged files | 1,106 | 939 to 1,557 | 1,239 | 1,546 | 1,960 | 2,042 | 6,000 | 2.6 |
| 100,000 | same, through a descriptor | 1,030 | 952 to 1,171 | 1,253 | 1,556 | 1,973 | 2,042 | 6,000 | 2.6 |

Compare modes within a tier, not with other machines. At 100,000 files the virtual machine no longer
kept everything cached, so the ranges are wide and the gain from the flag is smaller. Memory stays
flat because nothing is stored.

**After a remount.** One sample each, and the host may still cache the image. These are not
cold-disk timings, and the spread between runs is too large to rank the modes.

| Files | Mode | ms | ms, `dd275e2` again | ms, `00aaad1` | ms, `b122194` | Metadata calls | xattr reads | Peak MiB |
|---|---|---|---|---|---|---|---|---|
| 1,000 | identity, `readdir` + `fstatat` | 36.42 | 29.28 | 36.14 | 20.20 | 1,013 | 0 | 2.6 |
| 1,000 | identity, bulk | 40.67 | 12.02 | 41.10 | 15.36 | 24 | 0 | 2.5 |
| 1,000 | identity + tag, `readdir` + `fstatat`, read every file | 45.10 | 32.26 | 45.92 | 29.17 | 1,013 | 1,002 | 2.6 |
| 1,000 | identity + tag, bulk, read only flagged files | 15.14 | 12.09 | 25.98 | 13.88 | 24 | 60 | 2.5 |
| 10,000 | identity, `readdir` + `fstatat` | 528 | 478 | 4,185 | 527 | 10,122 | 0 | 2.6 |
| 10,000 | identity, bulk | 4,840 | 4,671 | 241 | 10,373 | 206 | 0 | 2.6 |
| 10,000 | identity + tag, `readdir` + `fstatat`, read every file | 2,103 | 2,179 | 391 | 314 | 10,122 | 10,020 | 2.6 |
| 10,000 | identity + tag, bulk, read only flagged files | 133 | 143 | 212 | 153 | 206 | 600 | 2.8 |
| 100,000 | identity, `readdir` + `fstatat` | 17,036 | 17,186 | 3,705 | 15,490 | 101,220 | 0 | 2.6 |
| 100,000 | identity, bulk | 1,190 | 1,719 | 2,326 | 2,158 | 2,042 | 0 | 2.8 |
| 100,000 | identity + tag, `readdir` + `fstatat`, read every file | 2,829 | 4,436 | 4,592 | 4,869 | 101,220 | 100,200 | 2.8 |
| 100,000 | identity + tag, bulk, read only flagged files | 1,080 | 1,379 | 2,312 | 2,529 | 2,042 | 6,000 | 2.6 |

## E. File IDs and what storing them costs

| Files | State | Objects | Highest ID | Bits | ID span per object | IDs next to each other |
|---|---|---|---|---|---|---|
| 1,000 | fresh | 1,011 | 1,031 | 11 | 1.0 | 99.7% |
| 1,000 | churned | 661 | 1,281 | 11 | 1.91 | 39.3% |
| 10,000 | fresh | 10,102 | 10,158 | 14 | 1.0 | 99.8% |
| 10,000 | churned | 6,602 | 12,658 | 14 | 1.91 | 39.4% |
| 100,000 | fresh | 101,020 | 101,436 | 17 | 1.0 | 99.8% |
| 100,000 | churned | 66,020 | 126,436 | 17 | 1.91 | 39.4% |

A new image hands out IDs almost in sequence, so these tables show the best case. Removing 60% of
the files and adding 25% spread them out. A volume in use for years may be much sparser.

Bytes per object, with 1,024 IDs per page:

| Files | State | Page occupancy | Direct pages, B | Packed pages, B | Dense rows + hash, B | Hash load | Hash lookup, ns | Block-coded IDs only, B |
|---|---|---|---|---|---|---|---|---|
| 1,000 | fresh | 49.4% | 8.44 | 4.33 | 16.1 | 0.49 | 18.2 | 0.91 |
| 1,000 | churned | 32.3% | 12.9 | 4.51 | 14.2 | 0.65 | 13.7 | 1.05 |
| 10,000 | fresh | 98.7% | 4.24 | 4.18 | 14.49 | 0.62 | 15.5 | 0.91 |
| 10,000 | churned | 49.6% | 8.41 | 4.34 | 17.93 | 0.4 | 10.2 | 1.05 |
| 100,000 | fresh | 98.7% | 4.23 | 4.17 | 18.38 | 0.39 | 11.8 | 0.91 |
| 100,000 | churned | 52.0% | 8.01 | 4.32 | 15.94 | 0.5 | 15.9 | 1.05 |

- **Direct and packed pages** are a **model**: a 4-byte row number per slot or per object, plus page
  overhead. The page position holds the ID itself.
- **Dense rows** were built and measured: 8 bytes for the full ID, plus a hash table from ID to row.
  The size steps with the table's load.
- **Block-coded IDs** are a **model** of IDs alone, without a way to look one up.
- The volume UUID costs 16 bytes once per volume.

IDs needed at most 17 bits here, but Apple declares 64. Store all 64.

## Not covered

| Gap | Closest evidence |
|---|---|
| A real restart of the Mac | Detach and attach |
| Event history that really expired, or dropped events | Model tests of the decision |
| Power loss | Killed processes |
| Physical disk, and a volume in use for years | Virtual machine with new images |
| Volume changed by another Mac while detached | none |
| Finder, desktop programs, network volumes, external disks | none |
| One million files or more | 100,000 |

Reproduce any of this with the commands in the [README](README.md).
