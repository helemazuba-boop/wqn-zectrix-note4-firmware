# R08 immutable Word eligibility source

The recovery source reader can load the real immutable native WQEL material for
a specific full round UUID. This is a read-only prerequisite for full repair,
not a maintenance controller or an admission decision.

`BoundedWordEligibility` owns fixed fields for the original generation,
progress revision, round/scope/actor/item-set declarations, <=10000 bitmap bits
and <=32 native pack pins. Allocate it in checked PSRAM; never as an owner-task
stack local. Its decoder verifies the actual 16-byte version-1/reserved-0 header,
payload length/SDK CRC, all native fields and canonical re-encoding. Unknown or
complete unsupported shapes, including logical UUID aliases in pins, remain
held. The ordinary encoder and ordinary cache/loading policy are unchanged.

`ReadRecoveryWordEligibilityOnOwner` requires the sole StorageService owner in
current-schema recovery mode, mounted SPIFFS and no active temp/stream lease.
It derives only `we<first24UUIDhex>.v1/.bak`, retaining UUID case, and checks the
FULL decoded UUID plus original file size/SHA. It never reads `.tmp` or the
latest reusable `welig` cache as an immutable round. The existing common reader
supplies the reentry guard, copied request/budget, checked PSRAM allocations,
internal VFS/SHA destination scratch, complete reads/EOF/metadata/close checks
and independent primary precedence. Only proven absence or CRC/framing damage
permits a requested backup. I/O, OOM, oversize, unknown format/semantics or a
different valid full UUID sharing the token does not. Failed operations keep
the previous owner and all source files. Deadline/cancel is cooperative around
bounded calls; it does not preempt VFS or SDK work.

The declaration of an actor SHA, pack revision, item-set digest or bitmap is
not independent evidence of who learned what. Before full repair, still bind
the exact historical origin/actor/READY pins and registered/local configuration,
the actual full content universe, UUID-sorted item-set digest and bitmap, seed/
round/generation/scope/progress, canonical segment ordering and total. Preserve
global duplicate detection and the real producer's distinction between original
word text and normalized_word. A current progress lookup cannot recreate an old
immutable round. Missing independent historical order must stay unresolved;
descriptor order by itself is only a local claim.

After authenticated HTTPS outside the storage owner, stream-recheck original
material and context without a second maximum journal owner. Per-domain staging,
independent device semantic checks, <=96-item final checkpoints, explicit physical
consent, durable intent/checkpoint before ACK, readback, reentry, controlled
publication/rollback, device fault tests and independent review remain required.
No actual-data repair, deployment, flash or release approval follows from this API.

The host matrix uses a frozen native producer and actual SDK CRC, ASan/UBSan,
explicit VFS/NVS/clock/heap/SHA ports and semantic negative controls. It is not
SPIFFS, physical PSRAM, power-loss or RTOS/HIL acceptance. See the batch evidence
under `doc/r08-eligibility-20261115` in the shared workspace for actual results.
