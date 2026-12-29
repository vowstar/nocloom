# Map fields

See [definition](definition.md) for YAML fields and [outputs](outputs.md) for
formats. Profile-specific JSON records appear only for that profile.

## File and ports

| JSON path | Content |
| --- | --- |
| `format_version`, `generator`, `module` | Map format number, tool name and top module |
| `_license` | SPDX identifier, permission scope and the output and project license paths |
| `ports` | Port `name`, `direction`, `width`, `endpoint`, `signal` and owning `clock`. The clock is empty for ports with no owning clock |

## Configuration and resources

| JSON path | Content |
| --- | --- |
| `definition.name`, `definition.address_width`, `definition.initiators` | Definition name, global address width and initiator names |
| `definition.targets` | Target `name` and global bounds `begin` and `end` in bytes, excluding `end`. Optional `local`, `when` and `flow` give the local address, selection condition and target flow. A [striped region](address-stripes.md) member records `stripe` and `index` in place of `begin` and `end` |
| `definition.stripes` | [Striped regions](address-stripes.md) with `name`, `begin`, `end`, `stripe_bytes`, optional `line_bytes` and `members` (`target`, `flow`, `local`, `index`) |
| `definition.transport` | `data_width`, `id_bits`, `len_bits`, `max_outstanding`, `transport_word_bytes` and optional `id_table_entries` |
| `definition.transport.packet_limits` | Per-pair packet size and boundary limits in bytes |
| `definition.transport.narrow_bursts` | Initiators with `narrow_bursts: merge_modifiable` |
| `definition.topology` | Request and response graphs with nodes, links, endpoint attachments, word widths and pipe settings. `generated` marks automatic graphs. `read_write` is `separate` or `mixed`, and with mixed paths each node and link has `shared` or `separate` |
| `definition.connectivity` | Connected `source` and `target` pairs. `flow_pairs` lists admitted flow pairs when needed |
| `definition.topology.routes` | Explicit route entries with endpoint names, node names and any nonzero `source_path` (route class index) and `target_path` (target flow index) |
| `network.request_routes`, `network.response_routes` | Route `entry`, `exit` and `hardware_nodes`, with `source_paths` and `target_path` when needed |
| `network.read_write`, `network.request_nodes`, `network.response_nodes` | `shared` for shared read and write paths, `separate` or `mixed`, and the generated node names by graph |
| `network.path_boundaries` | Each join or split of mixed paths, with its `kind`, the logical link name, side and clock domain |
| `network.read_request_nodes`, `network.read_response_nodes`, `network.read_request_routes`, `network.read_response_routes` | With separate read and write paths, the node names and routes of the read graphs. The other node and route fields name the write graphs |
| `network.admission` | Per-source read and write route matches, with target, route address and address plane signals when present |
| `network.resources` | Resource name, role and payload width, with capacity, domain and pipe settings where recorded |
| `network.storage` | Resource, payload and control signals, acquire and release signals, and clock where recorded. `axi4` and `axi3` targets with `max_outstanding` above 16 or `capacity_split` record their [row tables](target-capacity.md#storage) under `burst_service/<target>/read` and `burst_service/<target>/write`. Read-capable row tables also record their two shared response words |
| `network.link_stages` | Each link with stage lists. It has `link`, the switch names `from` and `to`, and the position word widths `sender_words` and `receiver_words` in bytes. Its `stages` are in data flow order. See [stage lists](pipes.md#stage-lists) |
| `network.adapters` | Width conversion stages with `name`, `segment`, `direction`, `kind`, `wide_bytes`, `narrow_bytes` and optional `clock_domain`. A `serializer` splits a word and a `deserializer` joins words |
| `network.formal` | Observation signal bindings for sources, targets and scheduling |
| `network.interleaved_targets` | Targets classified for read interleaving. Actual overlap requires multiple pending reads and distinct IDs or contexts |
| `network.wrap_start_words` | One entry per eligible [WRAP merge](width-conversion.md#wrap-start-words). `target` names the port, `stores` counts its stores and `reads` gives its read capacity. `waits` describes admission for a start-word store |
| `definition.endpoint_protocols` | Protocol names grouped by initiator and target. A common target protocol can appear as one name |
| `definition.endpoint_transactions` | Port ID and length widths, access modes, route classes and target flow counts |
| `definition.endpoint_address_widths` | Address width by initiator, target and transport |
| `definition.endpoint_data_widths`, `definition.target_data_widths`, `definition.apb_target_data_widths` | Port and transport data widths, with separate records for changed target widths and APB target widths below 32 bits |
| `definition.address_inputs`, `definition.address_selectors`, `network.address_selectors` | Address selection ports, selector conditions and their signal bindings |
| `definition.default_targets` | Explicitly selected miss targets |
| `definition.translation_targets` | Configured translation target by initiator name |
| `definition.address_selection_holes` | Coverage by initiator when the network has more than 16 selectors. `possible` is true if a selector assignment leaves an unmapped address or the search reaches its budget. `exact` is false when `possible` is based on the budget |
| `definition.local_decode_misses` | Initiators that answer decode misses without sending a network request |
| `definition.outstanding` | Configured capacities by endpoint, plus `target_capacity_splits.<target>` (`reads` and `writes`) when a target sets [`capacity_split`](target-capacity.md#split-read-and-write-pools) |
| `definition.outstanding.initiator_id_tables` | Ordering-key limits for multi-burst initiators where recorded |
| `definition.target_id_bits` | Effective target ID widths for multi-burst, target-monitor or native atomic profiles |
| `definition.target_ids` | Target ID layouts in `ports`, compact route-class and target-flow indices, and folded transaction `route_bits` and `route_fields`. See [target identifiers](transactions.md#target-identifiers) for when these fields appear. See [target monitor IDs](exclusive-access.md#target-monitor-ids) for the `exclusive` policy of a port. |
| `definition.exclusive_targets` | Exclusive modes and owner flag order. Network monitors also list reservation counts and granule sizes in bytes |
| `definition.atomic_initiators`, `definition.atomic_targets` | Atomic-enabled initiators and target atomic modes (`target` or `network`) |
| `definition.target_timeouts` | Target watchdog settings |
| `definition.ahb_bursts`, `definition.ahb_hresp_widths` | AHB burst shaping and response widths |
| `definition.ahb5_properties`, `definition.tilelink`, `definition.wishbone` | Protocol properties and endpoint options |
| `definition.apb_back_to_back_targets` | APB targets with back-to-back access enabled |
| `definition.fixed_bursts_single` | Dedicated targets serving FIXED beats individually |
| `definition.read_side_effects_targets` | Targets using exact packet shapes |
| `definition.target_attributes`, `definition.user_flags` | Target attribute bits and the endpoint mappings of user flags |
| `definition.data_user`, `definition.response_user` | Data-user and response-user widths at the endpoints and in the network |

## Clocks, cells and logs

| JSON path | Content |
| --- | --- |
| `definition.reset_ports` | Reset port names in `name` |
| `definition.test_ports`, `definition.enable_ports`, `definition.ungate_ports` | Test, enable and ungate port names |
| `definition.domain`, `definition.clock_port`, `definition.reset_port` | Domain and its clock and reset ports in the single-domain record |
| `definition.clock_roots`, `definition.clock_domains` | Root and domain names, clocks and domain reset ports |
| `definition.test_port`, `definition.enable_port`, `definition.ungate_port`, `definition.gated`, `definition.reset_synchronizer` | Single-domain settings also used in domain entries when applicable |
| `definition.clock_domains[].clock_root`, `definition.clock_domains[].edge_parent`, `definition.clock_domains[].ratio` | Root clock, parent domain and clock rate ratio where configured |
| `definition.endpoint_clock_domains` | Clock-domain assignments by endpoint |
| `definition.clock_crossings` | Configured domain pairs and crossing options |
| `definition.clock_roots[].period_ps` | Known physical input period in ps |
| `definition.clock_domains[].period_ps` | Effective domain period in ps when known |
| `clock_period_sources` | Period source for each domain. `declared` gives an exact declaration. `promised` gives a minimum spacing declaration. `derived` gives a calculated value. `unknown` marks an unknown period. |
| `definition.register_reset` | Synchronous style when selected |
| `definition.synchronizer_stages` | Effective global crossing synchronizer setting |
| `definition.clock_gating` | `true` when automatic gating is enabled |
| `definition.endpoint_clock_gating` | Non-default endpoint settings grouped by `initiator` or `target` and endpoint name |
| `network.clock_gates` | Gate owner, clock domain, zone, register count and control nets |
| `network.endpoint_clock_gating` | Explicit endpoint settings, generated gate counts and zone clock selections |
| `network.cdc` | Object domains, cuts, registers, synchronizer stages and status of physical obligations. See [CDC timing constraints](timing-constraints.md) |
| `network.cdc.cuts[].unknown_period_domain` | Domain with an unknown period when exactly one crossing period is unknown and `depth_source` is `fallback` |
| `network.cdc.cuts[].full_rate_min_clock_ratio` | Minimum clock ratio for full rate on a fallback related crossing, set to 2 |
| `network.cdc.cuts[].inherited_level` | An asynchronous cut includes this record when logic uses the level. `send` names the sending register. `sync` lists the receiving stages. `slots` lists the three-bit registers in slot order. The cut adds the [timing obligations](timing-constraints.md#cdc-path-obligations) `inherited_level_max_delay` and `inherited_level_slot_max_delay` |
| `network.cdc.registers` | Register bindings or synchronizer instances and stage indices |
| `cells` | Technology bindings and actual instance paths |
| `definition.log_registers` | Bank names, local addresses (`base`) and `bank_bytes`. Banks record layout, log and logger indices, capabilities, and reachability when limited. Registers record names, offsets, lowest bits, widths, access, values or reset values, units and descriptions. The window also records error classes, access kinds and unmapped access behavior. With more than one bank, `banks` lists every bank |
| `definition.error_logs` | Register window, watched targets, alarm ports, stored fields, serial lengths, per-log endpoint values, entries, reachable entries, miss values and audit flag names. Target logs store `class` with `error_logging.capture_class: true`. A parity bank reports class 4 from its checker record |

In `definition.error_logs.<log>`, `entries` and `reachable_entries` describe
physical decode. An entry value does not establish that a request used that
decode. For class 8 (`translation_fault`), the stored `address` holds virtual
address bits. Compare its width in `record_fields` with the initiator's virtual
address width. A narrower field holds only the low bits even when the stored
`address_partial` bit is 0. For address interpretation, see
[address reconstruction](error-log-capture.md#miss-detection-and-address-reconstruction).

The map and bundle store whole periods as numbers when they fit in an unsigned
64-bit integer. Larger values use a decimal string. Fractional periods use
`whole`, `numerator` and `denominator` to represent `whole + numerator / denominator`
picoseconds. The same number and string formats apply to `whole`.

Crossing `depth_source` is `formula`, `fallback` or `explicit`. A synchronizer
entry identifies its instance and stage instead of a plain register name.

Clock-gate `zone` values are `protocol`, `transport` and `shared`. With
explicit endpoint settings, `zones` lists `protocol`, `transport` or both.
Count the records for an
owner to find its number of gates. `remaining` names the two-bit open-edge
count. `enable`, `idle` and `wake` name the gate control nets.

For example, `network.endpoint_clock_gating.initiator.<name>.gate_count`
counts the gates of one initiator.

Each explicit endpoint record contains the Booleans `protocol`, `transport`
and `single_gate`. In the network record, `protocol_clock` and
`transport_clock` each report `gated` or `domain`. The definition record used
by `diff` omits settings equal to the default.

## Link parity

`network.link_parity` is present when [link parity](link-parity.md) is on.

| JSON path | Content |
| --- | --- |
| `header`, `payload` | The protected parts |
| `checkers[]` | One checker: `name`, `link`, `direction`, `clock_domain`, `position` (`adapter` or `link_end`), `word_bytes` and `launch_kept` |
| `checkers[].valid`, `checkers[].ready` | The fragment handshake at the checker input |
| `checkers[].header_error`, `checkers[].payload_errors` | Header error and the error of each payload lane, lane 0 in bit 0 |
| `checkers[].header_event`, `checkers[].payload_event` | One cycle high for each report |
| `checkers[].blocked`, `checkers[].reported` | The block register, and the register that holds a report for one cycle |
| `domains[]` | Each domain with checkers: `clock_domain`, `port` and its `error` register |

A net value `value/N` names the net `nl_internal_vN` of the generated module.

## Behavioral contracts

These names are relative to `definition.contract`.

| Field | Rules |
| --- | --- |
| `profile`, `routing`, `progress`, `capacity` | Exchange profile, route selection, progress and shared or split capacity |
| `connectivity` | Admission, miss responses and untranslated routing. When `local_decode_misses` is present, the miss rule names the local path and `target_fallback` describes any target path. For misses sent to a target, a named default takes precedence over implicit selection. `translation_target` and `untranslated_address_map` record how untranslated requests route |
| `transport_address`, `address_transform`, `start_address` | Restored addresses, target local address and burst start address |
| `stripes` | Striped region address formulas, packet cuts, serialization and exclusive rules when `address_stripes` is present |
| `burst_admission`, `attributes`, `omitted_attributes`, `target_attributes` | Burst limits and endpoint attribute handling. `omitted_attributes.AxQOS_present_on` and `AxREGION_present_on` list the physical ports in each group |
| `unmapped`, `target_response`, `read_error`, `write_error`, `write_last_mismatch` | Error handling in the exchange |
| `write_data_unstrobed_bytes`, `user_flags`, `data_user`, `response_user` | Inactive byte values and user sidebands |
| `internal_failure_encoding` | Failure classes carried in responses inside the network. The `classified` format distinguishes `decode` and `target`. The `compact` format carries one failure class |
| `axi_initiator_failure_responses` | The response code sent at each AXI initiator port for each kind of failure (`decode_miss`, `target_decerr`, `target_slverr`, `refused_transfer`, `timeout_on_expiry_error`, `other_failure`). `decode_miss` covers address and connectivity misses, including ordinary misses inside a decoded page. The timeout failure code applies to failed work. A mapped exclusive write without a match in the network monitor or the reader table returns OKAY under `on_expiry: error` |
| `endpoint_widths`, `endpoint_widths.narrow_bursts_default` | Conversion and narrow-burst handling |
| `packets`, `packets.narrow`, `packets.narrow_exclusive` | Packet limits and issue rules. Narrow packet rules include how target `exclusive` affects cuts |
| `ordering`, `target_id`, `target_outstanding` | Ordering, ID guarantees and [target capacity](target-capacity.md) (`targets` gives per-target rules in a network with a row table. Other multi-entry full AXI pools use `local_completion`. `split` appears when `capacity_split` is set) |
| `lite_ingress.outstanding`, `lite_ingress.id_table` | Lite pipeline capacity and direction-key limits |
| `apb_ingress`, `ahb_ingress`, `axi3_ingress`, `axi3_egress` | Protocol adapter rules |
| `apb_targets`, `apb_target_words`, `apb_back_to_back` | APB target and word access behavior |
| `ahb_targets`, `ahb_targets.data_width`, `ahb_bursts`, `ahb5_properties`, `fixed_bursts`, `dedicated_dialects` | Dedicated target transformations and AHB5 sidebands |
| `wishbone` | Wishbone cycle modes, widths, retry and read SEL handling. `outputs.initiators` gates the registered ACK and ERR with CYC, and with STB in classic mode. `outputs.targets` are registered. `registered_feedback` records burst tag termination, packet order and error rules |
| `tilelink`, `tilelink_uh`, `tilelink_uh_target` | TileLink operations, source reuse, response order, error mapping and progress |
| `target_timeout`, `exclusive`, `exclusive_access`, `atomic` | Watchdog, exclusive monitor and atomic rules. `target_timeout.targets` gives the count, expiry, response and interface rules for each timed target |
| `reset`, `crossing`, `physical_obligations` | Reset assertion, release, crossing coordination and timing obligations |
| `arbitration` | Effective policies, candidates, override origin, priority and waiting bounds |
| `arbitration.service`, `arbitration.qos` | Service conditions, levels, shapers and markers. `physical_AxQOS` lists physical QoS ports. A held response grant releases at a packet or segment tail |
| `arbitration.qos.inherited_level` | Inherited level propagation |

Use `axi_initiator_failure_responses` for the code at an AXI port. Shared rules
can describe a decode failure as DECERR inside the network even when every
AXI port returns SLVERR. When an AXI initiator sets `slverr_only` and the
network keeps the classified encoding, `unmapped` and each `subpage_remainder`
end in `_SLVERR_at_slverr_only_initiators`. This includes the
`subpage_remainder` under `ordinary_mappings` beside address stripes. A log
that records the class uses the internal encoding.

Ordinary decode misses from initiators with a shaper or marker use a target
response path.
See [decode misses](address-map.md#decode-misses) for the conditions and target
selection rules.

An output policy records `set_by` as `default` or `output`. Per-output wait
bounds require the consumer and endpoint duties in
[progress](timeout-and-progress.md).
