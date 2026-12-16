# STD/PRO long streaming output checkpoint (2026-11-14)

The reported `stream frame exceeded the device limit` is emitted by the HTTP
SSE receiver when its line/frame budget is exceeded. The limit stays 16 KiB.
The supplied COM5 log separately shows active incoming deltas while the visible
body stops changing; its captured bytes do not contain the additional reported
limit error. This checkpoint fixes both source-level failure paths; device
acceptance remains pending.

- Thinking keeps a UTF-8 aligned latest preview within 2 KiB, so later reasoning
  remains visible after the preview fills.
- Answers continue in consecutive history segments of at most 12 KiB. The
  existing 512 KiB history ring still governs total retained conversation size.
  Tool boundaries preserve text/result order. Empty duplicate terminal snapshots
  keep the streamed content, and cumulative finals do not replay sealed segments.
- `assistant_partial` is a bounded body-started marker. It no longer duplicates
  the entire answer in every UI snapshot. Received byte counts are reported as
  bytes, rather than incorrectly labelled characters.
- The streaming toast distinguishes thinking, replying and tool work. Manual
  scrolling and disabled viewport following retain their existing ownership.
- HTTP summaries add per-channel byte/event counts without text content or
  per-token logs. A 150-second worker occupancy warning no longer falsely claims
  that reboot is required. Only the worker clears its command.

The cloud counterpart splits text deltas within a 12 KiB encoded JSON budget
and omits oversized terminal text copies only after matching already-streamed
content. Deploying that counterpart and flashing this firmware are separate
steps. An old cloud can still send an oversized event to this firmware; old
firmware still truncates long answers even with the new cloud framing.

Validation uses `scripts/test_std_stream.py` with the actual consumer, history,
parser and SDK cJSON, ASan/UBSan, bounded thinking/answer cases, tool order,
terminal fallback and manual-scroll preservation. Its two negative controls
restore frozen previews/discarded answer tails. The optional `--wire-fixture`
replays bytes produced by the actual cloud writer at 1/17/997-byte fragmentation.
The shared robustness gate now registers this existing script and its controls.
Focused transport, STD input/handoff and forced-render tests remain required.

Local SDK build/profile/M8/UI gates and host evidence do not prove panel timing,
TLS resources, first-turn ASR success, deployed cloud behavior or on-device
completion. No model token cap, deadline, receiver limit, storage data, release
package or physical device was changed by this checkpoint.
