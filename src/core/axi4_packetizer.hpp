#pragma once
#include "component.hpp"
#include "id_class.hpp"
#include <algorithm>
#include <cstdint>
#include <nocloom/definition.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace nocloom::detail {
// Source-side packet splitter of every AXI4 source; both faces keep the source layout and carry the
// burst's start address. Per window (the first one holding a packet's start), an INCR packet ends
// at floor(start, align) + max_bytes or the next boundary_bytes boundary. FIXED, exclusive (lock)
// and unsplit WRAP bursts, and starts outside every window, stay one packet. A narrow WRAP whose
// container fits one source word folds into one INCR beat of the container's size at its base.
// decompose_wrap_bursts: another WRAP runs as INCR when it starts at its container base, or as two
// INCR runs (start to top, base to start) when its container exceeds the window's
// wrap_container_limit. split_narrow: a mapped narrow INCR with AxCACHE[1] and AxLOCK clear goes
// one packet per beat. When such a burst starts at an unmapped address or sub-page hole, it
// stays one unsplit burst in the source pool and is not packed: each unmapped run stays a miss
// packet and each beat in a mapped tail leaves as a single packet at the source AxSIZE.
// AxLOCK comes on the "hint" face from the initiator descriptor, since the Weft
// lock field is clear at targets without exclusive support. Every packet of an INCR (or split WRAP
// run) narrower than the window's packing word, or of one beat of it, goes out in packing words:
// AxADDR kept, AxLEN the words covered, AxSIZE the packing word for several words or the smallest
// size covering the bytes of one; write beats merge into a word by strobe, and each returned word
// answers every source beat it holds. Up to piece_count::kInFlight packets per direction follow
// each other without waiting for responses (a narrow-split burst's pieces are exempt: the shared
// pool counts each of them); they reach one target in order, intermediate B responses merge
// (network miss first) and the source sees one B and one R stream. Above capacity one, a single
// plain packet passes with its own tag; a burst needing cutting, splitting, folding or packing of
// several beats waits only for a vacant reassembly context (a write: and packet room), bursts and
// their responses interleave, and a register replays a read word answering several beats.
// w/r.burst_final_packet mark a valid down beat or request of the burst's last packet. A W beat (or
// the word it completes) leaves in the cycle it is offered and is taken only then, so the up face's
// W ready follows the down face's; a beat that only adds to an open word is taken at once. A read
// burst's first packet leaves in its own cycle (never after a ready); one not taken stays. Exact
// packets: from the burst start, each packet is the largest naturally aligned power-of-two block of
// the remaining bytes (at most the window's packet limit and boundary). A block smaller than the
// beat (only inside an unaligned first beat) is one beat of the block's size at its own address: a
// write sends the first beat once per block with the block's strobes, a read gathers the blocks'
// responses into one source beat, with zero data when a block failed. A returned packed word
// answers only the beats of its block.
struct Axi4PacketWindow {
  AddressWindow window;             // the target's own window (sub-page sizes kept)
  std::uint64_t max_bytes = 0;      // packet length limit, a power of two
  std::uint64_t boundary_bytes = 0; // packet boundary, a power of two dividing base and size
  std::uint64_t align_bytes = 0;    // max(source bytes, target bytes)
  // Largest WRAP container kept whole under decompose_wrap_bursts, a power of two; 1 cuts every
  // unaligned WRAP.
  std::uint64_t wrap_container_limit = 1;
  // Packing word: min(source bytes, target bytes), 4 at least.
  std::uint64_t pack_bytes = 4;
  // The target the window routes to.
  unsigned group = 0;
  // A decode miss (listed after the windows it holds): its packet carries the error flag with its
  // address moved into this window (keeping the page offset in a window of whole pages); each
  // write beat leaves at once as one four-byte fragment, the first one the packet's head.
  std::optional<AddressWindow> miss;
  // The target has read side effects: an INCR with AxCACHE[1] and AxLOCK clear whose start this
  // window holds goes out as naturally aligned power-of-two blocks (exact packets).
  // Ordered WRAP runs use the same exact-block rule.
  bool exact = false;
  // Only some route classes of the source reach the window (connectivity by flow pair): a request
  // the source moved (error flag set) whose own address it holds is a decode miss as beyond every
  // window.
  bool partial = false;
  // Route classes reaching a window in a shared 4 KiB page; zero admits every route class.
  std::uint64_t flows = 0;
  // The target refuses writes (a read-only target): a write packet starting here goes out as its
  // first beat alone with AxLEN 0, the beats after it dropped like a decode miss's (miss_drop).
  bool refused = false;
  // The target aligns WRAP reads (an AXI4 target as wide as the source and the packing word,
  // Axi4OutletProfile::align_wrap): a read WRAP narrower than the packing word over more than one
  // word, neither folded, cut nor exclusive, goes out in packing words as a WRAP over its
  // container, AxLEN the container's words less one, AxADDR its start word and the start address
  // the source AxADDR; each returned word answers the source beats it holds, a start word answered
  // twice when the burst wraps back into it.
  bool align_wrap = false;
  // Merge multi-word narrow WRAP writes into target-word WRAP (shifting an unaligned start word
  // to the final beat), matching target-side upsize merge when a same-width target skips upsize.
  bool align_wrap_write = false;
  // The target's multi-word read interleave granule in bytes, a power of two (else zero): a read
  // starting inside such a block ends its packet at the block's top, and a WRAP read over more than
  // a block starting inside one is cut.
  std::uint64_t read_granule = 0;
  // Physical read packing word, 1..pack_bytes. Zero uses pack_bytes.
  std::uint64_t read_pack_bytes = 0;
  // Pack ordinary reads only from an aligned word, avoiding a split physical suffix.
  bool read_pack_aligned = false;
  // Maximum physical replay items, zero means no additional bound.
  unsigned physical_words = 0;
  // Preserve WRAP byte order by sending its tail and head as separate runs.
  bool ordered_wrap = false;
  // Return the start word's low lanes from its source context after the final target word.
  bool replay_wrap_at_source = false;
  // Striped region member group decode: log2(stripe_bytes) and per-member flow groups (2..256,
  // power of two); empty for ordinary windows.
  unsigned stripe_bits = 0;
  std::vector<unsigned> stripe_groups{};
  // Page offsets where a routed miss must give way to a reachable mapping.
  std::vector<unsigned> miss_stops{};
};
// The packet tail rule of a window, one rule for the packetizer and the link load report. An INCR
// packet that starts at page offset `o` ends at the packet limit from its aligned start or at the
// packet boundary, whichever comes first, and at the page top (4096) when a limit reaches past it.
// A read that starts inside a read granule block also ends at the block top. `A` gives the
// arithmetic of the offsets: Value, top() (the page top), num, both (and), either (or), plus, inc,
// lesser, is_zero and pick.
template <class A>
typename A::Value packet_end_from(A &a, typename A::Value o, std::uint64_t unit,
                                  std::uint64_t bytes) {
  if (unit >= 4096 || bytes >= 4096)
    return a.top();
  return a.plus(a.both(o, a.num(8191 & ~(unit - 1))), a.num(bytes));
}
template <class A>
typename A::Value window_packet_end(A &a, const Axi4PacketWindow &w, typename A::Value o) {
  auto end = a.lesser(packet_end_from(a, o, w.align_bytes, w.max_bytes),
                      packet_end_from(a, o, w.boundary_bytes, w.boundary_bytes));
  for (const auto stop : w.miss_stops) {
    const auto edge = a.num(stop);
    end = a.lesser(end, a.pick(a.below(o, edge), edge, a.top()));
  }
  return end;
}
template <class A>
typename A::Value read_block_end(A &a, const Axi4PacketWindow &w, typename A::Value o) {
  if (!w.read_granule)
    return a.top();
  const auto mask = a.num(w.read_granule - 1);
  return a.pick(a.is_zero(a.both(o, mask)), a.top(), a.inc(a.either(o, mask)));
}
struct Axi4PacketizerProfile : ComponentProfileBase {
  unsigned data_bits = 32; // source width: 32..1024
  bool write = true;       // false: a read-only source, without the write faces
  bool split_narrow = false;
  bool decompose_wrap_bursts = false;
  bool account_bytes = false; // retain the source burst's charge through packing
  std::vector<Axi4PacketWindow> windows;
  std::vector<IdClassInterval> flows{};
  // Packets of one burst may reach different targets (windows of different groups): a packet
  // whose group differs from the previous packet's waits until every earlier packet of its
  // burst is answered, so responses keep packet order; other bursts in flight do not hold it.
  bool serialize = false;
  // In place of serialize when a packets pipe follows the splitter: the splitter sends such a
  // packet on at once and the source's request merger, behind that pipe, holds it instead.
  bool merger_holds = false;
  // Weft exclusive fields (message.hpp contract point 11).
  bool exclusive = false;
  // Whether an exclusive request can reach a window whose limits cut its legal shape.
  bool exclusive_can_cut = true;
  unsigned tag_bits = 0;
  unsigned user_bits = 0; // network user flags (message.hpp point 13)
  unsigned data_user_bits_per_byte = 0;
  // Move each byte group of the data_user field (message.hpp point 20) with its data byte through
  // packing, gathering and replay; otherwise a converted beat carries zero groups.
  bool carry_groups = false;
  // With carry_groups, the trace bit of a group: the B of a burst's last packet leaves with the
  // trace bits of every packet's B (OR).
  std::optional<unsigned> group_trace_bit;
  unsigned response_user_bits = 0;
  unsigned level_bits = 0; // request scheduling level (message.hpp point 15)
  // Above one, single-packet bursts pass independently; splitting, folding or
  // packing takes a reassembly context of its own until done.
  unsigned max_outstanding = 1;
  // With split_narrow: the packets that can leave the splitter before they take a unit of the
  // source's shared pool (the slots of a packets pipe). Zero with a width clamp behind, which
  // holds each burst to its own few packets.
  unsigned unpooled_packets = 0;
  // The source's admission miss window (Axi4InitiatorProfile::miss_window). With it the splitter
  // takes the source's own addresses and write AxLEN from the hint face (write_start,
  // write_address, write_length, read_start) in place of the moved ones and the source sends
  // every beat of a missed write burst.
  std::optional<AddressWindow> source_miss;
  // Address bits a moved request keeps for an error logger, in place of its page offset.
  std::optional<std::uint64_t> miss_kept_bits;
  unsigned record_bits = 0; // BurstProfile::record_bits
  unsigned audit_bits = 0;  // BurstProfile::audit_bits
  // With source_miss: the decode miss of every address no window holds (its window field unused),
  // a miss window with its own limits. A request the source moved (error flag set) plans its
  // packets from the source's own addresses through it, each packet a miss as above.
  std::optional<Axi4PacketWindow> fallback;
  // Hand each down packet's plan fields to the width cut behind on the hint face
  // (Axi4WidthCutProfile::write_hints, read_hints).
  bool packet_hints = false;
  // A source with decode misses or refused writes: its network entry passes a write miss (or
  // refused) packet's head as the whole packet and drops the fragments after it, as the default
  // target would take the head before the beats (without it the splitter drops them itself:
  // behind a width conversion when a target refuses writes); while they are dropped (the hint
  // face's write_dropping, or w.swallow), w.miss_hold asks the source to hold a B of a context
  // with one packet in flight (several bursts: every B) ahead of any width conversion, so the
  // burst's B never comes before its beats have left.
  bool miss_drop = false;
  // With miss_drop: request stages lie between the splitter and the network entry, so a miss head
  // reaches the entry later; at capacity one its packet counts as the hint face's
  // write_miss_entered marks it passing there.
  bool miss_lag = false;
  // Width of the internal Weft response result field (message.hpp point 8): 2 or 3.
  unsigned result_bits = 2;
  bool extended_read_ok = false;
  // Weft memory tagging fields (message.hpp point 21).
  bool memory_tags = false;
  bool tag_match = false;
  // Optional window policy for untranslated requests routed to a translation target (overrides
  // physical window decode). translation_valid_bit names the mmu_valid bit in `user` for v3/v4;
  // absent applies translation_window to every request (v1/v2).
  std::optional<Axi4PacketWindow> translation_window;
  std::optional<unsigned> translation_valid_bit;
  // Atomic transaction request fields (message.hpp point 22).
  bool atomic = false;
  unsigned pair_tag_bits = 0;
  // Reuse the initiator's registered RDATA and R response metadata (hint r_*_fb) for narrow-read
  // replay instead of latching duplicate r.word.* registers inside the splitter.
  bool reuse_r_data = false;
  // Reuse the source's backward W port pipe data/strb registers (hint w_data_fb, w_be_fb) as the
  // narrow write-packing accumulator instead of duplicating w.word_data and w.word_be.
  bool reuse_w_pipe = false;
};

// Whether every legal AXI burst admitted to this splitter fits in one packet (no boundary, length,
// alignment, WRAP, or miss splitting), so split bookkeeping and multi-packet reassembly state can
// be omitted. Any boundary below the 4 KiB AXI page limit can be crossed by a legal burst starting
// near that boundary and must keep the split path.
inline bool packetizer_no_split(const Axi4PacketizerProfile &p) {
  if (p.split_narrow || p.decompose_wrap_bursts || p.serialize || p.merger_holds ||
      p.packet_hints || p.miss_lag || p.windows.empty() || p.translation_window || p.memory_tags ||
      (p.atomic && p.max_outstanding == 1))
    return false;
  const std::uint64_t bytes = p.data_bits / 8;
  const std::uint64_t max_burst = std::min<std::uint64_t>(bytes << p.packet_len_bits, 4096);
  const auto ok_window = [&](const Axi4PacketWindow &w, bool allow_miss, bool allow_align) {
    if ((!allow_miss && w.miss) || w.exact || w.partial || w.flows || w.refused ||
        (!allow_align && w.align_wrap) || w.read_granule || w.read_pack_aligned ||
        w.physical_words || w.ordered_wrap)
      return false;
    if (w.boundary_bytes < 4096)
      return false;
    const std::uint64_t align_slack = w.align_bytes > bytes ? w.align_bytes - bytes : 0;
    const std::uint64_t need_max = std::min<std::uint64_t>(4096, max_burst + align_slack);
    if (w.max_bytes < need_max)
      return false;
    if (w.pack_bytes != bytes || (w.read_pack_bytes && w.read_pack_bytes != bytes))
      return false;
    return true;
  };
  if (p.source_miss || p.fallback || p.miss_drop) {
    if (p.max_outstanding < 2 || !p.source_miss || !p.fallback || (p.write && !p.miss_drop) ||
        !ok_window(*p.fallback, true, false))
      return false;
  }
  return std::ranges::all_of(p.windows,
                             [&](const Axi4PacketWindow &w) { return ok_window(w, false, true); });
}

Result<NodeHardware> lower_axi4_packetizer(const Axi4PacketizerProfile &profile);
// Write ("w.") and read ("r.") state bits of the lowered splitter, for budgets.
std::pair<unsigned, unsigned> axi4_packetizer_state_bits(const Axi4PacketizerProfile &profile);
} // namespace nocloom::detail
