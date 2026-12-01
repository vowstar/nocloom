# Error log capture and delivery

See [error logging](error-logging.md) for configuration, filters and limits,
and [error log registers](error-log-registers.md) for register layout and
driver rules.

## Capture behavior

A failed target packet creates an event on its first failed response word.
A decode miss creates one on its last word. The log records the first failed
response in adapter output order, including when a read and a write fail in the
same cycle. A write response is its own packet and can arrive inside a read
burst.

Each watched target holds one waiting record. The table shows new overflows.

| Case | Record | `record_overflow` |
| --- | --- | --- |
| A probe holds a waiting record, and more failures arrive before the record leaves | The probe drops the later failures | Set at the first logger when the chain takes the waiting record, even if that logger rejects it |
| The waiting record of a probe leaves as a new failure arrives | The probe holds the new failure | No new overflow |
| A full logger has `wait_when_full` set | The record waits. A later failure is dropped at the probe as above | No overflow from the logger itself |
| A logger accepts a record in the cycle software clears its held bit | The new record is held | No overflow from the logger |
| A logger rejects a record that does not wait | The record passes to the next logger if one follows | No overflow from the logger |
| A full logger accepts a record with `wait_when_full` clear | The logger drops the record. `pass_on: all` still passes it to the next logger | Set at that logger |

Waiting in place of dropping has a precedent in the Arm ETMv4 stall control
(TRCSTALLCTLR). Here only the record waits.

A record moves through a chain when no logger on its path makes it wait. A full
logger or a waiting record does not block data traffic or register accesses.

Without `whole_record`, a record of a target error keeps `target_address_bits`
low address bits (default 8, range 0 to `address_width`). It sets
`record_address_partial` whenever fewer bits than the record address width are
kept. On a decode miss that bit is 0, and the address uses the initiator miss
mask and the record address width. A `record_address_partial` of 0 does not
guarantee the complete original address. With `whole_record: false`, target
errors record zero user flags. Decode misses can retain them.

A new recorded packet can start at a read word that follows a gap of two or
more cycles. It can also start after a word of another burst or after a write
response. Each packet contributes at most one failure to the log.
Such a record keeps only the configured low target address bits
(default 8) of its first failed word and sets `record_address_partial`. All
words of a FIXED burst have the burst address.

## Record encoding

Each log packs its routing fields from low bit to high bit in register-table
order: `id`, `initiator`, `target`, then `entry`. Fields of width zero are
omitted. The register bank exposes them as `record_id`, `record_initiator`,
`record_target` and `record_entry`.

| Field | Meaning |
| --- | --- |
| `record_id` | Source AxID of the transaction, zero for APB4 |
| `record_initiator` | Compact index of the initiator observed by this log |
| `record_target` | Compact index of the watched target, or part of an unreachable target and entry pair on a single-target miss |
| `record_entry` | Aligned decode block index of the target, or part of an unreachable target and entry pair on a single-target miss |

This split between requester identity and matched decode-table entry follows
public standards. RISC-V IOPMP uses `ERR_REQID.rrid` for requester ID and
`ERR_REQID.eid` for entry index in table programming order. Arm RAS keeps the
fault address in `ERR<n>ADDR` and leaves source details to the
implementation-defined `ERR<n>MISC` registers.

## Numbering rules

Each log numbers only its own endpoints and entries without padding.

| Item | Rule | Map key |
| --- | --- | --- |
| Watched targets | Numbered from 0 in ascending name order | `endpoint_values.target` |
| Observed initiators | Initiators reaching a watched target, numbered from 0 in ascending name order | `endpoint_values.initiator` |
| Decode entries | Reachable aligned blocks per watched target in target `mappings` declaration order (lowest aligned block first within a mapping), deduplicated | `entries.<target>` |
| Record widths | Address width and `record_id` width derived per log | `record_fields` |

Record endpoint indices are separate from the route-class and target-flow
indices in `definition.target_ids`. Each log sizes `record_initiator`
(`initiator_bits`) and `record_target` (`target_bits`) to 0 bits for fewer than
two endpoints of that kind and `ceil(log2(n))` bits for `n >= 2`.

## Miss detection and address reconstruction

`definition.error_logs.<log>` in the map publishes `endpoint_values`,
`entries`, `reachable_entries` and optional `miss_values`. Programs read the
map for decoding. The comment `/* error_log <log>: ... */` in
`<top>.error_logs.h` repeats these tables for human inspection.

A single-target initiator with address gaps keeps its full miss address on a
decode miss. To mark that miss, the logger writes an unreachable
`(record_target, record_entry)` pair for that initiator. This rule applies for
both values of `capture_class`. With `capture_class` and `whole_record` enabled,
it separates a single-target decode miss from a native target `DECERR`.

Let `m` be the initiator's watched target index, `W` be the number of watched
targets, `E = 2^entry_bits` and `T = 2^target_bits` before fallback.

| Step | Rule |
| --- | --- |
| Width fallback | Widen `entry_bits` by 1 only if a single-target initiator with gaps reaches all `T * E` pairs (`T = 1` and reachable count equals `E`). Let `E'` be the resulting capacity |
| Same-target choice | Pick the smallest `e < E'` absent from `reachable_entries[initiator][target]`, giving `(m, e)` |
| Cross-target choice | If every `e < E'` is reachable on `m` (`T >= 2`), pick `(W, 0)` when `W < T` (the smallest unmapped target index), or `(m ^ 1, 0)` when `W = T` |

Software maps `record_initiator` through `endpoint_values.initiator` and
`record_target` through `endpoint_values.target`.

Apply this table only to requests known to have used physical address decode.
An untranslated request sent to a fixed translation target bypasses that
decode. Its entry can look reachable even when the virtual address lies
outside the entry's physical window.

| Reachability check | Result |
| --- | --- |
| `record_target` unmapped, target absent from `reachable_entries[initiator]`, or `record_entry` absent from `reachable_entries[initiator][target]` | Single-target decode miss. `record_address` holds the miss address |
| Entry reachable | Matched `entries[target][record_entry]` (`base`, `size`). Full address is `base \| (record_address & (size - 1))` when at least `log2(size)` low bits were kept |

When windows overlap, `record_entry` identifies the original entry of the
window selected by physical decode.

A multi-target initiator steers implicit misses to its smallest block with high
bits masked. It uses `(target, 0)` with no separate miss marker.

A `translation_fault` record (class 8) keeps virtual address bits.
`record_address_partial` reports truncation within the stored address field.
Find the width of `address` in the map's `record_fields` and compare it with
the initiator's virtual address width. A narrower field keeps only the low
bits even when `record_address_partial` is 0. Treat the logged address as
complete when the field covers the initiator width and the flag is clear.

If software cannot establish whether a request to a translation target was
physical or virtual, the address space is ambiguous.
This can occur when class capture is off or when an untranslated request
reports a target error other than TRANSFAULT. Report the retained bits with
that ambiguity.

## Serial delivery

`serial_word_bits` selects 8, 16 or 32 bits per crossing word. Its default
is 32. `serial_words` is `ceil(record_bits / serial_word_bits)`.
`transfer_words` reports words per delivery.

Targets in the log's domain deliver directly. On clocks with a shared root,
the probe holds events from target edges until a log edge takes the record.
The first selected log edge at or after effective reset release opens capture.
Events before that edge or during target reset are discarded.

The sender holds the record until its last word enters the asynchronous FIFO.
Delivery ends on receipt of that word. Reset discards incomplete records.

## Progress assumption

If software never clears a full logger with `wait_when_full` set, delivery has
no finite latency bound. The dependency graph records this assumption as
`env.logger_wait` with identifier `F6`.
