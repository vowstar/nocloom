#pragma once
#include "axi5_ports.hpp"
#include "id_class.hpp"

#include "component.hpp"
#include "exclusive.hpp"
#include "mapping_decode.hpp"
#include <nocloom/definition.hpp>
#include <optional>

namespace nocloom::detail {

// Internal full AXI target outlet. One admitted burst packet supplies one descriptor. The
// single-entry and slot-table paths can use a separate width merger. A row-table outlet
// shares two target words across its reads. See docs/target-capacity.md for admission,
// response storage and retirement. A common reset cancels the outlet, transport and target.
// The constant part of a target's route word (Axi4OutletProfile::id_route). AxID lies
// direction_bits up, and a source with direction takes its write direction in bit 0.
struct TargetIdRoute {
  struct Source {
    // Per source route class: its number in the route word and the total ID partition.
    std::vector<std::uint64_t> flows{};
    std::vector<IdClassInterval> ranges{};
    bool direction = false;
  };
  std::vector<Source> sources{};             // parallel to id_sources
  std::vector<std::uint64_t> target_paths{}; // per target flow: its number in place
  unsigned direction_bits = 0;
};
// The key of a target ID above its flow number (Axi4OutletProfile::id_key): the index of the
// request's route class among those that reach the target, then the low id_bits of its AxID.
struct TargetIdKey {
  struct Source {
    // Per route class of the source: its index at this target, and the total ID partition.
    std::vector<unsigned> flows{};
    std::vector<IdClassInterval> ranges{};
  };
  std::vector<Source> sources{}; // parallel to id_sources
  unsigned index_bits = 0;
  // The widest AxID of the reaching sources; absent takes the whole network ID field.
  std::optional<unsigned> id_bits = std::nullopt;
};
// Reaching initiators that can issue exclusive pairs, in source order.
// An owner is an initiator, its AxID and the owner flags that change between its requests.
// A shared port keeps its owner flags and checks the last reader before issuing AW.
struct ExclusiveIdPlan {
  struct Source {
    unsigned index = 0;
    unsigned axid_bits = 0;
    std::vector<unsigned> flags{}; // changing owner flags, the first directly above the AxID
  };
  std::vector<Source> sources;
  unsigned owner_bits = 0; // the widest AxID with its flags, below the initiator index
  bool shared = false;
};

struct Axi4OutletProfile {
  std::string name;
  unsigned data_bits = 32;
  unsigned id_bits = 0;
  unsigned packet_len_bits = 8;
  unsigned source_bits = 0;
  bool start_address = false;
  // Global input, the burst at the local address of the mapping holding its start (whole 4 KiB
  // pages or power-of-two sub-pages of at least one word, in base order); none passes every
  // address. Each packet decodes once: a packet never crosses a mapping edge (the source cuts
  // it there), and one starting outside every mapping answers DECERR on every beat.
  std::vector<AddressMapping> mappings;
  unsigned address_bits = 32;
  unsigned transport_address_bits = 0; // zero derives max(32, address_bits)
  // Arrival block of the outlet's global addresses (AddressBlock).
  AddressBlock arrival{};
  // Absorb every write locally: all W beats drain, then one SLVERR B, and the
  // AW/W/B faces never assert.
  bool read_only = false;
  // Answer every read locally: SLVERR with zero data on every beat, and the AR/R faces never
  // assert.
  bool write_only = false;
  // Compact a known local miss into a tagged length word. Native target RRESP is mapped
  // independently on every beat. No target error changes the following beats.
  bool failure_classes = false;
  bool decode_flag = false; // BurstProfile::decode_flag
  // Mapped AxCACHE/AxPROT; absent carries the source attributes through.
  std::optional<TargetAttributes> attributes = std::nullopt;
  // Zero builds no timer. Otherwise cycles of the watchdog, from 16 to 1048576
  // (Logic::watchdog) fail the target until the common reset: later beats and bursts are absorbed
  // after the window decode and answer SLVERR with timeout_error_on_expiry, else nothing. An
  // asserted AWVALID, WVALID or ARVALID stays with its payload (a frozen copy) until accepted, no
  // further W beat is sent, BREADY and RREADY stay high, and nl_status_timed_out goes high.
  unsigned timeout_cycles = 0;
  bool timeout_error_on_expiry = false;
  // AXI4 and AXI3 support 1..16, 32, 64 or 128 packet entries. AXI5 and ACE5-Lite
  // support 1..16 shared entries. A split assigns separate read and write row tables.
  // Report expiry can reclaim entries silently. On normal completion the single entry returns
  // with the final response. Multi-entry pools return the entry
  // one cycle later. Before timeout, a port can accept B into a pipe or park it while a write
  // match is pending. A two-part B needs both parts for completion. A pooled slot table holds
  // unowned IDs in its return stage. A pooled row table discards unowned responses on an outlet
  // handshake and also discards an owned R that matches no eligible read on the per-beat path.
  // With field or folded IDs, a mismatched R can give the oldest eligible read SLVERR. Local
  // writes precede later writes of their ID. Local reads wait for earlier issued reads to be
  // received and for earlier local reads. Row tables also wait for blocking buffered tails.
  // See docs/read-responses.md and docs/target-capacity.md for each layout's port rules.
  unsigned max_outstanding = 1;
  // Read and write quotas on a read-write AXI4 or AXI3 target. Each is positive and
  // their sum is max_outstanding. A split has separate tables and no shared last entry.
  std::optional<TargetCapacitySplit> capacity_split = std::nullopt;
  // Shared rows or separate read and write tables. Read-capable outlets share two read words.
  bool compact_rows = false;
  // Observe response arbitration and order-table transitions in the verification fixture.
  bool monitor_capacity = false;
  // Narrow-to-wide target merge fused directly into the compact outlet.
  bool fused_merge = false;
  // Load wide data registers from their own occupancy: the R stage keeps two data entries named by
  // a head bit, and the W entry loads whenever it is free or leaving. The beats and their cycles
  // stay the same; only the data loads stop waiting on the network's ready and valid.
  bool early_data = false;
  // Low address bits kept in compact read rows (0 omits the read cursor when unused) and compact
  // write rows (0 unless error logging or network exclusive monitoring observes write addresses).
  unsigned read_cursor_bits = 0;
  unsigned write_address_bits = 0;
  // Single reachable initiator with constant per-direction source code; omits stored source bits.
  bool constant_source = false;
  // The global indices of the sources reaching the target, with their part of the key in id_key.
  // A target ID is the flow number in its lowest bits, the key's index above it, then AxID.
  // The network gives a port narrower than these fields the folded form below.
  std::vector<unsigned> id_sources{};
  TargetIdKey id_key{};
  // For a port narrower than the key, XOR the slices of the transaction word to fill the bits
  // above the flow number. Requests that share the result follow the ordering of one AXI ID.
  // The sources are parallel to id_sources, and id_key is not read.
  std::optional<TargetIdRoute> id_route = std::nullopt;
  // Weft response steering tag width (message.hpp point 12); every response
  // returns its request's tag. Zero omits the field.
  unsigned tag_bits = 0;
  unsigned user_bits = 0; // network user flags (message.hpp point 13)
  // The byte group width of the data_user field (message.hpp point 20) and its layout.
  unsigned data_user_bits_per_byte = 0;
  ByteGroups byte_groups{};
  // The AXI5 data side ports of an axi5 target, and whether the outlet moves byte groups between
  // them and the data_user field; otherwise it sends zero groups.
  Axi5DataPorts data_ports{};
  bool carry_groups = false;
  // The outlet drives AxLOOP low. AxIDUNQ marks tagged accesses. AWIDUNQ also marks enabled
  // Prefetch, WriteZero, InvalidateHint, WriteDeferrable and UnstashTranslation operations.
  // The outlet ignores the target's response IDUNQ and LOOP inputs.
  Axi5EchoPorts echo{};
  unsigned response_user_bits = 0;
  // AxUSER bit i: a constant or AttributeSource::User naming a flag by index; empty has no port.
  std::vector<AttributeBit> user{};
  // The AXI5 request ports of an axi5 target, from the AXI5 attributes of the request user field
  // (axi5_ports.hpp, the top axi5_attributes.bits() of user_bits).
  Axi5RequestPorts axi5_ports{};
  Axi5Attributes axi5_attributes{};
  // True when some initiator routes untranslated requests here via translation_target: untranslated
  // requests bypass physical mapping checks and keep their full initiator address verbatim.
  bool translation_target = false;
  // Sources with seven-bit HPROT reaching the target's AxDOMAIN ports. The
  // metadata offset points to HPROT[6] in the request user field.
  std::vector<unsigned> ahb5_domain_sources{};
  unsigned ahb5_shareable_offset = 0;
  // AWREGION and ARREGION: the AddressMapping::region of the mapping holding the request.
  bool region_port = false;
  // AWQOS and ARQOS: entry L for a request at scheduling level L (the request field of level_bits),
  // entry 0 without the field. Empty has no port.
  std::vector<unsigned> axqos_levels{};
  unsigned level_bits = 0;
  unsigned response_user_port_bits = 0; // BUSER and RUSER inputs; none at zero
  // Weft exclusive fields (message.hpp contract point 11). Without exclusive
  // support AxLOCK stays 0 and exclusive_okay is never set. exclusive_target:
  // - network (one burst in flight, a read-write target): the outlet's
  //   monitor (exclusive_monitor.hpp) judges every exclusive access. An
  //   exclusive read goes out as a normal read and answers exclusive_okay on
  //   each beat without error; an exclusive write without a matching
  //   reservation goes out with zero WDATA and WSTRB, so it changes nothing,
  //   and answers result 0 without exclusive_okay (AXI OKAY) whatever its B.
  // Target: a read/write target. AxLOCK carries lock. Exclusive IDs identify
  // the initiator and AxID where the port allows it. On a shared ID a write
  // whose read was displaced completes locally with OKAY. An
  //   EXOKAY to a lock burst answers result 0 with exclusive_okay, an OKAY
  //   result 0 without it; EXOKAY to a normal burst stays a target error.
  bool exclusive = false;
  ExclusiveTarget exclusive_target{};
  ExclusiveIdPlan exclusive_ids{};
  // Target AxID and AxLEN port widths (absent: internal). AxLEN is truncated or zero-extended; the
  // ID port takes the target ID of that width.
  std::optional<unsigned> port_id_bits = std::nullopt, axi_len_bits = std::nullopt;
  // With a pool, port_id_bits is the full key width and pooled_id_bits is the physical port width.
  unsigned pooled_id_bits = 0;
  // A target merge (axi4_upsize.hpp) takes the R beats: without interleave each waits in one entry,
  // registered as in the two-entry stage, and RREADY is that entry's room: empty, or leaving to the
  // merge in this cycle (the merge takes a word while its word register is empty; a beat it passes
  // through unchanged leaves with the network's ready). With interleave the
  // stage keeps its main entry until the merge takes the word's last source beat, and the read's
  // pool uses the merger's last network beat (read_tail) for normal completion. Unless merged, the
  // request transport offers one packet at a time (the network's steer by direction), so write and
  // read heads never arrive together; merged, a read head enters only while a write head word
  // waiting here leaves an entry. A request word offered stays offered with its payload until taken
  // (the network's arbiters hold an offered head), since with several bursts its AW may enter
  // before the word leaves.
  bool merged = false;
  // Separate read and write paths (neither merged nor admitted): each face has its own transport,
  // so a write head and a read head may be offered together, and a read head while a write packet
  // is still collecting beats. With one shared entry left, the directions take it by turns: the
  // read after a write head took one, the write after a read did (a read first after reset).
  bool separate = false;
  // Merged with one burst and nothing stored between the merge and the outlet: the request faces
  // are steered from one transport, so a read and a write head are never offered together, and
  // pool.read_ok reads the pool alone.
  bool one_head = false;
  // Heads are admitted ahead of the outlet (a forward stage after admission sits before it, the
  // target's dispatch pipe): the pool counts the hint inputs write_admit and read_admit (a head
  // entering that stage) and the outlet takes heads without checking the pool; pool.write_ok and
  // pool.read_ok tell the stage whether a head may enter.
  bool admitted = false;
  // With an external response merger, write_picked and read_picked indicate the
  // response it offers. The outlet uses these hints to apply backpressure.
  bool merger_hints = false;
  // Select the joined read response path. Each target R beat selects by RID.
  // Shared paths arbitrate B and R at packet or response segment boundaries. Separate
  // paths have independent storage and ready signals. See docs/read-responses.md.
  bool interleave = false;
  // With interleave: the target words a read keeps together, a power of two. Above one a counter
  // runs over the words entering the response stage from each packet's first: a word inside such a
  // block leaves without waiting for the next, and a segment ends only at a block's last word (or a
  // pause after it). The target must alternate IDs only there.
  unsigned interleave_beats = 1;
  // Hold each read through its final beat on a shared path. Each beat still selects by RID.
  // A read that needs no width merging can bypass an empty row-table response buffer.
  bool response_direct = false;
  // The address bits of the widest response word a run gathers to (message.hpp point 18): the
  // outlet marks where a run ends; zero without runs.
  unsigned response_run_bits = 0;
  // AMBA 3 AXI ports (IHI0022B): AWLOCK and ARLOCK are two bits (0b01 exclusive, never locked) and
  // W carries WID, the AWID of the beat's burst; with several bursts in flight each W entry beat
  // keeps its own WID.
  bool axi3 = false;
  // Target flows, 1..32: above one the flow of the mapping holding a burst's start
  // (AddressMapping::flow) occupies the lowest bit_width(flows - 1) bits of its port AxID.
  // The key (id_key) or the folded sequence occupies the remaining bits. A B or R names its burst's
  // flow.
  unsigned flows = 1;
  // WRAP read alignment (with start_address, neither merged nor admitted) applies to a multi-word
  // WRAP with an unaligned start and packet SIZE == log2(data_bits / 8). Upstream packing sets
  // this shape (Axi4PacketWindow::align_wrap). The read goes out at its start word. Its first beat
  // answers the lanes from the start address up and holds the lanes below. Those lanes answer
  // after the target's last beat as the packet's last word, RREADY low
  // meanwhile. Each read descriptor owns its saved word until its final response is accepted.
  // Different target IDs can retain saved words concurrently.
  bool align_wrap = false;
  // Width of the internal Weft response result field (message.hpp point 8): 2 or 3.
  unsigned result_bits = 2;
  // Width of the external AXI BRESP and RRESP ports (IHI 0022 Issue L Tables A3.27 and A3.30).
  unsigned bresp_bits = 2;
  unsigned rresp_bits = 2;
  bool extended_read_ok = false;
  // Weft memory tagging fields (message.hpp point 21) and the port's MTE_Support level.
  bool memory_tags = false;
  bool tag_match = false;
  Axi5Tagging mte = Axi5Tagging::None;
  // Combine Completion and Match for a tagged write. A persistent CMO can also require
  // Completion and Persist on its B response (see docs/ace5-lite-opcodes.md).
  bool two_part_b = false;
  // Atomic transaction request fields (message.hpp point 22) and target atomic execution mode.
  bool atomic = false;
  unsigned pair_tag_bits = 0;
  AtomicAccess atomic_target = AtomicAccess::None;
  std::vector<mapping_decode::StripeMemberMapping> stripes{};
};
// AXI ID width at the target port: port_id_bits, else id_bits plus the source
// index bits when more than one burst is in flight, plus the flow bits.
unsigned axi4_outlet_id_bits(const Axi4OutletProfile &profile);
unsigned axi4_target_id_slots(unsigned width, unsigned capacity);
unsigned axi4_target_id_payload_bits(unsigned width, unsigned capacity, unsigned key_bits);
Result<NodeHardware> lower_axi4_target_id_pool(const NodeHardware &outlet,
                                               const Axi4OutletProfile &p);
// Payload bits of the (write, read) engines of an outlet.
std::pair<unsigned, unsigned> axi4_outlet_outstanding_bits(const Axi4OutletProfile &profile);

Result<NodeHardware> lower_axi4_outlet(const Axi4OutletProfile &profile);

} // namespace nocloom::detail
