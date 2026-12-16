# R08 local descriptor consistency prerequisite

`ReadRecoveryLocalWordStateOnOwner` is a read-only recovery library entry for
local Word sequential/shuffle source claims. It is not connected to the
maintenance controller or UI and does not authorize repair or installation.
Existing native-only and content-only entry points keep their weaker contracts.

The descriptor uses the existing 61-byte WDLS/version-1 little-endian header
followed by the native session **payload**, without the ordinary 16-byte retained
session header. The fixed PSRAM decoder shares the real payload codec, compares
canonical encoded bytes without allocating a vector, and applies native initial
descriptor semantics. CRC-valid unrepresentable/unsupported payloads, future or
reserved formats, noncanonical values and inconsistent full SIDs are held.

The reader derives `/storage/wl<first24UUIDhex>.v1/.bak` itself, preserving case,
and verifies the full SID, mode and pinned whole-file size/SHA. It never opens a
`.tmp`, invokes the ordinary loader, promotes a backup or writes originals. A
backup requires independent proof of primary absence or known CRC/length
corruption. A valid primary, SID collision, caller pin mismatch, unsupported
shape, I/O/close/resource/lease/owner/budget failure cannot authorize an old
backup. Historical generations can be read; the joint current-state entry
separately requires the current NVS generation binding.

The joint entry binds the original <=96-item window to the complete <=500-item
descriptor: immutable configuration, exact SID/seed, generation/start index,
ordered deck IDs and snapshot pins, dense ordinals, each item/scope and the
canonical segment-local paging cursor. The original model is validated before
expansion. A separate checked PSRAM replay view contains the whole segment and
maps its position to `window_first + original_position`; `start_index` remains
unchanged. It is an **internal replay view**, not an installable UI checkpoint.

All matching retained observations, including older checkpoint-covered facts,
require full-segment membership and representable segment checkpoints. Material
shape/conflict checks, actual pinned pack member checks, native journal replay,
authoritative pause overlay and NVS recheck remain in the same owner chain.
Other SIDs still require separate source/receipt disposition. The fingerprint
adds descriptor primary/selected source observations and the original-window
mapping. All four completion flags and ESP_OK are required. Failures preserve
original bytes and the previous owner; callbacks cannot change captured pins or
budgets, and cross-entry recursion cannot overwrite an active proof.

This consistency result does not independently establish local/registered origin,
historical actor/READY pins, canonical traversal/total from complete content,
immutable shuffle eligibility/round or authenticated receipts. It is not a
filesystem freeze. Streaming original-source recheck after owner-external HTTPS,
bounded final checkpoint construction, actual staging/independent semantics,
physical consent, durable intent/checkpoint before ACK, readback/reentry and
publish/rollback remain required. Do not allocate two maximum journal states
alongside a maximum Word index: their measured SDK workspace already exceeds
the planned 8 MiB PSRAM before other state/system allocations.

Host regressions use a frozen bc539aa native descriptor producer/parser, real
SDK CRC/cJSON and actual source/binding/material/content/replay code. NVS, VFS,
clock, owner and heap fault ports are explicit. They do not prove SPIFFS atomicity,
RTOS timing, TLS memory peaks, watchdog behavior, power-loss safety or device HIL.
No storage format or ordinary session/outbox capacity changes in this batch.
