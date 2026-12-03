# Error logging

`error_logging` declares a register window, audit flags and logs of failed
transactions or link parity errors. See the
[register layout](error-log-registers.md#register-layout),
[driver rules](error-log-registers.md#driver-rules) and
[capture and serial delivery](error-log-capture.md).

| Term | Meaning |
| --- | --- |
| Register window | The address range of all banks. `error_logging.registers` declares it |
| Log | One entry of `error_logging.logs`. It watches targets or link parity checkers |
| Target log | A log with `watch`. It watches targets |
| Parity log | A log with `watch_parity: true`. It watches every link parity checker |
| Logger | One entry of `loggers` of a log. It holds one record and has one bank |
| Chain | The loggers of one log, in declaration order |
| Bank | The 64 bytes of registers of one logger. See the [register layout](error-log-registers.md#register-layout) |
| Record | The data that a logger keeps about one error |

| Size of the register window | Rule |
| --- | --- |
| 64 to 2048 bytes | A power of two |
| 4 KiB or larger | A multiple of 4 KiB within the network address space |

The global base aligns to the window size. At 64 bytes per bank, 64 logs of
32 loggers fit in 128 KiB.

## Supported networks

An error log network has one register window with an unconditional mapping.
Access initiators use 32-bit APB4 in one domain. A window has up to 64 logs.
Every window needs a 32-bit network without scheduling levels.

Target logs reject Wishbone and TL-UL initiators, link pipes and address
selection mappings. Target logs observe 32-bit APB4, AXI4, AXI5 and ACE5-Lite
targets. Observed APB4 targets allow one packet in flight and reject
back-to-back mode. AXI4, AXI5 and ACE5-Lite targets can allow several packets.
Observed targets reject multiple target flows, one-direction access, timeouts,
endpoint pipes, exclusive support, atomic support and upsizing. Their
initiators use 32-bit APB4, AXI4, AXI5 or ACE5-Lite with one route class and
no explicit default target.

With user flags and no whole record, both target and reaching initiators must
use AXI4, AXI5 or ACE5-Lite. With a whole record, target and initiator protocol
families must match.

A log in the register window's domain can watch a target in another domain
only when both clocks share one root. A log outside the window's domain can
observe targets outside its own domain. Those targets must share one
clock domain and use APB4, and no observed target can be in the domain of the
log. Both clocks need known periods. Whole records and other network link
crossings are rejected in that configuration.

This last configuration requires a common reset and non-divided clocks. Apply
the [timing constraints](timing-constraints.md#cdc-constraints) to the crossing
bindings.

## Configuration

| Object | Fields |
| --- | --- |
| `error_logging.registers` | `name`, `base`, `size`, `clock_domain` |
| `error_logging.registers.local_address` | Optional target local byte address at `base`, default zero |
| `error_logging.audit_flags` | Named request bits recorded with errors |
| `error_logging.logs` | Log definitions in declaration order |
| `error_logging.revision` | Optional unquoted decimal integer from 0 to 4294967295 for the revision register |
| `error_logging.capture_class` | Boolean, default `true`. Stores the [class](error-log-registers.md#error-classes) seen at the target before the initiator applies `slverr_only` |
| Each log | `name`, `watch` or `watch_parity`, optional `clock_domain`, `whole_record`, `target_address_bits`, `serial_word_bits`, `loggers` |
| Each logger | Optional `accept`, `pass_on`, `offset` |

This definition has one log with a chain of two loggers.

```yaml
schema_version: 10
name: logged
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains:
  - {name: main, clock_port: clk, reset_port: reset_n, test_port: test}
initiators:
  - name: cfg
    clock_domain: main
    protocol: apb4
    data_width: 32
    audit_flags: {audit: privileged}
targets:
  - name: ram0
    clock_domain: main
    protocol: apb4
    data_width: 32
    attributes: amba
    mappings: [{base: "0x0", size: "0x1000"}]
error_logging:
  registers: {name: csr, base: "0x100000", size: "0x1000", clock_domain: main}
  audit_flags: [audit]
  logs:
    - name: fault
      watch: [ram0]
      loggers:
        - {accept: {classes: [decode]}}
        - {}
connectivity: all
output: {backend: verilog, language: verilog_2001}
```

The first logger captures decode errors. Every other record goes to the second
logger.

`watch` lists the data targets to observe. Its order is their arbitration order
at that log. The log and its banks use the clock and reset of `clock_domain`.
If omitted, they use the register window's domain. All logs of the window
share one domain. `whole_record` defaults to `false`.

`whole_record: true` retains every user flag and as many address bits as the
address of the record holds. A definition has at most 32 audit flags, one per
bit in the audit word. Names must be valid and distinct. Each initiator drives
every flag through `audit_flags`, using a constant, a PROT attribute or an
AxUSER bit, optionally inverted. Audit flags grant no access rights. They
require sources no wider than their targets and targets no wider than the
transport.

`revision` sets the register at offset `0x1c` in every bank. Without
`revision`, the register contains the generator version. Major is in bits
23:16, minor in bits 15:8 and patch in bits 7:0. Bits 31:24 are zero. The RTL,
the map and the dependency file then change with the NocLoom version.

Set `revision` for RTL independent of the generator version. The map gives the
value and `capability_given_revision` reads 1. Give each build its own revision.

An empty `loggers` list creates one default logger. A chain has at most 32.
An explicit `offset` fixes the bank's local byte address on the 64-byte grid
for this layout, even if a mapping covers some words. The map and C header
show which words initiators can reach.

By default, an omitted offset puts the first bank at zero or a later bank
immediately after its predecessor. Placement changes only if a mapping takes
a window address from a connected initiator. The generator then reserves
explicit positions and ranks free positions on the 64-byte grid.

A position is class A if all connected initiators can reach every word. A
position is class B if at least one can reach both `ID` and `STATE`. Class A is
part of class B. If class B has enough positions, the generator takes as many
class A positions as possible and the lowest addresses within each class. If
class B has too few positions, the default placement applies. The generator
gives those addresses in ascending order to banks without offsets in declaration
order.

| Bank | Name |
| --- | --- |
| First logger of the first log | The name of the register window |
| First logger of a later log | The name of the log |
| A later logger of a log, with `logger_index` `n` | `<log>_<n>` |

Bank names must be distinct (`NCL_NAME_OUTPUT_COLLISION`).

`registers.local_address` is the target local byte address at the mapping base.
It uses an [address string](address-map.md#target-mappings) and defaults to
zero. The YAML window uses 32 local address bits, or the network address width
if smaller. Every local byte of the window must fit that width.

`base` and `size` define an interval in the global address space. Whole-page
mappings require 4 KiB alignment. A sub-page mapping requires alignment to its
size.

Each piece uses `local = global - base + local_address`. Only the mapped interval
is reachable. Each bank must fit in the window. The offsets in the
[C headers](c-headers.md#error-log-header) use each initiator's window bases.

For `base: "0x100000"`, `local_address: "0x1000"` and `offset: "0x1000"`,
register offset `0x10` is at global address `0x100010`. The C++ field
`AddressMapping::local_address` has the same checks.

| Invalid `local_address` | Diagnostic |
| --- | --- |
| Unquoted value or a value other than a single-line string | `NCL_SCHEMA_TYPE` |
| Invalid address string or an integer above the `uint64_t` range | `NCL_ADDRESS_RANGE` |
| Misaligned local start | `NCL_ADDRESS_RANGE` |
| Local start or mapped interval outside the target address width | `NCL_ENDPOINT_ADDRESS_WIDTH` |

Set `watch_parity: true` for a [parity log](link-parity.md#error-log).

## Filters and forwarding

| Field | Behavior |
| --- | --- |
| `accept.classes` | Accept only the listed classes. Target logs accept `target` and `decode`, and `translation_fault` when a connected [AXI5 untranslated `v2` through `v4`](axi5-untranslated.md#response-codes) pair enables `mmu_flow`. Parity logs accept `parity`. Omitting it accepts all classes. Filtering a target log requires `error_logging.capture_class: true` |
| `accept.flags` | Require specified audit or user flag values. Unlisted flags can have either value. A user flag requires `whole_record: true` |
| `pass_on: rejected` | Pass a record to the next logger only when the filters of this logger reject it. This is the default |
| `pass_on: all` | Pass every record to the next logger when the forwarding path is ready |

A logger captures an accepted record when `record_held` is 0. Software clears
`record_held` to release the record. With `pass_on: rejected`, an accepted
record stops at this logger, even when the logger is full. With
`pass_on: all`, the next logger receives the record whether this logger
holds a copy, rejects it or has no space for it. A full logger on the
forwarding path with `wait_when_full` delays the record for all loggers on
that path. See [capture behavior](error-log-capture.md).

The bank controls are similar to Arm RAS
(`ERR<n>STATUS.V/OF`, `ERR<n>CTLR.FI`), RISC-V IOPMP (`ERR_INFO.v`,
`ERR_CFG.ie`, `ERR_USER0..7`) and RISC-V RERI (64-byte error records,
`status_i.v/mo`, `control_i`).

The two `pass_on` choices work like log rules in software. `all` is like the
iptables `LOG` target, after which later rules still see the event. `rejected`
is like the syslog-ng `final` flag, where a match ends processing.
`accept.classes` masks by class, as the PCI Express AER mask registers mask by
error type. Each logger has an alarm, as each OpenTitan alert class has an
interrupt.

See [capture and serial delivery](error-log-capture.md) for probe holding,
overflow cases, record encoding, miss detection, `target_address_bits`
truncation, serial delivery and `env.logger_wait`.

The first alarm is `nl_o_<log>_alarm` and the others use `nl_o_<log>_alarm<n>`.
An alarm waits for its clock to run. `record_overflow` does not drive alarms.

## Logger limits and software rules

The register window must be reachable in `connectivity`, like a target. C++
declares a target with `log_registers` and sets `Definition::error_logging`.
Set `ErrorLog::watch_parity` to watch checkers. A target log must watch at
least one data target. No data target can be watched twice
across the logs. All logs must use the same register window.

A definition above the limit of logs, loggers, audit flags or
`target_address_bits` produces `NCL_UNSUPPORTED_TOPOLOGY`. So does a misaligned
window, or a bank that is misaligned, overlaps another bank or does not fit the
register window.
