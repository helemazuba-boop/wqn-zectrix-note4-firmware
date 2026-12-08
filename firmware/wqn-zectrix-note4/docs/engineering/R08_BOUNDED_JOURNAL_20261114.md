# R-08 bounded journal checkpoint (2026-11-14)

Recovery now has a bounded journal decoder, read-only source reader and Word/Note
replay API. The ordinary journal scanners still use their existing containers
and allocation policy. Native record/checkpoint formats and ordinary loaders,
cache handling and repair behavior are unchanged by this checkpoint.

## Owned data and failure behavior

`RecoveryJournal` owns complete observation bytes and three ordered index tables
for pending, acknowledged and suspended records. The decoder preserves native
idempotent markers, duplicate handling, orphan counters and first suspend reason.
It uses one checked PSRAM allocation; it does not convert into legacy strings or
vectors. The current 16,448-record analysis bound requires at most 3,651,456 bytes
for that workspace. A previous output remains alive while a replacement is
verified, so callers must budget both workspaces plus session scratch and SDK
resources. The byte limit is an admission bound, not a free-memory guarantee.
Allocation failure returns `ESP_ERR_NO_MEM` and leaves prior published output
intact. No fallback to internal RAM or abort is used by the new APIs.

Future versions/kinds, nonzero unused fields and hidden bytes after a field's
NUL remain held. They are not normalized into a checkpoint. A failed Feed or
Finish is sticky until an explicit new Begin. A partial tail is never promoted
to a complete journal. Native compatibility tests cover accepted canonical
records separately from these stricter recovery holds.

`ReadRecoveryJournalOnOwner` requires recovery boot, the current storage schema,
mounted storage, no active temp/pack-stream lease and StorageService ownership
inside the caller's transaction. It reads only the fixed Word/Note primary or
backup journal paths. Reads and SHA calls use internal scratch; no second
whole-file buffer is allocated. A corrupt file is still fully read, hashed,
metadata-checked and closed before it can justify reading an explicit backup.
Valid primary data (including an empty journal), future/noncanonical data,
oversized files and ambiguous I/O block backup selection. Request and budget are
copied; recursive admission leaves the active proof untouched.

An eligible backup is not proof that corrupt-primary facts are disposable. The
proof covers selected source decoding only. Every original still needs to be
preserved and reconciled by the eventual independent candidate verifier.

## Native replay

Replay clones the canonical bounded session into checked PSRAM and publishes it
only after successful coverage checks. Word restores ordinal, phase and terminal
sequential/shuffle state in the native ACK/pending/suspended order. Unrepresented
newer Word facts hold the candidate. Its authoritative pause overlay must be
applied after replay. Note restores cursor and each item's latest opened pin
across all partitions, including facts older than checkpoint next_sequence.
Full uint64 codec fields stay intact; a matching max-sequence fact is held rather
than wrapping a recovered cursor to zero.

Replay copies a mandatory cancellation/deadline budget and checks it at most
64 rows apart, including Note pin scanning and the final publication boundary.
Recursive replay cannot overwrite the active proof. Caller-owned input models
and journals remain immutable for the synchronous call. No API here grants
pack/default-deck/actor/descriptor eligibility, authenticated receipt or repair
permission. Sources and context must be rechecked after networking.

## Evidence and boundaries

The native oracle is frozen from firmware b3ce42a, with source/fixture hashes,
store/protocol header pins and actual SDK CRC/error-header pins. It exercises the
original scanners/builders/replay independently of the bounded implementation.
Tests compare complete partition bytes, reasons/counters, all encoded checkpoint
fields, full profile size, failure ownership and actual standard C++ allocation
counts. Real legacy journal allocation failure is witnessed as SIGABRT in an
isolated child; checked workspace/model failures return errors in the new APIs.
The standard-allocation observer is itself checked with forced heap allocations
in both direct scanning and owner source calls.

The shared robustness gate registers the two positive suites and eighteen
semantic controls. The source port's zero-length memcpy was corrected for empty
file tests; this is a host-port correction, not a device I/O change. Related
canonical session, frozen codec, Word replay and native candidate regressions are
required alongside zero-warning SDK/M8/UI/profile checks.

These libraries are compiled by the firmware build but remain unconnected to
maintenance UI/controller/publication. Normal-image dead-code elimination does
not establish an operational repair feature. Domain admission, NVS/default-deck/
pack/actor/descriptor binding, HTTPS off the storage owner, post-network recheck,
actual staging, physical consent, durable intent/checkpoint-before-ACK, readback,
reentry/rollback and capacity/power-loss HIL remain required. R-08 is not closed.
No real data repair, new frozen flash package, deployment or physical acceptance
is authorized or claimed by this checkpoint.
