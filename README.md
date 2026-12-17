# macOS filesystem probes

A standalone native probe of what local APFS guarantees to a program that indexes files and
stores small values in extended attributes. It tests file identity, safe extended-attribute
updates, bulk metadata reads, and recovery from an FSEvents checkpoint.

It is research code, not a library. Results belong to the recorded macOS version, SDK and
volume. [REPORT.md](REPORT.md) holds the findings and the exact commit they were tested at.

## Run it

On a Mac with Apple silicon and the Xcode command line tools (`xcode-select --install`):

```bash
scripts/run.sh                                        # every case, 1,000-file benchmark
PARTS=cases scripts/run.sh                            # correctness only
PARTS=cases VOLUMES="browse host" scripts/run.sh      # only some of the volumes
PARTS=bench TIERS="1000 10000 100000" scripts/run.sh  # larger benchmarks
scripts/environment.sh --declarations                 # SDK declarations the probe relies on
```

Run it as an ordinary user. It refuses to run as root and needs no extra permissions. Leave the
machine idle during the benchmark. On Linux, `make test` runs the portable parser and model tests.

A run fails if an assertion fails, and also if a required case did not run on a volume
(`MISSING EVIDENCE` in `results/summary.md`).

In CI, a push to `main` or `research/apfs-local-probe` runs the correctness cases and the benchmarks
on four separate `macos-15` runners, unless it changes only Markdown. Once the workflow is on `main`,
it can also be started by hand from the Actions page. Nothing runs anywhere but Darwin arm64. Each job keeps its
`results/` folder as an artifact for 14 days.

## Count IDs on a Mac in real use

The test images are new, so their file IDs are small and dense. `scripts/census.pl` shows what a Mac
that has been used for years looks like. It needs no Xcode, only the Perl that comes with macOS:

```bash
/usr/bin/perl scripts/census.pl                          # your home folder
/usr/bin/perl scripts/census.pl /System/Volumes/Data     # everything you can read on the data volume
/usr/bin/perl scripts/census.pl /                        # the system volume
```

It prints the range of the file IDs, how full pages of IDs would be, how many files have several names
and how many have an extended attribute. It prints numbers only, never a name or a path, and writes
nothing. Unlike the probe, it does read real folders: names and metadata, never contents. macOS may ask
for access to some of them. If you refuse, those are counted as "without access".

`tests/census_test.sh` checks it on a synthetic folder, on Linux and in CI on a Mac.

## What it touches

`run.sh` creates one new temporary folder. It holds sparse APFS disk images and a plain folder for the
cases on the Mac's own volume. Everything happens inside it, and only its images are detached. Two
images are mounted visibly, so they appear in Finder during the run. All files, names and attribute values are synthetic. It reads no
user folder and no other disk. Only `census.pl` does, and nothing starts it but you.

## Reading the results

`results/results.jsonl` has one line per case: volume, case ID, status and details.

| Status | Meaning |
|---|---|
| `pass`, `fail` | An assertion. Any `fail` makes the run fail. |
| `observed` | A measurement or behavior that is recorded, not asserted. |
| `unsupported` | The system refused the operation or does not offer it. The `errno` or the reason is recorded. |

Exit code 3 from the probe is a harness error: the case could not be set up, so it says nothing
about macOS. `ci` is a case-insensitive APFS image mounted hidden, `cs` a case-sensitive and `browse`
a case-insensitive one mounted visibly, `host` the folder on the Mac's own volume, and `benchN` an
image with N files. A detail marked `"model": true` is arithmetic. `"injected": true` or
`"withheld": true` marks a condition the probe created itself: a flag, a missing history, a
notification it ignored. Neither is an observation of macOS.

`C.replay.history` says only whether event history could be used. Whether the index is right without
it is a separate case, `C.fallback.full-scan`, and always asserted. `C.fallback.negative-control` gives the
same comparison wrong indexes on purpose and passes when the comparison fails.

| Cases | Source | Question |
|---|---|---|
| `A.*` | `src/identity.c` | What identifies a file, and does an action reach the intended one? |
| `A.reference.*` | `src/reference.c` | Does volume UUID + file ID, without birth time, bind a write to the right file? |
| `B.*` | `src/xattr.c` | Can two authors update one attribute safely? |
| `C.events.*` | `src/events.c` | What do FSEvents report? |
| `C.replay.*`, `C.fallback.*`, `C.scan.*`, `C.catchup.replay` | `src/recovery.c` | Can an index catch up after a stop, with history or without? |
| `C.former.*`, `C.recovery.*` | `src/resident.c` | Does a running index stay right, batch after batch? |
| `C.unseen.*` | `src/resident.c` | What finds a deleted file that nobody reported and nobody knew about? |
| `C.catchup.live`, `C.catchup.fallback` | `src/resident.c` | Can an index catch up without writing a marker file? |
| `D.*` | `src/bulk.c` | What does `getattrlistbulk` return, and how fast? |
| `E.*` | `src/bulk.c`, `src/model.c` | How are file IDs distributed, and what does storing them cost? |

To repeat one case, build with `make native` and run `build/probe` without arguments for its usage.

## License

AGPL-3.0, see [LICENSE](LICENSE).
