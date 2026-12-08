# R08 full local Word universe and round consistency

`ReadRecoveryWordTraversalStateOnOwner` strengthens the local consistency entry:
original session/window/descriptor, all retained facts, actual pinned content,
full traversal, native replay and repeated NVS/context checks. Success requires
all five proof flags. It is a read-only prerequisite, not repair authorization.

The traversal binder reuses complete actual membership proofs for selected
packs and reads additional immutable eligibility pins as needed to size one
checked PSRAM workspace. It then rereads all packs, requiring identical selected
file names, complete bytes/SHA and counts. Only one native pack index lives at a
time. At most 10000 owned rows and 32 pins are admitted; global logical UUID
duplicates/aliases include unreferenced words and the bitmap's unselected scope.
Original ID bytes/case are preserved. No second journal is allocated.

Sequential sorting mirrors the actual producer: unique declared deck rank,
sort_index, bounded case comparison of original word, then original UUID bytes.
Shuffle binds the immutable WQEL round UUID to the descriptor seed, generation,
progress and the observed current pairing SHA; all exact pins must agree. Its
full-scope UUID-byte-sorted item-set SHA and bitmap are checked before filtering
the descriptor scope. A reusable global bitmap copied to an immutable round can
legitimately serve a single selected deck. Pin array order is not silently
treated as historical deck order. Native FNV ranking and UUID tie-break choose
the complete segment, count and start offset exactly once.

The fingerprint covers actual full-universe source names/bytes/SHA, immutable
round primary and selected source, scope/count/segment witnesses and original
NVS/credential context. Unknown I/O, hashes, allocation, cancellation, deadline
or semantic failure preserves original files and the previous complete owner.
Input options and budget are copied; shared state-reader and binder guards
reject recursive work without changing the active proof. Standard C++ owning
containers and ordinary storage loader repair are not used by this path.

Deck rank remains a LOCAL DECLARATION. A coherent alternate descriptor/session
order can still be locally consistent; its source fingerprint changes, but
historical origin/scope/order/actor/READY pins must independently disambiguate
it through the authenticated read-only history contract. Current pairing SHA
agreement is not historical actor proof. Actual original pack bytes do not
attest to a registry pack revision. No complete-domain admission flag is granted.

Before R08 acceptance, still coordinate HTTPS outside StorageService owner,
stream-recheck originals/context without a second maximum journal state, finish
Word/Note/Problem staging and device semantic checks, build <=96-item final
checkpoints, require explicit physical consent and durable intent/checkpoint
before ACK, then readback/reentry/controlled publication/rollback. Device PSRAM/
TLS/RTOS/EPD/watchdog, SPIFFS capacity and power-loss tests and independent review
remain necessary. Host allocator observations and Xtensa static type/frame
measurements are not physical peak/HWM or HIL acceptance.
