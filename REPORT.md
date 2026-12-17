# What local APFS guarantees to a file index

Native results for macOS 15.8.3 on Apple silicon, tested at commit `3a1f5edc39935f36e254430c1a017ced46e9aa34` in
[this run](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50076208588), twice without a failed check. First time: 597 observed, 1027 pass, 67 unsupported.
Later commits change only documentation.

Each statement is marked by where it comes from: **documented** (Apple's manual pages or SDK
headers), **observed** (these runs), **injected** (a condition the probe made itself), **model**
(arithmetic) or **inference**. An observation holds for the tested system and volumes only.

## Main findings

1. **Volume UUID plus 64-bit file ID identifies a file on local APFS, without birth time.** The
   volumes report a capability that Apple documents as "object IDs on this file system are persistent
   and not recycled". No ID came back in 3,000 create and delete cycles per volume format, and IDs
   survived a remount. A tag write still reached the right file after its birth time was changed.
2. **Events alone can leave a deleted file in an index.** If a file had a second hard link earlier,
   deleting its last name produced no event: 0 of 278 distinct deletions were reported, against
   56 of 56 for files that never had one. After a remount the same delete was reported. An index that
   remembers which **objects** had a second name, and checks them again, stayed right batch after batch.
3. **An index can only remember what it saw.** A file that lost its second name before the first scan
   leaves a wrong row too. Only looking at folders again finds it.
4. **No tested way to catch up is proven safe without writing a marker file.** `HistoryDone` and a
   flush both stopped too early. Waiting for silence worked every time, but nothing documents it.
   A full scan needs no history and was right every time.
5. **`getattrlistbulk` returns everything an index needs** without a call per file. One flag also
   says that a file has no extended attributes at all, which avoids most attribute reads.
6. **An exclusive rename protects the destination, not the source.** If another program swaps the
   source first, the wrong file moves. This can be detected afterwards, not prevented.

## What this round corrects

The first version of this report claimed more than its tests showed.

| Earlier | Problem | Now |
|---|---|---|
| Files that had a second name are remembered | The mark sat on the row. Reading the row again erased it, and a new checkpoint before each test hid that | Remembered by volume UUID and file ID. Two batches on one running index, without a new checkpoint |
| Dropped events need only the named folder scanned | Apple asks for every folder the stream watches | `UserDropped` and `KernelDropped` distrust every root. `MustScanSubDirs` alone stays local |
| Without history, the replay case was `unsupported` | The full scan that replaces it was then never checked | The full scan is always checked, against a second implementation |
| A reference holds the birth time | It refused the right file after an ordinary change | Volume UUID and file ID only |
| "0 of 144" silent deletes | 144 distinct deletions, but over four runs of three commits, which the text did not say | Only the tested commit counts. Each deletion once, however many watchers looked |
| A different volume was exercised | Only in an older run. The script had stopped selecting it at the tested commit | It runs again, and a missing required case now fails the run |

Putting each of the first two mistakes back into the portable model makes its tests fail.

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

Names, attribute and bulk cases ran on `ci` and `cs`. Reference, event and recovery cases ran on the first four. A hidden
image has no event history, so `ci` can only be scanned again. Those cases are recorded as
`unsupported`, not as a pass.

Complete runs:

| Commit | Run | Records |
|---|---|---|
| `3a1f5ed` | [50076208588, attempt 3](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50076208588/attempts/3) | 597 observed, 1027 pass, 67 unsupported |
| `3a1f5ed` again | [50076208588, attempt 5](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50076208588/attempts/5) | 597 observed, 1027 pass, 67 unsupported |
| `dd275e2` | [50051051696, attempt 1](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50051051696/attempts/1) | 465 observed, 381 pass, 16 unsupported |

Both results for `3a1f5ed` combine two attempts: each time GitHub had no free Mac for one job, so only
that job ran again. In the version before this one, two failures were real gaps in the recovery rules, a
case-only rename and the folder of a silently deleted file. The rules below include both. While
preparing this one, [one run](https://github.com/tabbles/macos-filesystem-probes/actions/runs/50071403182)
failed because the probe used a file name twice. That was a bug in the probe, not a finding.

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

**References.** A reference holds the volume UUID, the file ID the index stored, and the index epoch.
The epoch limits its lifetime and is not part of the identity. One descriptor is opened, identified,
written and read back. Every case below passed on all four volumes.

| Case `A.reference.*` | Result |
|---|---|
| `birth-change-keeps-identity` | Birth time really changed. Reference accepted, tag written and read back byte for byte |
| `check-and-write-share-descriptor` | Path swapped between check and write. The intended file got the tag, the other did not |
| `replaced-before-issue`, `replaced-after-issue` | Refused, replacement untouched |
| `stale-result-after-reconcile` | The index moved on to the replacement. The old result was refused, a fresh one worked |
| `clone-with-same-birth` | Refused. A clone has the same birth time, so only the ID tells them apart |
| `old-epoch`, `other-volume` (injected: one bit of the UUID) | Refused, file untouched |
| `rename-accepted` | The same file under a new name was accepted |
| `refuses-unqualified` (injected) | Refused when the capability is off, and when the volume does not say |
| `negative-on-demand-issue` | Looking up the ID only at the moment of use bound the reference to a replacement |
| `model-full-collision` (model) | Two files with the same UUID and the same ID could not be told apart |

The portable tests use UUIDs that share either half, and file IDs that share the low 48 bits. They stay
distinct.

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
| `B.exit.single-value-replacement` | No mixed value in about 70,000 reads per format during rewriting, and no damage after 25 killed writers per format |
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

**The silent delete.** Over both runs, 0 of 278 distinct deletions of the last name of a once-linked
file were reported, against 56 of 56 for files that never had a second name. By operation, for the
files prepared before and after a remount:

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

**Batches on a running index.** A file has two names. One goes, the index applies that batch. Then the
last one goes, and the index applies a second batch. Nothing is saved in between, unless the row says
so. After each batch the index is compared with an independent scan, parent folder included. Each way
ran with either name removed first, and with the survivor renamed or not.

| Between and after the two batches | Sequences | Last removal reported | Wrong rows after batch 1 | Wrong rows after batch 2 | Wrong rows without the memory |
|---|---|---|---|---|---|
| events as delivered | 32 | 0 of 32 | 0 | 0 | 2 |
| any event for the last removal ignored | 32 | 0 of 32 | 0 | 0 | 2 |
| subtree scanned between the batches | 32 | 0 of 32 | 0 | 0 | 2 |
| everything scanned between the batches | 32 | 0 of 32 | 0 | 0 | 2 |
| saved and loaded between the batches | 32 | 0 of 32 | 0 | 0 | 2 |

The last column is the control: without the memory, the file and its folder stay wrong. A new file at
the same path did not inherit the memory. Another volume's memory was refused.

**Dropped events.** Injected flags, on a real index with changes nobody reported. Both drop flags,
alone or with `MustScanSubDirs` and naming only a nested folder, led to a scan of everything and no
wrong rows. `MustScanSubDirs` alone read that folder and left the change elsewhere, as intended.
The header of the SDK used here asks for this: "the client must do a full scan of any directories (and
their subdirectories, recursively) being monitored by this stream".

**Recovery after a stop.** A new process compared the volume UUID and history UUID, replayed from
the saved event ID, read the named places again, and compared the result with an independent scan.
Ranges cover both runs on the volumes with history.

| Changes while stopped | Replays | Scope | Events | Entries re-read | Folders listed | Entries in full scan | Reconcile ms | Full scan ms | Wrong rows | Wrong rows, naive | Wrong rows, with recheck |
|---|---|---|---|---|---|---|---|---|---|---|---|
| none | 6 | none | 1 | 0 | 0 | 1707 | 0.0 | 16.07 to 34.44 | 0 | 0 | 0 |
| ordinary | 6 | path | 8 | 11 | 1 | 1709 | 0.78 to 2.39 | 23.72 to 37.37 | 0 | 0 | 0 |
| rename | 6 | path | 12 | 66 | 2 to 3 | 1708 | 2.73 to 7.25 | 26.8 to 41.87 | 0 | 0 to 1 | 0 |
| parent | 6 | path | 7 | 60 | 3 | 1658 | 1.47 to 6.02 | 29.1 to 43.72 | 0 | 0 | 0 |
| hardlink | 6 | path | 6 | 14 | 0 | 1658 | 0.63 to 1.8 | 20.07 to 49.13 | 0 | 2 | 0 |
| former-link | 6 | none | 1 | 0 | 0 | 1657 | 0.0 | 20.57 to 48.24 | 2 | 2 | 0 |
| short-link | 6 | path | 3 | 3 | 0 | 1656 | 0.12 to 0.4 | 18.56 to 42.09 | 1 | 1 | 0 |
| burst | 6 | path | 6931 to 7063 | 5001 | 0 | 4156 | 294.99 to 461.04 | 35.85 to 84.56 | 0 | 0 | 0 |
| revoke | 6 | path | 2 | 3 | 0 | 4104 | 0.23 to 0.64 | 50.49 to 89.06 | 0 | 0 | 0 |
| restore | 6 | path | 2 | 55 | 2 | 4156 | 1.09 to 1.71 | 43.48 to 205.76 | 0 | 0 | 0 |
| mmap | 6 | path | 2 | 2 | 0 | 4156 | 0.1 to 0.4 | 47.7 to 70.1 | 0 | 0 | 0 |
| during-replay | 6 | path | 53 to 58 | 56 | 0 | 4186 | 9.34 to 23.82 | 52.75 to 86.55 | 0 | 0 | 0 |
| changed-during-checkpoint | 6 | path | 3 | 3 | 0 | 4187 | 0.25 to 1.28 | 50.75 to 66.16 | 0 | 0 | 0 |
| changed-during-checkpoint (late cursor, control) | 6 | none | 2 | 0 | 0 | 4187 | 0.0 | 45.32 to 95.86 | 3 | 3 | 3 |
| remount | 4 | full | 7 to 9 | 4189 | 63 | 4189 | 165.54 to 308.53 | 36.39 to 55.02 | 0 | 0 | 0 |

- **Naive** reads only the named path. It leaves wrong rows after a case-only rename, where the old
  spelling still opens the file, and after hard-link changes. The correct version checks the stored
  spelling and looks up other names by file ID.
- **Recheck** also reads every file known to have, or to have had, a second name. The index must
  remember this, or take it from the hard-link flag and file ID of an event.
- **Late cursor** is the control: an event ID saved after the scan misses what changed during it.
- The first scan after a remount reads a cold volume, so its time says nothing
  about the method (**inference**).
- After the burst, reading 5,001 places one by one took longer than a full scan of 4,156 entries. Switch to
  a scan above a limit.
- A remount reports a mount event, which the probe answers with a full scan. Reading only the named
  places would also have been correct here, but nothing changed the volume while it was detached.
- Right after 0 of 4 remounts of a visible image in these runs, macOS offered no history UUID. In
  all earlier runs together it was 3 of 13. Whether waiting a moment would help is not tested.

**Without history.** The index then scans everything. That scan is compared with a second
implementation: another way to walk the tree, and metadata and tags read through a descriptor. Names,
file IDs, link counts, sizes, times and tag contents must match.

| Volume | Why there was no history | Full scans | Equal to the independent scan |
|---|---|---|---|
| `browse` | `HistoryDone` too late (injected) | 2 | 2 of 2 |
| `browse` | none offered (injected) | 22 | 22 of 22 |
| `browse` | another volume (real) | 2 | 2 of 2 |
| `ci` | none offered (real) | 30 | 30 of 30 |
| `ci` | none offered (injected) | 24 | 24 of 24 |
| `cs` | `HistoryDone` too late (injected) | 2 | 2 of 2 |
| `cs` | none offered (injected) | 22 | 22 of 22 |
| `host` | `HistoryDone` too late (injected) | 2 | 2 of 2 |
| `host` | none offered (injected) | 22 | 22 of 22 |

The comparison was also given 8 kinds of wrong index on purpose, such as a missing row, another tag,
or a file ID that differs only above bit 48. It rejected 64 of 64. In the results,
`C.replay.history` marks missing history, and `MISSING EVIDENCE` marks a case that did not run.

**When a full scan is needed:** another volume UUID, a missing or changed history UUID, a saved ID
newer than the current one, dropped events anywhere, wrapped IDs, a moved root, a mount event, or no
`HistoryDone` before the deadline. A different volume, missing history and a mount really happened here,
and `RootChanged` was seen. The others were injected.

**A second name nobody saw.** The file lost its second name before the first scan, so the index saw one
name and had nothing to remember. Its last name was then deleted: 0 of 14 such deletions were
reported. A tag in the same folder was changed too. The sweeps below get no notification at all.
Each way ran 40 times on the small tree, and 10 times on each larger one.

| Rows | Folders | Way | Entries read | Folders listed | xattr reads | Median ms | Range | Deleted file removed | Changed tag found |
|---|---|---|---|---|---|---|---|---|---|
| 1,108 | 63 | recheck files known to have had two names | 8 | 0 | 8 | 0.22 | 0.17 to 1.05 | **no** | **no** |
| 1,108 | 63 | each folder's own times, list only changed ones | 64 | 1 | 0 | 0.63 | 0.53 to 1.90 | yes | **no** |
| 1,108 | 63 | list every folder, compare names and IDs | 64 | 63 | 0 | 1.85 | 1.65 to 6.28 | yes | **no** |
| 1,108 | 63 | same, plus every entry's metadata | 1,109 | 63 | 1 | 3.47 | 3.04 to 9.48 | yes | yes |
| 1,108 | 63 | full scan with attributes | 1,107 | 63 | 1,044 | 12.48 | 8.81 to 24.06 | yes | yes |
| 1,018 | 14 | recheck files known to have had two names | 8 | 0 | 8 | 0.62 | 0.23 to 0.82 | **no** | **no** |
| 1,018 | 14 | each folder's own times, list only changed ones | 15 | 1 | 0 | 0.48 | 0.16 to 0.51 | yes | **no** |
| 1,018 | 14 | list every folder, compare names and IDs | 15 | 14 | 0 | 2.70 | 0.96 to 2.81 | yes | **no** |
| 1,018 | 14 | same, plus every entry's metadata | 1,019 | 14 | 1 | 5.23 | 2.60 to 8.07 | yes | yes |
| 1,018 | 14 | full scan with attributes | 1,017 | 14 | 1,003 | 13.23 | 9.73 to 28.20 | yes | yes |
| 10,127 | 105 | recheck files known to have had two names | 80 | 0 | 80 | 4.40 | 3.71 to 16.18 | **no** | **no** |
| 10,127 | 105 | each folder's own times, list only changed ones | 106 | 1 | 0 | 1.48 | 1.16 to 2.31 | yes | **no** |
| 10,127 | 105 | list every folder, compare names and IDs | 106 | 105 | 0 | 10.04 | 8.66 to 114 | yes | **no** |
| 10,127 | 105 | same, plus every entry's metadata | 10,128 | 105 | 1 | 31.12 | 24.37 to 92.13 | yes | yes |
| 10,127 | 105 | full scan with attributes | 10,126 | 105 | 10,021 | 145 | 86.53 to 246 | yes | yes |
| 101,225 | 1,023 | recheck files known to have had two names | 800 | 0 | 800 | 467 | 349 to 705 | **no** | **no** |
| 101,225 | 1,023 | each folder's own times, list only changed ones | 1,024 | 1 | 0 | 23.89 | 17.23 to 31.23 | yes | **no** |
| 101,225 | 1,023 | list every folder, compare names and IDs | 1,024 | 1,023 | 0 | 240 | 184 to 735 | yes | **no** |
| 101,225 | 1,023 | same, plus every entry's metadata | 101,226 | 1,023 | 1 | 439 | 322 to 648 | yes | yes |
| 101,225 | 1,023 | full scan with attributes | 101,224 | 1,023 | 100,201 | 3,477 | 2,885 to 4,126 | yes | yes |

- Remembering links cannot help here. Every way that looks at folders removed the row and corrected the
  folder.
- A folder's own times change when a name is added or removed, so the cheapest sweep reads one entry
  per folder. It cannot see a changed tag or changed contents. Comparing each entry's change time does.
- Subfolders must be visited themselves. A parent's times say nothing about a change deeper down.
- A sweep of one eighth of the folders at a time removed the row within one round. A row can stay for
  as long as a round takes, if every folder can be read and no folder moves ahead of the sweep.
- A folder that could not be opened hid its rows. They were right again after it could. A scan of one
  part says nothing about the rest, and a remount needs a full scan.

**Catching up without a marker file.** After a replay, when has the index seen everything that happened
before? Replays with changes in the tree, over both runs:

| Stop reading at | Writes a file | Replays with events still missing | Replays with wrong rows | Most wrong rows |
|---|---|---|---|---|
| `HistoryDone` | no | 27 of 70 | 22 of 70 | 117 |
| then a flush | no | 18 of 70 | 13 of 70 | 53 |
| then half a second of silence | no | 0 of 70 | 0 of 70 | 0 |
| then a marker file reported (control) | yes | 0 of 70 | 0 of 70 | 0 |

Waiting for silence took 500.10 to 684.40 ms. The same question with a stream that starts before the scan and
stays open, without any replay:

| Stream started from | Changes during the scan | Rounds | Events after the flush | Wrong rows after the flush | Wrong rows after 1.5 s of silence | Wrong rows after a marker (control) |
|---|---|---|---|---|---|---|
| now | none | 16 | 0 rounds | 0 rounds | 0 rounds | 0 rounds |
| now | 40 | 80 | 18 rounds | 4 rounds, up to 1 | 0 rounds | 0 rounds |
| an event ID read before the scan | none | 12 | 0 rounds | 0 rounds | 0 rounds | 0 rounds |
| an event ID read before the scan | 40 | 60 | 15 rounds | 7 rounds, up to 33 | 0 rounds | 0 rounds |

What this says, question by question:

| Question | Answer |
|---|---|
| Has everything **delivered** been applied? | Yes, the program controls that |
| Has everything that **happened** been delivered? | No call proved it. `FSEventStreamFlushSync` is **documented** to return after the callback ran "for every event that had already occurred". Here it returned before earlier changes were delivered |
| Can an event ID tell? | No. The system-wide ID was ahead of the stream in 82 of 82 replays, and stays ahead because other volumes use it too. The per-volume ID was older than the last change in 70 of 70 |
| Is silence enough? | It was, each time. It is an observation about an idle machine, not a promise |
| What about changes never reported? | No boundary helps. Only the memory of links, or looking again, does |

So without a marker, historical replay is **not qualified**. A stream started before the scan ended up
right every time, but the moment it became right is only known afterwards. Forgetting the events and
scanning again was right in 168 of 168 tries.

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

| Files | Mode | Median ms | Range | Median, `3a1f5ed` again | Median, `dd275e2` | Metadata calls | xattr reads | Peak MiB |
|---|---|---|---|---|---|---|---|---|
| 1,000 | names, `readdir` | 0.65 | 0.55 to 0.67 | 0.59 | 0.51 | 0 | 0 | 2.5 |
| 1,000 | names, bulk | 0.72 | 0.66 to 2.79 | 0.61 | 0.53 | 24 | 0 | 2.5 |
| 1,000 | identity, `readdir` + `fstatat` | 2.08 | 2.02 to 9.31 | 1.90 | 1.73 | 1,013 | 0 | 2.6 |
| 1,000 | identity, bulk | 0.86 | 0.81 to 1.04 | 0.76 | 0.63 | 24 | 0 | 2.5 |
| 1,000 | identity + tag, `readdir` + `fstatat`, read every file | 12.96 | 8.93 to 15.26 | 9.85 | 8.42 | 1,013 | 1,002 | 2.6 |
| 1,000 | identity + tag, bulk, read every file | 9.70 | 8.89 to 10.44 | 7.91 | 7.14 | 24 | 1,002 | 2.5 |
| 1,000 | identity + tag, bulk, read only flagged files | 1.44 | 1.37 to 1.69 | 1.39 | 1.10 | 24 | 60 | 2.5 |
| 1,000 | same, through a descriptor | 2.06 | 1.81 to 5.00 | 1.77 | 1.47 | 24 | 60 | 2.5 |
| 10,000 | names, `readdir` | 5.60 | 5.23 to 6.31 | 5.47 | 4.96 | 0 | 0 | 2.5 |
| 10,000 | names, bulk | 5.58 | 5.42 to 5.93 | 5.57 | 5.21 | 206 | 0 | 2.5 |
| 10,000 | identity, `readdir` + `fstatat` | 19.11 | 18.47 to 20.89 | 18.90 | 17.15 | 10,122 | 0 | 2.6 |
| 10,000 | identity, bulk | 7.06 | 6.79 to 7.97 | 6.99 | 6.42 | 206 | 0 | 2.5 |
| 10,000 | identity + tag, `readdir` + `fstatat`, read every file | 98.70 | 88.92 to 174 | 88.61 | 87.33 | 10,122 | 10,020 | 2.6 |
| 10,000 | identity + tag, bulk, read every file | 82.10 | 78.48 to 88.32 | 77.69 | 76.49 | 206 | 10,020 | 2.5 |
| 10,000 | identity + tag, bulk, read only flagged files | 12.62 | 12.29 to 13.79 | 12.57 | 12.42 | 206 | 600 | 2.5 |
| 10,000 | same, through a descriptor | 17.25 | 16.23 to 20.02 | 16.34 | 15.64 | 206 | 600 | 2.5 |
| 100,000 | names, `readdir` | 189 | 168 to 1,394 | 184 | 145 | 0 | 0 | 2.6 |
| 100,000 | names, bulk | 101 | 89.93 to 2,071 | 110 | 134 | 2,042 | 0 | 2.6 |
| 100,000 | identity, `readdir` + `fstatat` | 246 | 207 to 3,474 | 236 | 205 | 101,220 | 0 | 2.6 |
| 100,000 | identity, bulk | 125 | 113 to 1,344 | 111 | 101 | 2,042 | 0 | 2.6 |
| 100,000 | identity + tag, `readdir` + `fstatat`, read every file | 2,705 | 2,306 to 3,311 | 2,540 | 2,097 | 101,220 | 100,200 | 2.6 |
| 100,000 | identity + tag, bulk, read every file | 2,842 | 2,431 to 17,441 | 2,937 | 2,124 | 2,042 | 100,200 | 2.6 |
| 100,000 | identity + tag, bulk, read only flagged files | 1,320 | 1,091 to 1,440 | 1,294 | 1,106 | 2,042 | 6,000 | 2.6 |
| 100,000 | same, through a descriptor | 1,280 | 1,243 to 1,423 | 1,347 | 1,030 | 2,042 | 6,000 | 2.6 |

Compare modes within a tier, not with other machines. At 100,000 files the virtual machine no longer
kept everything cached, so the ranges are wide and the gain from the flag is smaller. Memory stays
flat because nothing is stored.

**After a remount.** One sample each, and the host may still cache the image. These are not
cold-disk timings, and the spread between runs is too large to rank the modes.

| Files | Mode | ms | ms, `3a1f5ed` again | ms, `dd275e2` | Metadata calls | xattr reads | Peak MiB |
|---|---|---|---|---|---|---|---|
| 1,000 | identity, `readdir` + `fstatat` | 24.09 | 314 | 36.42 | 1,013 | 0 | 2.6 |
| 1,000 | identity, bulk | 16.50 | 25.76 | 40.67 | 24 | 0 | 2.7 |
| 1,000 | identity + tag, `readdir` + `fstatat`, read every file | 46.32 | 32.41 | 45.10 | 1,013 | 1,002 | 2.6 |
| 1,000 | identity + tag, bulk, read only flagged files | 18.39 | 19.86 | 15.14 | 24 | 60 | 2.5 |
| 10,000 | identity, `readdir` + `fstatat` | 204 | 174 | 528 | 10,122 | 0 | 2.6 |
| 10,000 | identity, bulk | 145 | 315 | 4,840 | 206 | 0 | 2.6 |
| 10,000 | identity + tag, `readdir` + `fstatat`, read every file | 332 | 11,462 | 2,103 | 10,122 | 10,020 | 2.8 |
| 10,000 | identity + tag, bulk, read only flagged files | 152 | 121 | 133 | 206 | 600 | 2.5 |
| 100,000 | identity, `readdir` + `fstatat` | 16,106 | 2,713 | 17,036 | 101,220 | 0 | 2.6 |
| 100,000 | identity, bulk | 1,510 | 11,009 | 1,190 | 2,042 | 0 | 2.6 |
| 100,000 | identity + tag, `readdir` + `fstatat`, read every file | 3,769 | 3,787 | 2,829 | 101,220 | 100,200 | 2.8 |
| 100,000 | identity + tag, bulk, read only flagged files | 4,823 | 1,478 | 1,080 | 2,042 | 6,000 | 2.6 |

## E. File IDs and what storing them costs

| Files | State | Objects | Highest ID | Bits | ID span per object | IDs next to each other |
|---|---|---|---|---|---|---|
| 1,000 | fresh | 1,011 | 1,031 | 11 | 1.0 | 99.7% |
| 1,000 | churned | 664 | 1,291 | 11 | 1.92 | 39.3% |
| 10,000 | fresh | 10,102 | 10,158 | 14 | 1.0 | 99.8% |
| 10,000 | churned | 6,605 | 12,668 | 14 | 1.92 | 39.4% |
| 100,000 | fresh | 101,020 | 101,436 | 17 | 1.0 | 99.8% |
| 100,000 | churned | 66,023 | 126,446 | 17 | 1.91 | 39.4% |

A new image hands out IDs almost in sequence, so these tables show the best case. Removing 60% of
the files and adding 25% spread them out. A volume in use for years may be much sparser.

Bytes per object, with 1,024 IDs per page:

| Files | State | Page occupancy | Direct pages, B | Packed pages, B | Dense rows + hash, B | Hash load | Hash lookup, ns | Block-coded IDs only, B |
|---|---|---|---|---|---|---|---|---|
| 1,000 | fresh | 49.4% | 8.44 | 4.33 | 16.1 | 0.49 | 11.7 | 0.91 |
| 1,000 | churned | 32.4% | 12.84 | 4.51 | 14.17 | 0.65 | 14.9 | 1.05 |
| 10,000 | fresh | 98.7% | 4.24 | 4.18 | 14.49 | 0.62 | 16.6 | 0.91 |
| 10,000 | churned | 49.6% | 8.4 | 4.34 | 17.92 | 0.4 | 10.0 | 1.05 |
| 100,000 | fresh | 98.7% | 4.23 | 4.17 | 18.38 | 0.39 | 12.3 | 0.91 |
| 100,000 | churned | 52.0% | 8.01 | 4.32 | 15.94 | 0.5 | 14.9 | 1.05 |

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
| Event history that really expired, or events really dropped | Injected flags |
| Catching up on a busy machine | An idle runner |
| Two mounted volumes with the same UUID | none |
| Power loss | Killed processes |
| Physical disk, and a volume in use for years | Virtual machine with new images |
| Volume changed by another Mac while detached | none |
| Finder, desktop programs, network volumes, external disks | none |
| One million files or more | 100,000 |

Reproduce any of this with the commands in the [README](README.md).
