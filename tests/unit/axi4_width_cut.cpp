#include "core/atomic.hpp"
#include "core/axi4_packetizer.hpp"
#include "core/axi4_upsize.hpp"
#include "core/axi4_width_clamp.hpp"
#include "core/ir_cone.hpp"
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace nocloom::detail;
namespace {
Axi4WidthCutProfile narrow_cut(unsigned id = 4, unsigned address = 32, unsigned source = 0,
                               unsigned data = 128) {
  Axi4WidthCutProfile p;
  p.name = "unit";
  p.id_bits = id;
  p.address_bits = address;
  p.source_bits = source;
  p.data_bits = data;
  p.down_bits = 32;
  p.fixed_width = 2;
  return p;
}
} // namespace

TEST_CASE("Fixed-width burst cutting has bounded geometry and deterministic structure",
          "[axi4-width-cut]") {
  for (unsigned data : {64U, 128U, 256U, 512U, 1024U})
    for (unsigned address : {32U, 40U})
      for (unsigned id : {0U, 8U})
        for (unsigned source : {0U, 7U}) {
          const auto p = narrow_cut(id, address, source, data);
          auto h = lower_axi4_width_cut(p);
          REQUIRE(h);
          REQUIRE(verify(h.value().ir));
          CHECK(emit_verilog(h.value().ir) == emit_verilog(lower_axi4_width_cut(p).value().ir));
          for (const auto &port : h.value().ir.ports) {
            if (port.signal == "data")
              CHECK(port.width == (port.endpoint.starts_with("up_") ? data : 32));
            if (port.signal == "address" || port.signal == "start_address")
              CHECK(port.width == address);
          }
        }
  REQUIRE_FALSE(lower_axi4_width_cut(narrow_cut(4, 32, 0, 2048)));
  auto bad = narrow_cut();
  bad.name = "bad/name";
  REQUIRE_FALSE(lower_axi4_width_cut(bad));
  REQUIRE(lower_axi4_width_cut(narrow_cut(16)));
  REQUIRE_FALSE(lower_axi4_width_cut(narrow_cut(17)));
  REQUIRE_FALSE(lower_axi4_width_cut(narrow_cut(4, 31)));
  REQUIRE(lower_axi4_width_cut(narrow_cut(4, 48)));
  REQUIRE_FALSE(lower_axi4_width_cut(narrow_cut(4, 49)));
  REQUIRE(lower_axi4_width_cut(narrow_cut(4, 32, 9)));
  REQUIRE_FALSE(lower_axi4_width_cut(narrow_cut(4, 32, 10)));
}

TEST_CASE("Width clamp cutter has bounded geometry and deterministic structure",
          "[axi4-width-cut]") {
  for (unsigned data : {64U, 128U, 256U, 512U, 1024U})
    for (unsigned len : {4U, 8U})
      for (bool exclusive : {false, true}) {
        Axi4WidthClampProfile p{"unit", 3, len, 32, 2, data};
        p.windows = {{{0x1000, 0x1000}, 2}, {{0x10000, 0x10000}, 3}};
        p.fixed_reject = {{0x1000, 0x1000}};
        p.exclusive = exclusive;
        auto h = lower_axi4_width_clamp(p);
        REQUIRE(h);
        REQUIRE(verify(h.value().ir));
        CHECK(emit_verilog(h.value().ir) == emit_verilog(lower_axi4_width_clamp(p).value().ir));
        // Both faces keep the source layout.
        for (const auto &port : h.value().ir.ports)
          if (port.signal == "data")
            CHECK(port.width == data);
        const auto bits = axi4_width_clamp_state_bits(p);
        CHECK(bits.first > 0);
        CHECK(bits.second > 0);
      }
  // The FIXED refusals add no state.
  Axi4WidthClampProfile p{"unit", 3, 8, 32, 0, 256};
  p.windows = {{{0x1000, 0x1000}, 2}};
  const auto plain = axi4_width_clamp_state_bits(p);
  p.fixed_reject = {{0x1000, 0x1000}};
  CHECK(axi4_width_clamp_state_bits(p) == plain);
  auto cut = narrow_cut(4, 32, 0, 128);
  const auto cut_plain = direction_state_bits(lower_axi4_width_cut(cut));
  cut.fixed_reject = {{0x1000, 0x1000}};
  CHECK(direction_state_bits(lower_axi4_width_cut(cut)) == cut_plain);
  auto bad = p;
  bad.windows = {{{0x1000, 0x1000}, 1}};
  REQUIRE_FALSE(lower_axi4_width_clamp(bad));
  bad = p;
  bad.fixed_reject = {{0, 0}};
  REQUIRE_FALSE(lower_axi4_width_clamp(bad));
  bad = p;
  bad.packet_len_bits = 11;
  REQUIRE_FALSE(lower_axi4_width_clamp(bad));
  cut = narrow_cut();
  cut.fixed_width.reset();
  REQUIRE_FALSE(lower_axi4_width_cut(cut));
  cut.fixed_width = 2;
  REQUIRE(lower_axi4_width_cut(cut));
}

TEST_CASE("Width clamp passes the request scheduling level to every piece", "[axi4-width-cut]") {
  // The inputs that reach an output port, through registers.
  const auto reaching = [](const HardwareIR &ir, const std::string &output) {
    std::set<std::string> inputs;
    std::set<std::size_t> seen;
    std::vector<ValueId> todo;
    for (const auto &driver : ir.drivers)
      if (ir.ports.at(driver.port.index).name == output)
        todo.push_back(driver.value);
    REQUIRE(todo.size() == 1);
    while (!todo.empty()) {
      const auto id = todo.back();
      todo.pop_back();
      if (!seen.insert(id.index).second)
        continue;
      const auto &v = ir.values.at(id.index);
      if (v.op == Op::State)
        todo.push_back(ir.states.at(v.state.index).next);
      else if (v.op == Op::Input)
        inputs.insert(ir.ports.at(v.input_port.index).name);
      else
        for (unsigned i = 0; i < operand_count(v.op); ++i)
          todo.push_back(v.operands[i]);
    }
    return inputs;
  };
  for (unsigned outstanding : {1U, 4U})
    for (unsigned level : {0U, 3U}) {
      Axi4WidthClampProfile p{"unit", 3, 8, 32, 2, 64};
      p.windows = {{{0x0, 0x10000}, 2}};
      p.max_outstanding = outstanding;
      p.tag_bits = outstanding > 1 ? 2 : 0;
      p.level_bits = level;
      const auto h = lower_axi4_width_clamp(p);
      REQUIRE(h);
      const auto &ir = h.value().ir;
      std::map<std::string, unsigned> levels;
      for (const auto &port : ir.ports)
        if (port.signal == "level")
          levels[port.endpoint] = port.width;
      if (!level) {
        CHECK(levels.empty());
        continue;
      }
      // Requests carry it on both faces, responses not at all.
      CHECK(levels == std::map<std::string, unsigned>{
                          {"up_wreq", 3}, {"up_rreq", 3}, {"down_wreq", 3}, {"down_rreq", 3}});
      // A write word takes the level of its source beat. A read piece takes its burst's, which
      // the clamp holds while it sends the pieces.
      CHECK(reaching(ir, "nl_down_wreq_level") == std::set<std::string>{"nl_up_wreq_level"});
      const auto read = reaching(ir, "nl_down_rreq_level");
      CHECK(read.contains("nl_up_rreq_level"));
      CHECK_FALSE(read.contains("nl_up_wreq_level"));
    }
}

namespace {

struct AdapterIrSim {
  const HardwareIR &ir;
  std::map<std::string, std::size_t> in_index;
  std::map<std::string, std::size_t> out_value;
  std::map<std::size_t, std::uint64_t> states;
  std::map<std::size_t, std::uint64_t> inputs;

  explicit AdapterIrSim(const HardwareIR &hardware) : ir(hardware) {
    for (std::size_t i = 0; i < ir.ports.size(); ++i)
      if (ir.ports[i].input) {
        in_index[ir.ports[i].name] = i;
        inputs[i] = 0;
      }
    for (const auto &d : ir.drivers)
      out_value[ir.ports.at(d.port.index).name] = d.value.index;
    for (std::size_t i = 0; i < ir.states.size(); ++i)
      states[i] = ir.states[i].reset ? ir.states[i].reset->value : 0;
    set("nl_reset_n", 1);
  }
  bool has_in(const std::string &port) const { return in_index.contains(port); }
  bool has_out(const std::string &port) const { return out_value.contains(port); }
  void set(const std::string &port, std::uint64_t value) { inputs[in_index.at(port)] = value; }
  std::uint64_t get(const std::string &port) const {
    return evaluate_cone(ir, out_value.at(port), states, inputs).value();
  }
  void tick() {
    std::map<std::size_t, std::uint64_t> next;
    for (std::size_t i = 0; i < ir.states.size(); ++i)
      next[i] = evaluate_cone(ir, ir.states[i].next.index, states, inputs).value();
    states = std::move(next);
  }
};

struct DownWBeat {
  std::uint64_t address, start_address, length, size, burst, atomic, pair_tag, data, be, first,
      last;
};

struct UpRBeat {
  std::uint64_t address, data, count, id, tag, first, last, result;
};

struct AdapterHarness {
  AdapterIrSim sim;
  bool has_pair_tag;
  bool has_tag;
  std::vector<DownWBeat> down_w;
  std::vector<UpRBeat> up_r;

  explicit AdapterHarness(const HardwareIR &ir)
      : sim(ir), has_pair_tag(sim.has_out("nl_down_wreq_pair_tag")),
        has_tag(sim.has_out("nl_up_rrsp_tag")) {
    sim.set("nl_down_wreq_ready", 1);
    sim.set("nl_down_rreq_ready", 1);
    sim.set("nl_up_wrsp_ready", 1);
    sim.set("nl_up_rrsp_ready", 1);
  }

  void clear() {
    down_w.clear();
    up_r.clear();
  }

  void step() {
    if (sim.get("nl_down_wreq_valid") && sim.inputs.at(sim.in_index.at("nl_down_wreq_ready"))) {
      down_w.push_back({sim.get("nl_down_wreq_address"), sim.get("nl_down_wreq_start_address"),
                        sim.get("nl_down_wreq_length"), sim.get("nl_down_wreq_size"),
                        sim.get("nl_down_wreq_burst"), sim.get("nl_down_wreq_atomic"),
                        has_pair_tag ? sim.get("nl_down_wreq_pair_tag") : 0,
                        sim.get("nl_down_wreq_data"), sim.get("nl_down_wreq_be"),
                        sim.get("nl_down_wreq_first"), sim.get("nl_down_wreq_last")});
    }
    if (sim.get("nl_up_rrsp_valid") && sim.inputs.at(sim.in_index.at("nl_up_rrsp_ready"))) {
      up_r.push_back({sim.get("nl_up_rrsp_address"), sim.get("nl_up_rrsp_data"),
                      sim.get("nl_up_rrsp_count"), sim.get("nl_up_rrsp_id"),
                      has_tag ? sim.get("nl_up_rrsp_tag") : 0, sim.get("nl_up_rrsp_first"),
                      sim.get("nl_up_rrsp_last"), sim.get("nl_up_rrsp_result")});
    }
    sim.tick();
  }

  void send_wreq(std::uint64_t start_addr, std::uint64_t len, std::uint64_t size,
                 std::uint64_t atomic, std::uint64_t id, std::uint64_t tag, std::uint64_t pair_tag,
                 const std::vector<std::uint64_t> &datas, const std::vector<std::uint64_t> &bes,
                 unsigned word_bytes) {
    const std::uint64_t stride = std::uint64_t{1} << size;
    for (std::size_t k = 0; k < datas.size(); ++k) {
      const std::uint64_t addr = start_addr + k * stride;
      sim.set("nl_up_wreq_valid", 1);
      sim.set("nl_up_wreq_write", 1);
      sim.set("nl_up_wreq_address", addr);
      sim.set("nl_up_wreq_start_address", start_addr);
      sim.set("nl_up_wreq_length", len);
      sim.set("nl_up_wreq_size", size);
      sim.set("nl_up_wreq_burst", 1);
      sim.set("nl_up_wreq_cache", 0);
      sim.set("nl_up_wreq_protection", 0);
      sim.set("nl_up_wreq_atomic", atomic);
      sim.set("nl_up_wreq_id", id);
      if (sim.has_in("nl_up_wreq_tag"))
        sim.set("nl_up_wreq_tag", tag);
      if (sim.has_in("nl_up_wreq_pair_tag"))
        sim.set("nl_up_wreq_pair_tag", pair_tag);
      sim.set("nl_up_wreq_count", stride);
      sim.set("nl_up_wreq_ends", ((addr | (stride - 1)) & (word_bytes - 1)) == word_bytes - 1);
      sim.set("nl_up_wreq_wrap_end", 0);
      sim.set("nl_up_wreq_error", 0);
      sim.set("nl_up_wreq_data", datas[k]);
      sim.set("nl_up_wreq_be", bes[k]);
      sim.set("nl_up_wreq_first", k == 0 ? 1 : 0);
      sim.set("nl_up_wreq_last", k + 1 == datas.size() ? 1 : 0);
      bool accepted = false;
      for (int cyc = 0; cyc < 20; ++cyc) {
        const bool ready = sim.get("nl_up_wreq_ready") != 0;
        step();
        if (ready) {
          accepted = true;
          break;
        }
      }
      REQUIRE(accepted);
    }
    sim.set("nl_up_wreq_valid", 0);
  }

  void send_rrsp(std::uint64_t addr, std::uint64_t data, std::uint64_t count, std::uint64_t id,
                 std::uint64_t tag, std::uint64_t first, std::uint64_t last,
                 std::uint64_t source = 0) {
    sim.set("nl_down_rrsp_valid", 1);
    sim.set("nl_down_rrsp_address", addr);
    sim.set("nl_down_rrsp_result", 0);
    sim.set("nl_down_rrsp_id", id);
    if (sim.has_in("nl_down_rrsp_tag"))
      sim.set("nl_down_rrsp_tag", tag);
    if (sim.has_in("nl_down_rrsp_source"))
      sim.set("nl_down_rrsp_source", source);
    sim.set("nl_down_rrsp_count", count);
    sim.set("nl_down_rrsp_error", 0);
    sim.set("nl_down_rrsp_data", data);
    sim.set("nl_down_rrsp_first", first);
    sim.set("nl_down_rrsp_last", last);
    bool accepted = false;
    for (int cyc = 0; cyc < 20; ++cyc) {
      const bool ready = sim.get("nl_down_rrsp_ready") != 0;
      step();
      if (ready) {
        accepted = true;
        break;
      }
    }
    sim.set("nl_down_rrsp_valid", 0);
    REQUIRE(accepted);
  }

  void send_wrsp(std::uint64_t addr, std::uint64_t id, std::uint64_t tag,
                 std::uint64_t source = 0) {
    sim.set("nl_down_wrsp_valid", 1);
    sim.set("nl_down_wrsp_address", addr);
    sim.set("nl_down_wrsp_result", 0);
    sim.set("nl_down_wrsp_id", id);
    if (sim.has_in("nl_down_wrsp_tag"))
      sim.set("nl_down_wrsp_tag", tag);
    if (sim.has_in("nl_down_wrsp_source"))
      sim.set("nl_down_wrsp_source", source);
    sim.set("nl_down_wrsp_count", 4);
    sim.set("nl_down_wrsp_error", 0);
    sim.set("nl_down_wrsp_first", 1);
    sim.set("nl_down_wrsp_last", 1);
    bool accepted = false;
    for (int cyc = 0; cyc < 20; ++cyc) {
      const bool ready = sim.get("nl_down_wrsp_ready") != 0;
      step();
      if (ready) {
        accepted = true;
        break;
      }
    }
    sim.set("nl_down_wrsp_valid", 0);
    REQUIRE(accepted);
  }
};

} // namespace

TEST_CASE("AXI4 packetizer keeps atomic packets whole and passes atomic R responses",
          "[axi4-packetizer][axi5][atomic]") {
  // Reject invalid pair_tag_bits combinations.
  Axi4PacketizerProfile bad;
  bad.name = "bad";
  bad.pair_tag_bits = 2;
  CHECK_FALSE(lower_axi4_packetizer(bad));
  bad.atomic = true;
  bad.pair_tag_bits = 7;
  CHECK_FALSE(lower_axi4_packetizer(bad));

  const auto cmp_hi = awatop_to_code(0x31, true).value();
  for (unsigned outstanding : {1U, 4U}) {
    Axi4PacketizerProfile p;
    p.name = "atomic_pkt";
    p.data_bits = 64;
    p.id_bits = 4;
    p.packet_len_bits = 8;
    p.max_outstanding = outstanding;
    p.tag_bits = outstanding > 1 ? 2 : 0;
    p.atomic = true;
    p.pair_tag_bits = p.tag_bits;
    p.split_narrow = true;
    p.decompose_wrap_bursts = true;
    Axi4PacketWindow w;
    w.window = {0x1000, 0x1000};
    w.align_bytes = 8;
    w.max_bytes = 8;
    w.boundary_bytes = 8;
    w.pack_bytes = 8;
    w.exact = true;
    p.windows = {w};
    const auto lowered = lower_axi4_packetizer(p);
    REQUIRE(lowered);
    REQUIRE(verify(lowered.value().ir));
    AdapterHarness h(lowered.value().ir);
    // 16B multi-beat narrow atomic (4 beats of 4B, cache=0 non-modifiable):
    // must NOT split at max_bytes=8, must NOT narrow-split, must NOT exact-split, must NOT pack.
    h.send_wreq(0x1000, 3, 2, cmp_hi, 5, 0, outstanding > 1 ? 3 : 0,
                {0x0000000011111111ULL, 0x2222222200000000ULL, 0x0000000033333333ULL,
                 0x4444444400000000ULL},
                {0x0F, 0xF0, 0x0F, 0xF0}, 8);
    REQUIRE(h.down_w.size() == 4);
    for (std::size_t k = 0; k < 4; ++k) {
      CHECK(h.down_w[k].address == 0x1000 + 4 * k);
      CHECK(h.down_w[k].start_address == 0x1000);
      CHECK(h.down_w[k].length == 3);
      CHECK(h.down_w[k].size == 2);
      CHECK(h.down_w[k].burst == 1);
      CHECK(h.down_w[k].atomic == cmp_hi);
      CHECK(h.down_w[k].pair_tag == (outstanding > 1 ? 3U : 0U));
      CHECK(h.down_w[k].first == (k == 0 ? 1U : 0U));
      CHECK(h.down_w[k].last == (k == 3 ? 1U : 0U));
    }
    // Return 2 atomic R beats (no read request was sent on up_rreq) and check passthrough.
    h.send_rrsp(0x1008, 0x00000000AABBCCDDULL, 4, 5, outstanding > 1 ? 3 : 0, 1, 0);
    h.send_rrsp(0x100C, 0x5566778800000000ULL, 4, 5, outstanding > 1 ? 3 : 0, 0, 1);
    REQUIRE(h.up_r.size() == 2);
    CHECK(h.up_r[0].data == 0x00000000AABBCCDDULL);
    CHECK(h.up_r[0].id == 5);
    CHECK(h.up_r[0].first == 1);
    CHECK(h.up_r[0].last == 0);
    CHECK(h.up_r[1].data == 0x5566778800000000ULL);
    CHECK(h.up_r[1].first == 0);
    CHECK(h.up_r[1].last == 1);
    h.send_wrsp(0x1000, 5, 0);
  }
}

TEST_CASE("AXI4 width cut handles wide-to-narrow atomics and inbound R gathering",
          "[axi4-width-cut][axi5][atomic]") {
  Axi4WidthCutProfile bad = narrow_cut(4, 32, 0, 64);
  bad.pair_tag_bits = 2;
  CHECK_FALSE(lower_axi4_width_cut(bad));
  bad.atomic = true;
  bad.max_outstanding = 4;
  bad.tag_bits = 2;
  bad.pair_tag_bits = 1;
  CHECK_FALSE(lower_axi4_width_cut(bad));

  const auto load_add = awatop_to_code(0x20, false).value();
  const auto cmp_hi = awatop_to_code(0x31, true).value();
  const auto store_add = awatop_to_code(0x10, false).value();
  for (bool narrow_face : {true, false}) {
    for (unsigned mode_idx = 0; mode_idx < 3; ++mode_idx) {
      const unsigned outstanding = mode_idx == 0 ? 1U : 4U;
      const bool reassembly = mode_idx == 2;
      Axi4WidthCutProfile p;
      p.name = "atomic_cut";
      p.id_bits = 4;
      p.address_bits = 32;
      p.packet_len_bits = 8;
      p.data_bits = 64;
      p.down_bits = narrow_face ? 32 : 64;
      if (narrow_face)
        p.fixed_width = 2;
      else
        p.windows = {{{0x1000, 0x1000}, 2}};
      p.max_outstanding = outstanding;
      p.tag_bits = outstanding > 1 ? 2 : 0;
      p.reassembly = reassembly;
      p.atomic = true;
      p.pair_tag_bits = p.tag_bits;
      const auto lowered = lower_axi4_width_cut(p);
      REQUIRE(lowered);
      REQUIRE(verify(lowered.value().ir));
      AdapterHarness h(lowered.value().ir);
      const std::uint64_t ptag = outstanding > 1 ? 3 : 0;

      // 1. 8B AtomicLoad (64b -> 32b): write cuts to 32b, R gathers 2x32b -> 1x64b.
      h.clear();
      h.send_wreq(0x1000, 0, 3, load_add, 4, 0, ptag, {0x2222222211111111ULL}, {0xFF}, 8);
      if (narrow_face) {
        REQUIRE(h.down_w.size() == 2);
        CHECK(h.down_w[0].address == 0x1000);
        CHECK(h.down_w[0].data == 0x11111111ULL);
        CHECK(h.down_w[0].be == 0xF);
        CHECK(h.down_w[0].size == 2);
        CHECK(h.down_w[0].length == 1);
        CHECK(h.down_w[0].atomic == load_add);
        CHECK(h.down_w[0].pair_tag == ptag);
        CHECK(h.down_w[0].first == 1);
        CHECK(h.down_w[0].last == 0);
        CHECK(h.down_w[1].address == 0x1004);
        CHECK(h.down_w[1].data == 0x22222222ULL);
        CHECK(h.down_w[1].first == 0);
        CHECK(h.down_w[1].last == 1);
      } else {
        REQUIRE(h.down_w.size() == 1);
        CHECK(h.down_w[0].address == 0x1000);
        CHECK(h.down_w[0].size == 2);
        CHECK(h.down_w[0].length == 1);
        CHECK(h.down_w[0].atomic == load_add);
        CHECK(h.down_w[0].pair_tag == ptag);
        CHECK(h.down_w[0].first == 1);
        CHECK(h.down_w[0].last == 1);
      }
      h.send_rrsp(0x1000, 0x11223344ULL, 4, 4, ptag, 1, 0);
      h.send_rrsp(0x1004, narrow_face ? 0xAABBCCDDULL : 0xAABBCCDD00000000ULL, 4, 4, ptag, 0, 1);
      REQUIRE(h.up_r.size() == 1);
      CHECK(h.up_r[0].address == 0x1000);
      CHECK(h.up_r[0].data == 0xAABBCCDD11223344ULL);
      CHECK(h.up_r[0].count == 8);
      CHECK(h.up_r[0].id == 4);
      CHECK(h.up_r[0].tag == ptag);
      CHECK(h.up_r[0].first == 1);
      CHECK(h.up_r[0].last == 1);
      CHECK(h.up_r[0].result == 0);
      h.send_wrsp(0x1000, 4, 0);

      // 2. 8B upper-half AtomicCompare (64b -> 32b): write cuts, R is 4B -> PASS mode!
      h.clear();
      const std::uint64_t ptag2 = outstanding > 1 ? 2 : 0;
      h.send_wreq(0x1000, 0, 3, cmp_hi, 5, 1 % outstanding, ptag2, {0xBBBBBBBBAAAAAAAAULL}, {0xFF},
                  8);
      h.send_rrsp(0x1004, narrow_face ? 0xDEADBEEFULL : 0xDEADBEEF00000000ULL, 4, 5, ptag2, 1, 1);
      REQUIRE(h.up_r.size() == 1);
      CHECK(h.up_r[0].address == 0x1004);
      CHECK(h.up_r[0].data == 0xDEADBEEF00000000ULL);
      CHECK(h.up_r[0].count == 4);
      CHECK(h.up_r[0].id == 5);
      CHECK(h.up_r[0].tag == ptag2);
      CHECK(h.up_r[0].first == 1);
      CHECK(h.up_r[0].last == 1);
      h.send_wrsp(0x1000, 5, 1 % outstanding);

      // 3. 16B upper-half AtomicCompare (2x64b -> 4x32b): R gathers 2x32b at 0x1008/0x100C ->
      // 1x64b!
      h.clear();
      const std::uint64_t ptag3 = outstanding > 1 ? 1 : 0;
      h.send_wreq(0x1000, 1, 3, cmp_hi, 6, 0, ptag3, {0x1111111100000000ULL, 0x3333333322222222ULL},
                  {0xFF, 0xFF}, 8);
      h.send_rrsp(0x1008, 0xCAFE0001ULL, 4, 6, ptag3, 1, 0);
      h.send_rrsp(0x100C, narrow_face ? 0xCAFE0002ULL : 0xCAFE000200000000ULL, 4, 6, ptag3, 0, 1);
      REQUIRE(h.up_r.size() == 1);
      CHECK(h.up_r[0].address == 0x1008);
      CHECK(h.up_r[0].data == 0xCAFE0002CAFE0001ULL);
      CHECK(h.up_r[0].count == 8);
      CHECK(h.up_r[0].id == 6);
      CHECK(h.up_r[0].tag == ptag3);
      CHECK(h.up_r[0].first == 1);
      CHECK(h.up_r[0].last == 1);
      h.send_wrsp(0x1000, 6, 0);

      // 4. AtomicStore (no R context) followed by ordinary 64b read (verifies rcount/context
      // clean).
      h.clear();
      h.send_wreq(0x1000, 0, 3, store_add, 7, 0, 0, {0x0102030405060708ULL}, {0xFF}, 8);
      h.send_wrsp(0x1000, 7, 0);
      h.sim.set("nl_up_rreq_valid", 1);
      h.sim.set("nl_up_rreq_write", 0);
      h.sim.set("nl_up_rreq_address", 0x1020);
      h.sim.set("nl_up_rreq_start_address", 0x1020);
      h.sim.set("nl_up_rreq_length", 0);
      h.sim.set("nl_up_rreq_size", 3);
      h.sim.set("nl_up_rreq_burst", 1);
      h.sim.set("nl_up_rreq_id", 2);
      if (h.sim.has_in("nl_up_rreq_tag"))
        h.sim.set("nl_up_rreq_tag", 0);
      h.sim.set("nl_up_rreq_count", 8);
      h.sim.set("nl_up_rreq_first", 1);
      h.sim.set("nl_up_rreq_last", 1);
      REQUIRE(h.sim.get("nl_up_rreq_ready") == 1);
      h.step();
      h.sim.set("nl_up_rreq_valid", 0);
      h.send_rrsp(0x1020, 0x00001111ULL, 4, 2, 0, 1, 0);
      h.send_rrsp(0x1024, narrow_face ? 0x00002222ULL : 0x0000222200000000ULL, 4, 2, 0, 0, 1);
      REQUIRE(h.up_r.size() == 1);
      CHECK(h.up_r[0].data == 0x0000222200001111ULL);
      CHECK(h.up_r[0].id == 2);
      CHECK(h.up_r[0].first == 1);
      CHECK(h.up_r[0].last == 1);
    }
  }
}

TEST_CASE("AXI4 upsize merges narrow atomic writes and passes unmatched atomic R beats",
          "[axi4-upsize][axi5][atomic]") {
  Axi4UpsizeProfile bad;
  bad.name = "bad";
  bad.pair_tag_bits = 2;
  CHECK_FALSE(lower_axi4_upsize(bad));

  const auto load_add = awatop_to_code(0x20, false).value();
  const auto cmp_hi = awatop_to_code(0x31, true).value();
  for (unsigned mode_idx = 0; mode_idx < 3; ++mode_idx) {
    Axi4UpsizeProfile p;
    p.name = "atomic_up";
    p.data_bits = 64;
    p.id_bits = 4;
    p.source_bits = 2;
    p.packet_len_bits = 8;
    p.max_outstanding = mode_idx == 0 ? 1U : 4U;
    p.joined = mode_idx == 2;
    p.tag_bits = p.max_outstanding > 1 ? 2 : 0;
    p.atomic = true;
    p.pair_tag_bits = p.tag_bits;
    const auto lowered = lower_axi4_upsize(p);
    REQUIRE(lowered);
    REQUIRE(verify(lowered.value().ir));
    AdapterHarness h(lowered.value().ir);
    const std::uint64_t ptag = p.max_outstanding > 1 ? 3 : 0;

    // 1. 8B AtomicLoad from 32b source -> merges 2x32b beats into 1x64b word!
    h.clear();
    h.send_wreq(0x1000, 1, 2, load_add, 5, 0, ptag, {0x0000000011111111ULL, 0x2222222200000000ULL},
                {0x0F, 0xF0}, 8);
    REQUIRE(h.down_w.size() == 1);
    CHECK(h.down_w[0].address == 0x1000);
    CHECK(h.down_w[0].start_address == 0x1000);
    CHECK(h.down_w[0].size == 3);
    CHECK(h.down_w[0].length == 0);
    CHECK(h.down_w[0].data == 0x2222222211111111ULL);
    CHECK(h.down_w[0].be == 0xFF);
    CHECK(h.down_w[0].atomic == load_add);
    CHECK(h.down_w[0].pair_tag == ptag);
    CHECK(h.down_w[0].first == 1);
    CHECK(h.down_w[0].last == 1);

    // 2. 16B upper-half AtomicCompare (4x32b -> 2x64b).
    h.clear();
    h.send_wreq(0x1000, 3, 2, cmp_hi, 6, 1 % p.max_outstanding, ptag,
                {0x0000000011111111ULL, 0x2222222200000000ULL, 0x0000000033333333ULL,
                 0x4444444400000000ULL},
                {0x0F, 0xF0, 0x0F, 0xF0}, 8);
    REQUIRE(h.down_w.size() == 2);
    CHECK(h.down_w[0].address == 0x1000);
    CHECK(h.down_w[0].size == 3);
    CHECK(h.down_w[0].length == 1);
    CHECK(h.down_w[0].data == 0x2222222211111111ULL);
    CHECK(h.down_w[0].atomic == cmp_hi);
    CHECK(h.down_w[0].first == 1);
    CHECK(h.down_w[0].last == 0);
    CHECK(h.down_w[1].address == 0x1008);
    CHECK(h.down_w[1].data == 0x4444444433333333ULL);
    CHECK(h.down_w[1].first == 0);
    CHECK(h.down_w[1].last == 1);

    // 3. Issue an ordinary 32b 2-beat read (ID 1, source 1, tag 0), then return an unmatched
    //    atomic R beat (ID 5, source 1, tag ptag) while the ordinary read is still open!
    h.clear();
    h.sim.set("nl_up_rreq_valid", 1);
    h.sim.set("nl_up_rreq_write", 0);
    h.sim.set("nl_up_rreq_address", 0x1040);
    h.sim.set("nl_up_rreq_start_address", 0x1040);
    h.sim.set("nl_up_rreq_length", 1);
    h.sim.set("nl_up_rreq_size", 2);
    h.sim.set("nl_up_rreq_burst", 1);
    h.sim.set("nl_up_rreq_id", 1);
    h.sim.set("nl_up_rreq_source", 1);
    if (h.sim.has_in("nl_up_rreq_tag"))
      h.sim.set("nl_up_rreq_tag", 0);
    h.sim.set("nl_up_rreq_count", 4);
    h.sim.set("nl_up_rreq_first", 1);
    h.sim.set("nl_up_rreq_last", 1);
    REQUIRE(h.sim.get("nl_up_rreq_ready") == 1);
    h.step();
    h.sim.set("nl_up_rreq_valid", 0);
    // In non-joined multi mode, let the gather load slot 0 before responses arrive.
    h.step();

    // Unmatched atomic R beat (ID 5, source 1, tag ptag) passes straight through untouched!
    h.send_rrsp(0x1000, 0xAABBCCDD11223344ULL, 8, 5, ptag, 1, 1, 1);
    REQUIRE(h.up_r.size() == 1);
    CHECK(h.up_r[0].address == 0x1000);
    CHECK(h.up_r[0].data == 0xAABBCCDD11223344ULL);
    CHECK(h.up_r[0].count == 8);
    CHECK(h.up_r[0].id == 5);
    CHECK(h.up_r[0].tag == ptag);
    CHECK(h.up_r[0].first == 1);
    CHECK(h.up_r[0].last == 1);

    // Now deliver the ordinary read's 64b word (ID 1, source 1, tag 0): must fan out to 2x32b!
    h.up_r.clear();
    h.sim.set("nl_down_rrsp_valid", 1);
    h.sim.set("nl_down_rrsp_address", 0x1040);
    h.sim.set("nl_down_rrsp_result", 0);
    h.sim.set("nl_down_rrsp_id", 1);
    h.sim.set("nl_down_rrsp_source", 1);
    if (h.sim.has_in("nl_down_rrsp_tag"))
      h.sim.set("nl_down_rrsp_tag", 0);
    h.sim.set("nl_down_rrsp_count", 8);
    h.sim.set("nl_down_rrsp_error", 0);
    h.sim.set("nl_down_rrsp_data", 0x5566778800112233ULL);
    h.sim.set("nl_down_rrsp_first", 1);
    h.sim.set("nl_down_rrsp_last", 1);
    bool r_taken = false;
    for (int cyc = 0; cyc < 10; ++cyc) {
      const bool ready = h.sim.get("nl_down_rrsp_ready") != 0;
      h.step();
      if (ready) {
        r_taken = true;
        h.sim.set("nl_down_rrsp_valid", 0);
      }
      if (h.up_r.size() == 2)
        break;
    }
    h.sim.set("nl_down_rrsp_valid", 0);
    REQUIRE(r_taken);
    REQUIRE(h.up_r.size() == 2);
    CHECK(h.up_r[0].address == 0x1040);
    CHECK((h.up_r[0].data & 0xFFFFFFFFULL) == 0x00112233ULL);
    CHECK(h.up_r[0].id == 1);
    CHECK(h.up_r[0].first == 1);
    CHECK(h.up_r[0].last == 0);
    CHECK(h.up_r[1].address == 0x1044);
    CHECK((h.up_r[1].data >> 32) == 0x55667788ULL);
    CHECK(h.up_r[1].id == 1);
    CHECK(h.up_r[1].first == 0);
    CHECK(h.up_r[1].last == 1);
  }
}
