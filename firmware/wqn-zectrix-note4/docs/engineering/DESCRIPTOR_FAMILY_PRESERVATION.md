# Ordinary local descriptor family preservation

The ordinary loader, descriptor GC and retained pack-pin collector share the
existing WDLS descriptor family. This change keeps file formats, descriptor
immutability, capacity and accepted study facts unchanged.

An explicit full-SID load may use a backup only after known primary absence or
framing/CRC corruption. Unknown versions/reserved fields, complete unsupported
shapes, noncanonical payloads, mismatched full SID, over-cap files, open/read/
non-EOF/close errors do not authorize backup selection. A valid primary remains
authoritative. Loads do not promote or rewrite a backup.

GC and pin collection do not start with an independently supplied full SID.
They may identify a backup-only family after proven primary absence, but cannot
infer an unreadable/corrupt/unsupported primary header's identity from another
file with the same shortened token. Unknown families are preserved; pin
collection fails instead of publishing an absence proof. Explicit SID recovery
from known corruption still works.

Destructive descriptor cleanup acts on the entire shortened filename family.
Active IDs, current per-mode slots (including completed retained handoffs), and
pending/suspended/acknowledged outbox facts protect any family sharing the same
case-preserving first24-hex token, even when their complete SIDs differ. Invalid
nonempty slot IDs or unknown outbox IDs cannot prove unreferenced data. Unused,
known-absent primary families with valid backups can still be reclaimed.

The mixed-SID scenario is an explicit storage-fault fixture, not a claim that
the immutable current writer creates it normally or that it occurred on device.
Real full-store/native writers, POSIX files and SDK CRC demonstrate preservation
and legitimate recovery; scheduling, NVS, heap and I/O fault injection remain
host ports. ASan/UBSan and completed semantic controls do not replace SPIFFS,
power-loss, device timing/HWM or independent acceptance.

The offline checkpoint checker uses the same native descriptor error classes
and preserves unsupported primaries instead of choosing backups. It binds
optional count/progress revision as immutable configuration. Raw decoding can
recognize shuffle, but descriptor-bearing shuffle stays held without immutable
round/origin admission. Legacy session-codec policy is not broadened by this
descriptor-specific selection rule.

No repair, acknowledgement or upload is authorized by these protections. Full
R08 domain admission, authenticated historical origin/actor/READY pins, actual
staging, consent, checkpoint-before-ACK, readback/reentry and publication/rollback
remain separate unfinished work.
