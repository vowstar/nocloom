#pragma once
#include "axi5_ports.hpp"
#include "component.hpp"
#include "exclusive.hpp"
#include "id_class.hpp"
#include "message.hpp"
#include "nocloom/definition.hpp"
#include <numeric>
#include <utility>

namespace nocloom::detail {
// Full AXI4 initiator (ingress) endpoint: accepts AXI4 bursts on an AW/W/B/AR/R initiator port and
// packetizes them into Weft burst packets per the contract in message.hpp. The backend
// composes this internal endpoint with packet routes and AXI4 target outlets.
//
// Internal slots are per direction. The composition shares source capacity across reads and writes.
// With max_outstanding N > 1 (full AXI4 only) each direction keeps:
// - a slot table of N bursts accepted at the AXI face and not yet answered
//   (AWREADY/ARREADY low while it is full); the slot number is the Weft tag
//   of the burst's request, and every response returns it, so a response
//   finds its burst (ID, length, WLAST poison) whatever its arrival order;
// - a binding table {AXI ID, destination, count} with an entry for every ID
//   the face can have in flight (bound_ids): every burst of one ID in flight
//   goes to one destination, the target whose routing window holds its start
//   address or the local completion of an admission failure. A burst whose
//   ID is bound to another destination waits after its address handshake
//   until the last response of that ID has entered the engine (a network
//   response packet loaded, or a local completion taking the face); while it
//   waits it shows on the hint face (write_waiting, read_waiting), so the
//   request merger can hold the other direction behind it. The bursts of one
//   ID then travel one route and their responses arrive in issue order (AXI
//   A5.3, A6); different IDs may answer in any order. With crossing the
//   entry follows the destination of the last beat of its newest burst. The
//   source's ID table proper, {direction, ID} keys shared by both
//   directions, lives at the request merger (Initiator::id_table_entries).
// - one B register: a response packet or a local completion enters it while
//   it is empty, and BREADY empties it.
// R beats pass in arrival order, so bursts of different IDs may interleave beat by beat; a local
// completion takes the face when no network response waits. W beats follow their AW without
// interleaving: a W beat waits for its AW, so an initiator leading with W sees backpressure
// (legal).
//
// Admission checks run when the descriptor is captured; a violating burst completes locally with
// SLVERR and never emits a request fragment (an AXI4-Lite ingress instead clears its address low
// bits first):
// - an exclusive burst (AxLOCK) whose start address lies in an exclusive
//   window and that breaks the exclusive envelope there: a power-of-two beat
//   count whose total bytes stay within the window's byte limit (128, or 16
//   target words at an AHB target, never cut across its packet limit), the
//   address aligned to its total bytes, not FIXED, and beats of at least the
//   window's minimum size (4 bytes for a target without write strobes),
// - AxSIZE above the bus width, AxBURST == 3 (reserved),
// - INCR span crossing a 4 KiB boundary,
// - WRAP with length not in {2, 4, 8, 16} or a start address not aligned to
//   the beat size,
// - FIXED with length above 16 beats (only expressible with axi_len_bits > 4;
//   AXI4 extends the burst length beyond 16 for INCR only).
// WLAST must mark exactly beat N-1; a mismatch still emits a contract-exact packet (boundaries are
// descriptor-driven) and completes B with SLVERR.
//
// Exclusive access: AxLOCK outside every exclusive window is ignored and the burst is a normal
// access, answered OKAY at best (AXI A7.2.3, A7.2.5). An admitted exclusive burst inside an
// exclusive window carries lock = 1, and a response with exclusive_okay answers EXOKAY.
struct ExclusiveWindow {
  AddressWindow window;     // the target's routing window
  unsigned max_bytes = 128; // largest exclusive access in bytes (power of two)
  unsigned min_size = 0;    // smallest AxSIZE of an exclusive beat
  // One beat only: an AHB5 target with its own monitor sees each exclusive access as one transfer.
  bool single_beat = false;
};
// A window of the source's packet splitter (axi4_packetizer.hpp), listed in its decode order. A
// locked INCR (AxLOCK set; a locked WRAP is sent as INCR) that the splitter would cut fails whole
// with SLVERR and reaches no target: the first window holding its start decides, as at the
// splitter, and one not checked (a decode miss, or a target that checks exclusive access itself)
// never fails it.
struct LockWindow {
  AddressWindow window;
  std::uint64_t max_bytes = 0, boundary_bytes = 0, align_bytes = 0;
  bool checked = true;
};
// A mode window of the source decode: a global window of a conditional mapping, the flags its
// condition reads (care) with their values, and its plane of the transport address space.
struct ModeWindow {
  AddressWindow window;
  std::uint32_t care = 0, value = 0;
  unsigned plane = 0;
  bool operator==(const ModeWindow &) const = default;
};
struct CmoWindow {
  AddressWindow window;
  std::uint64_t flows = 0; // Zero admits every route class.
  bool shareable = false;
  bool persist = false;
  bool cmo = true;
  bool shareable_cache = false;
};
// Per-window target support flags for ACE5-Lite write opcodes.
enum WriteOpCaps : unsigned {
  write_cap_cmo = 1U << 0,
  write_cap_plus_cmo = 1U << 1,
  write_cap_persist = 1U << 2,
  write_cap_stash_basic = 1U << 3,
  write_cap_stash_full = 1U << 4,
  write_cap_prefetch = 1U << 5,
  write_cap_write_zero = 1U << 6,
  write_cap_invalidate_hint = 1U << 7,
  write_cap_deferrable = 1U << 8,
  write_cap_shareable = 1U << 9,
  write_cap_shareable_cache = 1U << 10,
  write_cap_line_ok = 1U << 11,
  write_cap_stash_trans = 1U << 12,
  write_cap_unstash_trans = 1U << 13,
  write_cap_no_snoop_full = 1U << 14,
};
struct WriteOpWindow {
  AddressWindow window;
  std::uint64_t flows = 0; // Zero admits every route class.
  unsigned caps = 0;
  bool operator==(const WriteOpWindow &) const = default;
};
// A routing window of a target with atomic support reached by this initiator. An atomic whose
// container exceeds max_bytes or boundary_bytes, or starts outside these windows, completes
// locally with SLVERR (or DECERR on a decode miss) without target access.
struct AtomicWindow {
  AddressWindow window;
  std::uint64_t max_bytes = 32;
  std::uint64_t boundary_bytes = 4096;
  std::uint64_t flows = 0; // Zero admits every route class.
  // A TL-UH target: it takes only the operations that TileLink has. An AtomicCompare or a
  // big-endian arithmetic operation completes locally with SLVERR.
  bool tilelink_operations = false;
  bool operator==(const AtomicWindow &) const = default;
};
// One striped region's destination mapping in the initiator tracker: member h takes destination
// index base_dest + h.
struct StripeDestination {
  AddressWindow window;
  unsigned stripe_bits = 0;
  unsigned members = 0;
  unsigned base_dest = 0;
  bool hidden = false;
  std::uint64_t flows = 0; // Zero admits every route class.
  bool operator==(const StripeDestination &) const = default;
};
struct Axi4InitiatorProfile {
  std::string name;
  unsigned data_bits = 32;             // 32, 64, 128, 256, 512 or 1024 (Lite: 32 or 64)
  unsigned address_bits = 32;          // APB 1..32, Lite 2..48; full AXI explicit transport 12..48
  unsigned id_bits = 0;                // 0..16; zero omits the ID ports and the id field
  unsigned axi_len_bits = 8;           // 4..8 (AxLEN field width)
  bool read = true;                    // AR/R face and read packetization
  bool write = true;                   // AW/W/B face and write packetization
  unsigned source_bits = 0;            // 0 standalone; >0 reserves a source field
  bool start_address = false;          // emit the original AxADDR alongside aligned occupancy
  unsigned transport_address_bits = 0; // zero derives max(32, address_bits)
  // Single-beat AXI4-Lite ports with independently held AW/W. AxADDR is cleared to the bus width
  // before every check; WSTRB passes as given.
  bool lite = false;
  // Load the staged R data whenever the staging has room, apart from the network's valid.
  bool early_r_data = false;
  bool tilelink = false, tilelink_uh = false;
  unsigned tl_source_bits = 0, tl_size_bits = 2, tl_sink_bits = 0;
  unsigned tl_max_transfer_bytes = 4, tl_message_slots = 1;
  // Apb5, Apb4 or Apb3: an APB completer face replaces the Lite ports of a 32-bit Lite engine (lite
  // set, at most 32 address bits). PSEL offers AW and W, or AR, which the idle engine takes in
  // SETUP; BREADY and RREADY are PSEL & PENABLE, so PREADY is the registered B or R valid and the
  // engine is idle again when the transfer completes. PSLVERR tells whether the last response was
  // other than OKAY, and PRDATA is zero unless the last is a read OKAY. APB3 has no PSTRB or PPROT:
  // every write strobes all bytes and the protection is unprivileged, Non-secure, data (PPROT 2).
  std::optional<Protocol> apb = std::nullopt;
  unsigned apb_data_bits = 32; // Physical APB face: 8, 16 or 32; engine stays 32.
  // An AHB-Lite subordinate face (IHI0033A) replaces the ports of a full AXI4 engine of the same
  // width with one burst per direction. Each AHB burst becomes AXI4 bursts: SINGLE one beat of
  // its HSIZE, INCR4/8/16 and WRAP4/8/16 one burst of their beats, and an undefined-length INCR
  // one single-beat burst for each transfer that has reached its data phase, so no beat is read
  // ahead of the manager. A fixed-length burst the manager ends early is padded with unstrobed
  // W beats or its spare R beats are dropped.
  // Bufferable writes (HPROT[2]) complete on W acceptance and ignore their B; any other write
  // ends with its burst's B. A failed beat answers the two-cycle ERROR. HMASTLOCK, a beat
  // wider than the bus and a narrow beat outside SINGLE answer ERROR without access. Requests
  // issue only after every earlier write response, so transfers keep program order.
  bool ahb = false;
  bool ahb5 = false, ahb5_pair = false;
  unsigned hmaster_bits = 0, ahb5_metadata_bits = 0, hprot_bits = 4;
  unsigned ahb5_user_bits() const {
    return ahb5_metadata_bits + (ahb5_pair ? AhbExclusivePair::control_bits : 0);
  }
  // hexcl: HEXCL and HEXOKAY (IHI0033C 10.3). A NONSEQ with HEXCL is an exclusive single beat
  // (AxLOCK); one of another HBURST than SINGLE or INCR, or a SEQ with HEXCL, answers ERROR
  // without access. An exclusive write is never posted. HEXOKAY rises with HREADYOUT on an
  // EXOKAY completion, never with HRESP.
  bool hnonsec = false, hexcl = false;
  // AMBA 3 AXI ports (IHI0022B) on a full AXI4 engine: AWLOCK and ARLOCK are two bits, and W
  // carries WID. AxLOCK 0b01 is exclusive. Locked (0b10) and reserved (0b11) requests
  // complete locally. Only an otherwise legal locked request can report a decode miss.
  // W beats follow their AW in order
  // (no write interleaving): a beat whose WID differs from its burst's AWID poisons the burst like
  // a WLAST mismatch, so B answers SLVERR.
  bool axi3 = false;
  // The AW and AR ports sit behind port pipes that take the source's handshakes (a composed
  // network's source). A full AXI4 or AXI3 engine then leaves AW and AR in the pipe until the
  // burst goes: AW with its last W beat, AR once the network takes its request (the hint input
  // read_taken: its final packet enters the source's request merger). One burst starts at a time
  // per direction (with several, while a slot is free); with one burst the next starts in the
  // cycle the previous burst's B or last R beat leaves.
  bool port_pipes = false;
  // The request merger names the waiting read that it holds its grant for (the hint input
  // read_chosen). Atomics with read data then leave the next free read slot to that read.
  bool read_choice = false;
  // Optional source admission windows. With local_decode_miss an address miss returns DECERR
  // (SLVERR with slverr_only). With miss_window it leaves as an error request at that window.
  // The address
  // moves into the window, a write sends one fragment after its last W beat, and the target
  // answers DECERR without access.
  std::optional<std::vector<AddressWindow>> admitted_windows = std::nullopt;
  std::optional<AddressWindow> miss_window = std::nullopt;
  bool local_decode_miss = false;
  // An error logger records a miss's address: it keeps these bits of its own, the rest of base.
  struct MissKept {
    std::uint64_t base = 0, bits = 0;
    bool operator==(const MissKept &) const = default;
  };
  std::optional<MissKept> miss_kept = std::nullopt;
  // Indices of routing windows the source cannot reach. Destination tracking excludes them,
  // including windows in an admitted sub-page's page.
  std::vector<unsigned> hidden_destinations = {};
  // The record field of its requests (BurstProfile::record_bits): a lock bit of a decode miss above
  // the burst's bytes less one, less the start's offset in its first beat.
  unsigned record_bits = 0;
  // BurstProfile::audit_bits, and the driver of every audit flag in name order: a constant,
  // an AxPROT flag or an AxUSER bit.
  unsigned audit_bits = 0;
  std::vector<AttributeBit> audit_flags{};
  // Total source ID partition and, parallel to admitted_windows, the route classes each admits
  // (bit k for route class k): a burst of another class misses there. Empty admits every route
  // class in every window.
  std::vector<std::uint64_t> admitted_flows = {};
  // Exact routing windows for AXI3 locked requests when ordinary admission rounds to pages.
  // A zero mask admits all route classes.
  std::vector<std::pair<AddressWindow, std::uint64_t>> axi3_decode_windows;
  std::vector<IdClassInterval> flows = {};
  // Report every failure as SLVERR: decode and admission misses and any DECERR returned through the
  // network.
  bool slverr_only = false;
  // Bursts per direction in flight, 1..64. Above one the profile must be full AXI4 and must give
  // the destination decode below.
  unsigned max_outstanding = 1;
  // With max_outstanding above one: the AXI IDs per direction the engine binds to destinations,
  // every one the face can have in flight (fewer when the face's own ID port is narrower than
  // id_bits); zero derives min(max_outstanding, 2^id_bits).
  unsigned bound_ids = 0;
  // Weft tag field width (message.hpp point 12); at least bit_width(max_outstanding - 1) above one,
  // where zero derives that width; with one burst per direction zero omits the field, and a nonzero
  // width sends zero and ignores returned tags.
  unsigned tag_bits = 0;
  unsigned user_bits = 0; // network user flags (message.hpp point 13)
  // The byte group width of the data_user field (message.hpp point 20) and its layout.
  unsigned data_user_bits_per_byte = 0;
  ByteGroups byte_groups{};
  // The AXI5 data side ports of an axi5 face, and whether the face moves byte groups: its W beats
  // carry them from its ports and its R beats return them.
  Axi5DataPorts data_ports{};
  bool carry_groups = false;
  // The response echoes of an axi5 face: each burst stores its AxIDUNQ and AxLOOP with its
  // descriptor (in its slot with several bursts) and returns them with each response.
  Axi5EchoPorts echo{};
  unsigned response_user_bits = 0;
  // Weft request level field width (message.hpp point 15), and the full AXI face's AxQOS map
  // (InitiatorQos::axqos_map): a nonempty map adds AWQOS and ARQOS ports of log2(size) bits and
  // drives the field with the entry of the burst's AxQOS; an empty one drives level zero.
  unsigned level_bits = 0;
  std::vector<unsigned> axqos_map{};
  // The AXI5 request ports of an axi5 face, and the AXI5 attributes of the request user field
  // (axi5_ports.hpp), the top axi5_attributes.bits() of user_bits. Every source drives them.
  Axi5RequestPorts axi5_ports{};
  Axi5Attributes axi5_attributes{};
  std::vector<CmoWindow> cmo_windows{};
  std::vector<WriteOpWindow> write_op_windows{};
  unsigned translation_write_caps = 0;
  bool needs_write_op_windows() const {
    return axi5_ports.has_write_op_windows() ||
           (mte == Axi5Tagging::Simplified && axi5_ports.write_no_snoop_full);
  }
  // AXI faces use AxUSER and APB5 uses PAUSER, with one driver per network flag.
  unsigned user_port_bits = 0, response_user_port_bits = 0;
  unsigned data_user_port_bits = 0;
  std::vector<AttributeBit> user_flags{};
  // The request routing windows in target order: the destination of an admitted burst is the target
  // whose window holds its start address.
  std::vector<AddressWindow> destinations{};
  // Parallel to destinations when non-empty: route-class mask of each window in a shared page
  // (zero admits every route class).
  std::vector<std::uint64_t> destination_flows{};
  // Striped regions decoded by address[stripe_bits + log2(members) - 1 : stripe_bits].
  std::vector<StripeDestination> stripe_destinations{};
  unsigned destination_count() const {
    return std::accumulate(
        stripe_destinations.begin(), stripe_destinations.end(),
        static_cast<unsigned>(destinations.size()),
        [](unsigned sum, const StripeDestination &s) { return sum + s.members; });
  }
  // Destination index of a network miss: the miss_window's target, or without admission windows
  // the target a miss reaches with its own address.
  std::optional<unsigned> miss_destination = std::nullopt;
  // AXI5 untranslated routing to a translation target: translation_always routes every request
  // (v1/v2); translation_by_valid routes requests with AxMMUVALID set (v3/v4). When set,
  // untranslated requests bypass physical admission windows and mode planes, use
  // translation_destination for ID tracking, and follow translation_exclusive /
  // translation_lock_window instead of physical windows.
  bool translation_always = false, translation_by_valid = false;
  std::optional<unsigned> translation_destination = std::nullopt;
  std::optional<ExclusiveWindow> translation_exclusive = std::nullopt;
  std::optional<LockWindow> translation_lock_window = std::nullopt;
  std::optional<bool> translation_cmo_shareable = std::nullopt;
  bool translation_cmo_persist = false;
  bool translation_shareable_cache = false;
  // A burst may cross destination windows (an admitted page shared by targets): an ID is bound to
  // the destination of its last burst's last beat, and a burst issues under it when it starts
  // there.
  bool crossing = false;
  // The source's request merger checks the ID binding of network bursts behind a pipe: the engine
  // keeps only the order between network bursts and local completions of one ID.
  bool late_id_binding = false;
  // Weft exclusive fields (message.hpp contract point 11) and the windows of the targets with
  // exclusive support this source reaches. Empty windows with exclusive set keep the fields with
  // lock always zero.
  bool exclusive = false;
  std::vector<ExclusiveWindow> exclusive_windows{};
  std::vector<LockWindow> lock_windows{};
  // Source AxLOCK beside the current request, before exclusive admission masks the Weft lock. Only
  // the neighbouring packet splitter consumes it.
  bool source_lock = false;
  // The burst's start, the write beat's address and AxLEN before a miss moves them, beside the
  // request (hint face: write_start, write_address, write_length, read_start) for the splitter,
  // which cuts a missed burst: a missed write then sends every beat.
  bool address_hints = false;
  // With conditional mappings, the address selectors arrive on the hint face (address_selectors,
  // address_selector_bits wide). The burst in service takes the plane of the first mode window
  // holding its start whose selectors match (zero outside them) as transport address bits
  // plane_shift and up; every window, admission and destination above is a transport window. The
  // plane follows the selectors until the network takes the burst's request (a write: its first
  // fragment, or its first beat taken locally); a write then holds it until it leaves.
  unsigned address_selector_bits = 0, plane_shift = 0, plane_bits = 0;
  std::vector<ModeWindow> mode_windows{};
  // Packet descriptors may be wider than the physical AxLEN field.
  std::optional<unsigned> packet_len_bits = std::nullopt;
  // Width of the internal Weft response result field (message.hpp point 8): 2 or 3.
  unsigned result_bits = 2;
  // Width of the external AXI BRESP and RRESP ports (IHI 0022 Issue L Tables A3.27 and A3.30):
  // 2 by default; 3 on B for untranslated v2+ or WriteDeferrable, 3 on R for untranslated v2+,
  // Prefetch or Shareable_Cache_Support.
  unsigned bresp_bits = 2;
  unsigned rresp_bits = 2;
  bool transfault = false;
  bool extended_read_ok = false;
  // Weft memory tagging fields (message.hpp point 21) and the port's MTE_Support level.
  bool memory_tags = false;
  bool tag_match = false;
  Axi5Tagging mte = Axi5Tagging::None;
  // Atomic transaction transport fields (message.hpp point 22) and windows of targets with atomic
  // support reached by this source.
  bool atomic = false;
  unsigned pair_tag_bits = 0;
  std::vector<AtomicWindow> atomic_windows{};
  unsigned packet_bits() const { return packet_len_bits.value_or(axi_len_bits); }
  bool operator==(const Axi4InitiatorProfile &) const = default;
};

// Lowers the endpoint. Out-of-domain parameters are diagnostics, never silently clamped. The
// write-only shape (read == false) is rejected: only read-write and read-only sockets are provided.
Result<NodeHardware> lower_axi4_initiator(const Axi4InitiatorProfile &profile);

} // namespace nocloom::detail
