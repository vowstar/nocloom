# Diagnostics

Each diagnostic gives a code, field path and message. It can also include a
source location and notes. Report the internal checks below and unlisted codes
such as `NCL_INTERNAL_` as defects. Include the definition.

| Internal check | Condition |
| --- | --- |
| `NCL_CDC_BINDING` | A planned resource or dependency has an invalid binding |
| `NCL_EXCHANGE_COMPOSE` | The composition of the network hardware fails an internal consistency check |
| `NCL_EXCHANGE_DESTINATION_DECODE` | Source destination decoding fails an internal consistency check |
| `NCL_RESOURCE_CYCLE` | Planned resource obligations form a cycle (internal consistency check) |

## Input and output

| Code | Condition |
| --- | --- |
| `NCL_CERTIFICATE_EDGE_FORMAT` | A Lean certificate import edge lacks four columns or its group is not a nonnegative integer |
| `NCL_CERTIFICATE_ALTERNATIVE_GROUP` | A Lean certificate import edge has a nonzero alternative group |
| `NCL_CERTIFICATE_SCOPE` | The `completion` field of a Lean certificate import is missing, malformed or contradictory |
| `NCL_CERTIFICATE_DECLARATION` | A Lean certificate import has a declared wait without its `external_wait` edge, or a malformed `external_components` |
| `NCL_SCHEMA_SYNTAX` | The YAML text cannot be parsed |
| `NCL_SCHEMA_DUPLICATE_KEY` | A mapping repeats a key |
| `NCL_SCHEMA_YAML_FEATURE` | Anchors, aliases, merge keys, explicit tags or more than one YAML document |
| `NCL_SCHEMA_VERSION` | Unsupported schema version |
| `NCL_SCHEMA_REMOVED` | Schema version from 1 through 9 |
| `NCL_SCHEMA_MISSING_FIELD` | Required field missing, including endpoint protocol or width |
| `NCL_SCHEMA_UNKNOWN_FIELD` | Unknown input key, including arbitration fields other than `policy`, or unsupported top-level field |
| `NCL_SCHEMA_TYPE` | Wrong value type or enum value |
| `NCL_SCHEMA_FIELD_VERSION` | `synchronizer_stages` is set without an explicitly clocked graph |
| `NCL_RESOURCE_LIMIT` | YAML exceeds its size, depth or node limit. A map read by `diff` exceeds its size or depth limit |
| `NCL_NAME_INVALID` | A name is not an identifier of 1 to 128 characters, or it starts with `nl_` or `nocloom_`. A Verilog-2001 keyword is also invalid |
| `NCL_NAME_COLLISION` | Two names of one kind are the same |
| `NCL_NAME_OUTPUT_COLLISION` | Two generated modules, files, nets or error log banks get the same name. See [definition](definition.md), [technology cells](technology-cells.md#technology-bindings) and [error logging](error-logging.md) |
| `NCL_INPUT_FORMAT`, `NCL_DIFF_MAP` | Unsupported file extension or invalid comparison map |
| `NCL_UNSUPPORTED_BACKEND` | Unsupported backend or a CDC output request without crossings |
| `NCL_VALIDATION_OPTION` | A cycle limit outside 1 to 1024 |
| `NCL_IO_PATH` | Unsafe output directory or artifact path, including symbolic links |
| `NCL_IO_EXISTS`, `NCL_IO_READ`, `NCL_IO_WRITE` | Output already present, unreadable input or output write failure |
| `NCL_IO_CASE` | Two output files differ only in letter case, and the output directory holds such names as one file. The CLI finds this before it writes, or when a file meets its twin. See [letter case in file names](cli.md#letter-case-in-file-names) |
| `NCL_C_HEADER_NAME` | Two generated C macros or include guards have the same name, or a header file name is longer than 255 bytes |
| `NCL_C_HEADER_RESERVED` | A generated C macro or include guard is reserved in C11 or C++20 |
| `NCL_ADDRESS_TABLE_INPUT` | Artifact set has missing, duplicate or conflicting table inputs |
| `NCL_IPXACT_INPUT` | Invalid IP-XACT vendor, library or version text, or an artifact set that is not from this definition |
| `NCL_IPXACT_NAME` | Two IP-XACT elements of one kind have the same name, such as an initiator and a target of the same name |
| `NCL_IPXACT_STRIPE` | IP-XACT output requested for a definition with `address_stripes` |

See [definition](definition.md), [CLI](cli.md) and [output formats](outputs.md).
The codes of the C++ tree helper are in
[Tree topology helper](#tree-topology-helper).

## Endpoints and transactions

| Code | Condition |
| --- | --- |
| `NCL_ENDPOINT_DATA_WIDTH`, `NCL_NETWORK_DATA_WIDTH` | Unsupported endpoint or resolved network width. Wishbone supports 32-bit and 64-bit data |
| `NCL_DATA_WIDTH_DOMAIN` | Derived initiator or target data width is below 8 bits or not a power of two |
| `NCL_ENDPOINT_ADDRESS_WIDTH` | Endpoint address port width outside its protocol limits, or a mapping's local interval outside that width, including `error_logging.registers.local_address` |
| `NCL_ENDPOINT_TRANSACTION_WIDTH` | Unsupported ID or length width for the endpoint protocol |
| `NCL_UNSUPPORTED_WIDTH` | `transport.data_width` is not 32 or 64 |
| `NCL_AXI4_TRANSPORT_WORD` | `transport_word_bytes` is not 4, 8, 16, 32, 64 or 128 |
| `NCL_TARGET_TIMEOUT` | `timeout.cycles` is outside 16 to 1048576, or the target protocol has no timeout |
| `NCL_TARGET_APB_ACCESS`, `NCL_TARGET_FIXED_BURSTS` | Back-to-back access on a target that is not APB, an invalid `fixed_bursts` value, or `fixed_bursts` on a full AXI target |
| `NCL_WISHBONE_ADDRESS_UNIT` | Wishbone has no address unit, or the unit is not `byte` or `word` |
| `NCL_WISHBONE_CYCLES` | `cycles` is set on another protocol or is not `classic` or `pipelined` |
| `NCL_WISHBONE_OPTION` | Wishbone-only fields on another protocol, invalid retry, burst tags with pipelined cycles, or an unsupported Wishbone endpoint option |
| `NCL_AHB5_PROPERTIES` | The `ahb5` object requires AHB5. HPROT width must be 4 or 7. HMASTER width must be 0 to 32. A nonzero target width must hold each reaching source. Only initiators accept `exclusive: true`. Targets accept only `attributes: amba`, without per-bit overrides |
| `NCL_AHB5_USER_WIDTH` | AHB5 HAUSER exceeds 128 bits or HBUSER exceeds 16 bits |
| `NCL_AXI5_PROPERTIES` | The `axi5` object requires `axi5` or `ace5_lite`. A field is outside its range, `prot: true` comes with `priv_inst` or `pas_width`, or a constraint fails for a connected pair. `axi5.atomic` can also contradict endpoint access or target `atomic`. An `ace5_lite` endpoint breaks an ACE5-Lite rule. See [AXI5 interfaces](axi5.md), [AXI5 atomic transactions](axi5-atomic.md) and [ACE5-Lite interfaces](ace5-lite.md) |
| `NCL_AXI5_UNSUPPORTED` | The `axi5` object enables a property that the network does not support. The message names the property. See the [AXI5 property table](axi5-properties.md) |
| `NCL_AXI5_DATA_WIDTH` | An AXI5 or ACE5-Lite endpoint with data user, poison or trace ports is not 32, 64 or 128 bits wide. One with memory tagging is wider than 256 bits. See [AXI5 data side](axi5.md#data-side) |
| `NCL_AXI5_UNTRANSLATED` | Invalid AXI5 untranslated transaction configuration, version pair, `translation_target` binding, MMU signal width or translation target address width |
| `NCL_AXI5_TRANSLATION_TARGET` | An initiator with untranslated `v1` or `v2`, more than one burst in flight and no `translation_target` reaches no target with `untranslated` |
| `NCL_AXI5_TAGS` | Invalid AXI5 memory tagging width below 64 bits, missing `cache`, or incompatible `untranslated` version or level pair. Also reported for a tag-capable target with packet limit, boundary or reachable window below 64 bytes. See [AXI5 memory tagging](axi5-mte.md) |
| `NCL_ACE5_LITE_OPCODES` | Invalid ACE5-Lite extended opcode property combination, missing required signal width or direction, or short `len_width` for a 64-byte line. See [ACE5-Lite extended opcodes](ace5-lite-opcodes.md) |
| `NCL_TARGET_AHB_BURSTS`, `NCL_TARGET_AHB_HRESP` | Burst shaping or `hresp_width` on a target that is not AHB, an invalid value, or two-bit HRESP on AHB5 |
| `NCL_ENDPOINT_ACCESS` | `access` is not `read_write`, `read_only` or `write_only` |
| `NCL_APB_INITIATOR`, `NCL_AHB_INITIATOR` | Unsupported options on a dedicated initiator |
| `NCL_UNSUPPORTED_PROTOCOL` | Unsupported protocol or endpoint role |
| `NCL_AHB_OUTLET_PROFILE`, `NCL_APB_BURST_OUTLET_PROFILE` | Invalid AHB or APB target profile. Target addresses have at most 32 local bits. APB data widths are 8, 16 or 32 bits |
| `NCL_AXI_LITE_OUTLET_PROFILE` | An AXI4-Lite target needs 32-bit or 64-bit data and at most 32 local address bits |
| `NCL_AXI4_CAPACITY` | [Initiator](transactions.md#initiator-capacity) or [target](target-capacity.md#limits-by-protocol) `max_outstanding` outside its supported values, or an invalid [`capacity_split`](target-capacity.md#split-read-and-write-pools) on a target |
| `NCL_AXI4_CAPACITY_COMBINATION` | Unsupported capacity combination. Covers `max_outstanding` 2 to 16 on APB, AHB or classic Wishbone targets, and above 1 on those initiators. Also covers pipelined Wishbone targets with `exclusive` and `max_outstanding` above 1, or a multi-burst initiator with over 256 routing windows |
| `NCL_AXI4_ID_CAPACITY` | Invalid, unused or unsupported ID table configuration |
| `NCL_AXI4_EXCHANGE_ID_WIDTH` | Target ID cannot hold required flow or exclusive-owner bits |
| `NCL_TARGET_ID_POLICY` | Unsupported target ID policy or an ID port too narrow for the selected policy. Also reported for `folded` when AXI5 or ACE5-Lite features forbid ID folding |
| `NCL_AXI4_NARROW_BURSTS` | Expected `merge` or `merge_modifiable`. AXI4-Lite initiators reject this field |
| `NCL_AXI4_PACKETS` | Invalid pair packet limits or an unsupported initiator for those limits |
| `NCL_TARGET_ATTRIBUTES` | Missing, unsupported or invalid target attribute mapping |
| `NCL_APB5_DATA_USER_WIDTH` | Invalid transport group size or data user width at an [endpoint](user-signals.md#data-user-groups) outside the AXI5 and AHB5 families |
| `NCL_DATA_USER_WIDTH` | Invalid data user width at an AXI5, ACE5-Lite or AHB5 endpoint |
| `NCL_APB5_USER_WIDTH` | APB5 request user exceeds 128 bits or response user exceeds 16 bits |
| `NCL_USER_FLAGS` | Invalid user flags. An AXI user port width outside 1 to 256 bits, or a user port on a protocol without one |
| `NCL_TARGET_EXCLUSIVE` | Invalid exclusive mode, owner flags, monitors or reaching initiators, or an AHB5 target HMASTER too narrow for its owner flags |
| `NCL_AXI5_ATOMIC_TAGS` | Atomic transactions in a network that also has an endpoint with memory tagging. The combination is not supported |
| `NCL_AXI5_ATOMIC_UNTRANSLATED` | Atomic transactions in a network that also has an endpoint with untranslated `v2`, `v3` or `v4`. The combination is not supported |
| `NCL_AXI5_ATOMIC_RESPONSES` | Atomic transactions in a network that also enables three-bit ACE5-Lite response properties (`prefetch`, `write_deferrable` or `shareable_cache`). The combination is not supported |
| `NCL_TARGET_ATOMIC` | Invalid atomic mode, unsupported target protocol or one-direction target with atomic support |
| `NCL_TARGET_READ_INTERLEAVE` | Read interleaving options or their network profile are unsupported |
| `NCL_TARGET_WRAP_START_WORDS` | The target cannot store [WRAP start words](width-conversion.md#wrap-start-words), or the count is outside 1 to `max_outstanding` |
| `NCL_UNSUPPORTED_TOPOLOGY` | Initiator or target count outside 1 to 256. Clock domain count outside 1 to 64 in a clocked graph, or other than 1 without one. An unsupported error-log shape or revision value |

See [protocols](protocols.md), [transactions](transactions.md),
[target capacity](target-capacity.md), [packets](packets.md) and
[error logs](error-logging.md).

## Connectivity and routes

| Code | Condition |
| --- | --- |
| `NCL_CONNECTIVITY_REQUIRED` | No explicit connectivity choice |
| `NCL_CONNECTIVITY_REFERENCE` | Unknown or unreachable endpoint, out-of-range `source_path` or `target_path`, or no mapping within the initiator address limit. Also reported when `default_target` or an initiator needing a target miss path reaches no unshadowed routing window |
| `NCL_CONNECTIVITY_DUPLICATE`, `NCL_CONNECTIVITY_OVERLAP` | Repeated flow pair or overlapping shorthand initiator rows |
| `NCL_CONNECTIVITY_UNUSED_SOURCE`, `NCL_CONNECTIVITY_UNUSED_TARGET` | Unused endpoint or mapping block |
| `NCL_SOURCE_PATH`, `NCL_TARGET_PATH` | Invalid route class or target flow definitions or mapping flow selections, including unsupported [route class connectivity within a page](address-map.md#target-mappings) |
| `NCL_ROUTE_REFERENCE`, `NCL_ROUTE_DUPLICATE`, `NCL_ROUTE_PATH` | Invalid route endpoint, repeated flow pair or invalid path |
| `NCL_SWITCH_ROUTE_MISSING`, `NCL_SWITCH_ROUTE_AMBIGUOUS` | Inferred route absent or not unique |
| `NCL_SWITCH_ROUTE_CYCLE`, `NCL_SWITCH_UNUSED_OBJECT` | Routes that form a [cycle of waits](network.md#route-cycle-report), or an unused node or link |
| `NCL_DEPENDENCY_CYCLE` | A covered [hardware wait cycle](dependency-checks.md), at `network.dependency`. Notes give the waits, rules and ways to break the cycle |
| `NCL_UNSUPPORTED_ARBITRATION` | Unknown arbitration policy |
| `NCL_ARBITRATION_OUTPUT` | Unknown, repeated or single-candidate output override |
| `NCL_ARBITRATION_PRIORITY` | Invalid priority permutation or priority on another policy |
| `NCL_SWITCH_GRAPH` | A topology direction has no `entries` or no `exits` |
| `NCL_SWITCH_IDENTITY` | A topology direction attaches an endpoint more than once in `entries` or in `exits`, or an attachment has an invalid endpoint name |
| `NCL_SWITCH_EDGE_DUPLICATE` | Two links of one topology direction have the same `from` and `to` |
| `NCL_SWITCH_PAIR` | A connected endpoint has no attachment in a topology direction, or no connected pair uses an attachment |
| `NCL_READ_WRITE_PATHS` | A network with [separate or mixed paths](read-write-paths.md) uses an option that is unavailable with separate paths |
| `NCL_AXI4_TOPOLOGY` | A topology direction has no node or more than 128 nodes. A node name is invalid or repeated. A node of a clocked graph has no `clock_domain`. A link or attachment names an absent node. A pipe selects an unknown `slice`, sets `ungated: true` without a slot or sets `bypass_port` without a forward slot |
| `NCL_REFINEMENT_SCOPE` | The requested [read refinement map](read-refinement.md) cannot describe the generated hardware |
| `NCL_AXI4_EXCHANGE_PROFILE` | `transport_word_bytes` of a node or link is not 4, 8, 16, 32, 64 or 128 |
| `NCL_TRANSPORT_WORD_COMBINATION` | Only AXI4 and AXI3 attach directly to a 64-byte or 128-byte node. AXI5 and ACE5-Lite routes cannot cross a 64-byte or 128-byte node or link. Scheduling levels are rejected in any network with a 64-byte or 128-byte word |
| `NCL_LINK_STAGE_POSITION` | A C++ stage list has an unknown `LinkSide`. A stage list has a `word_bytes` other than 4, 8, 16, 32, 64 or 128, or no position of its side has that word width. Two stage lists of a link use one position |
| `NCL_LINK_STAGE_CLOCK` | A stage list names a clock domain other than the domain of its position |
| `NCL_LINK_STAGE_LIST` | A stage list has no pipes or more than 64 pipes, or a listed pipe has no `slice` |
| `NCL_LINK_TIMING` | A `link_timing` value is out of range, names an absent domain, link, position, initiator or target, or repeats an entry. It can also set `turn_ps` on the link wire or `crossing` on a link without a crossing, or a period other than its domain's `period_ps`. In C++ it can also set an unknown `LinkGraph`, or `return_ps` on a receiver or through allowance. YAML reports those two with `NCL_SCHEMA_TYPE` and `NCL_SCHEMA_UNKNOWN_FIELD` |
| `NCL_EXTERNAL_COMPONENT` | An [external component](external-components.md) names an unknown or repeated endpoint, or has fewer than two endpoints. A wait is outside the component, inside one endpoint, for a transfer that the network delivers, or repeated. A buffer is on a channel other than an initiator's response. A YAML channel names both an initiator and a target, or neither |
| `NCL_COMPONENT_WAIT_CYCLE` | Declared waits of [external components](external-components.md) and network routes form [a cycle](external-components.md#rejected-cycles). Notes name each wait, its routes and a fix |
| `NCL_STAGE_PLAN_UNKNOWN` | The stage plan needs an estimate that `link_timing` lacks, or a planned link has a clock crossing other than an asynchronous FIFO |
| `NCL_STAGE_PLAN_UNMET` | No stage placement meets a period, allowance or latency limit of `link_timing` |
| `NCL_TIMING_RESULT` | [Timing results](timing-results.md#diagnostics) or a timing report have a fault, or do not fit the links, positions, stages and modes |
| `NCL_TIMING_RESULT_DESIGN` | Timing results or a timing report are of another design |
| `NCL_TRAFFIC_UNIT` | A rate of a [traffic matrix](link-loads.md#traffic-file) has no unit, a bit unit or an unknown unit |
| `NCL_TRAFFIC_NAME` | A traffic matrix names an unknown initiator, target, clock domain, switch or route class, or uses a name twice |
| `NCL_TRAFFIC_ADDRESS` | A range is empty, misaligned, outside the address space, or has no legal burst start. It can also decode to no connected target that takes the access |
| `NCL_TRAFFIC_UNSUPPORTED` | A flow is outside the [supported traffic](link-loads.md#supported-traffic) |
| `NCL_TRAFFIC_RANGE` | A value of a traffic matrix is outside its range, or a result does not fit a 128-bit fraction |
| `NCL_TRAFFIC_CACHE` | A [cache stage](link-loads.md#cache-stages) needs `fill_bytes`, a unique front or a common external component, or the listed back flows do not match the required rates |
| `NCL_ENDPOINT_PIPE` | Unsupported endpoint pipe configuration |
| `NCL_NODE_PIPE_CONFLICT`, `NCL_NODE_PIPE_UNUSED` | Ambiguous or unused node pipe defaults |
| `NCL_LINK_PARITY` | A `parity_error_port` is missing or not allowed, or a parity log has no link parity or sets an option that it cannot use. See [link parity](link-parity.md#configuration) and its [error log](link-parity.md#error-log) |

See [network](network.md), [arbitration](arbitration.md) and [pipes](pipes.md).

## Address selection and shorthand

| Code | Condition |
| --- | --- |
| `NCL_ADDRESS_OVERLAP`, `NCL_ADDRESS_CONDITION` | Conflicting mappings or invalid selection conditions |
| `NCL_ADDRESS_INPUT`, `NCL_ADDRESS_SELECTOR` | Invalid or unused address inputs or selectors |
| `NCL_TEMPLATE_CONFLICT`, `NCL_TEMPLATE_FIELD` | Overlapping template fields, empty template or forbidden template field |
| `NCL_TEMPLATE_REFERENCE`, `NCL_TEMPLATE_UNUSED` | Unknown or unused template |
| `NCL_GROUP_NAME`, `NCL_GROUP_REFERENCE` | Ambiguous group name or unknown member |
| `NCL_GROUP_DUPLICATE`, `NCL_GROUP_UNUSED` | Repeated group member or unused group |
| `NCL_MIRROR_RENAME`, `NCL_MIRROR_OVERRIDE` | Invalid suffix transformation or invalid mirrored link override |
| `NCL_ADDRESS_WIDTH` | Global `address_width` outside 2 to 48 |
| `NCL_ADDRESS_RANGE` | Invalid address string or mapping range, alignment or size. Includes `error_logging.registers.local_address` |
| `NCL_STRIPE_SHAPE` | Invalid striped region member count, stripe size, alignment, range, member or reaching initiator protocol, data width, access, exclusive mode, read side effects or `when` condition |
| `NCL_STRIPE_CONNECTIVITY` | A route class reaches some members of a striped region but not all |
| `NCL_STRIPE_LINE` | Invalid `line_bytes`, stripe size or base not a multiple of `line_bytes`, or a member local interval aliases another mapping or region |

See [address maps](address-map.md) and [definition shorthand](definition.md).

## Clocks and scheduling

| Code | Condition |
| --- | --- |
| `NCL_DOMAIN_REFERENCE`, `NCL_RESET_PORT` | Unknown or unused clock or reset binding, or invalid reset handshake |
| `NCL_ENDPOINT_CLOCK_GATING` | An explicit endpoint setting requires automatic gating and a gated domain. A shared gate requires both zones |
| `NCL_CLOCK_DIVISION` | Invalid ratio, division ratio product above the 64-bit range or incompatible `ratio` and `enable_port` |
| `NCL_CLOCK_ROOT` | Unknown or missing clock root, or clock roots without a clocked graph |
| `NCL_CLOCK_EDGE` | Invalid or cyclic parent. Selected domains need a parent on the same root. Other domains have no parent |
| `NCL_EXCHANGE_CLOCK_ASSIGNMENT` | A node names an undeclared clock domain, or a declared domain of a clocked graph has no endpoint and no node |
| `NCL_EXCHANGE_CLOCK_BINDING` | A register receives logic of an asynchronous clock domain without a crossing. An [error log](error-logging.md#supported-networks) in the register window's domain that watches a target in an asynchronous domain produces it. Every other case is a failed internal check |
| `NCL_CDC_KIND` | Crossing `kind` is not `async`, `related` or `edge_aligned` |
| `NCL_CDC_PERIOD_RANGE`, `NCL_CDC_DEPTH_RANGE`, `NCL_CDC_STAGES_UNSUPPORTED` | Unsupported period, depth or synchronizer chain length |
| `NCL_CDC_PERIOD_RELATION` | A declared domain period differs from the exact period or is below the minimum spacing of a chain with an enable port |
| `NCL_CDC_PERIOD_UNUSED` | Unused clock domain period declaration |
| `NCL_CDC_CROSSING_SAME_DOMAIN`, `NCL_CDC_CROSSING_DUPLICATE`, `NCL_CDC_CROSSING_UNUSED` | Same-domain, duplicate or unused crossing override |
| `NCL_CDC_KIND_FIELD` | An option does not apply to the selected crossing kind |
| `NCL_CDC_RELATED_ENABLE_PORT`, `NCL_CDC_RELATED_ROOT`, `NCL_CDC_RELATED_RESET` | Enable port, root relationship or independent reset unsupported for related clocks |
| `NCL_CDC_FAST_RELATED_DEPTH` | Fast related crossing depth differs from two |
| `NCL_CDC_EDGE_ALIGNED_RELATION` | Neither endpoint is an edge ancestor of the other |
| `NCL_QOS_LEVEL`, `NCL_QOS_MAP` | Invalid fixed level, AxQOS map or target `axqos_levels`, or incompatible initiator options |
| `NCL_TARGET_REGION` | A mapping `region` above 15 or without `region_port`, `region_port` on a target other than `axi4`, `axi5` or `ace5_lite`, or on an initiator |
| `NCL_QOS_SHAPER`, `NCL_QOS_MARKER` | Invalid byte budgets, levels, threshold or required companion configuration |
| `NCL_QOS_PROFILE` | Unsupported endpoint, width, whole-burst or marker-pipe combination. AHB sources accept fixed levels only, to full AXI targets when nonzero. For an [endpoint outside the profile](scheduling.md#fixed-levels) that the first initiator selects, the field is its `protocol`, `data_width`, `access`, `timeout` or `exclusive`. Width adapters in the APB profile name `transport.transport_word_bytes` or `topology` |

See [clocks and resets](clocks-and-resets.md) and [scheduling](scheduling.md).

## Tree topology helper

The C++ function `tree_topology` returns these codes. It also returns
`NCL_NAME_INVALID` for an invalid name and `NCL_SWITCH_UNUSED_OBJECT` for a
node that is on no route.

| Code | Condition |
| --- | --- |
| `NCL_TREE_NODE_COUNT` | Node count outside 1 to 128 |
| `NCL_TREE_INITIATOR_COUNT` | No initiator name |
| `NCL_TREE_TARGET_COUNT` | No node has a target |
| `NCL_TREE_NODE_DUPLICATE` | A node name occurs more than once |
| `NCL_TREE_INITIATOR_DUPLICATE` | An initiator name occurs more than once |
| `NCL_TREE_TARGET_DUPLICATE` | A target name occurs more than once |
| `NCL_TREE_ROOT_COUNT` | No node or more than one node is without a parent |
| `NCL_TREE_PARENT_MISSING` | A parent names an absent node |
| `NCL_TREE_PARENT_SELF` | A node is its own parent |
| `NCL_TREE_CYCLE` | The parent links contain a cycle |

See the [tree topology helper](library.md#tree-topology-helper).

## Mesh topology helper

The C++ function `mesh_topology` returns these codes. It also returns
`NCL_NAME_INVALID` for an invalid endpoint name.

| Code | Condition |
| --- | --- |
| `NCL_MESH_DIMENSIONS` | A zero dimension or a grid with more than 128 cells |
| `NCL_MESH_ENDPOINT` | An endpoint list outside 1 to 256. Duplicate attachments within a role, out-of-grid coordinates or `MeshEndpoint::flows` outside 1 to 32 |
| `NCL_MESH_CONNECTIVITY` | `all` with a pair list, an unknown endpoint, an out-of-range `source_path` or `target_path`, a repeated admitted flow pair or an endpoint without an admitted pair |

See the [mesh topology helper](library.md#mesh-topology-helper).

## TileLink

| Code | Condition |
| --- | --- |
| `NCL_TILELINK_PROFILE` | Invalid TileLink field, width, port option, target capacity or target flow count. TileLink targets reject `timeout.on_expiry: error`. TileLink fields on other protocols are rejected |

TL-UH targets reject invalid maxima, capacity outside 1 to 16, a source width
below the context encoding, unaligned mappings and exclusive monitors with
`NCL_TILELINK_PROFILE`. TL-UH initiators also reject an effective address width
below `log2(max_transfer_bytes)` with this code.

TileLink fields on other protocols report
`This field requires protocol tl_ul or tl_uh`. An invalid maximum does not
also report insufficient `size_width`. Unknown protocol options produce
`NCL_SCHEMA_UNKNOWN_FIELD`.
