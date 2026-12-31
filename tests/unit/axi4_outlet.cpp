#include "core/axi4_outlet.hpp"
#include "core/atomic.hpp"
#include "core/axi4_compact_outlet.hpp"
#include "core/axi4_width_plan.hpp"
#include "core/ir_cone.hpp"
#include "core/logic.hpp"
#include "core/message.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <map>
#include <set>
#include <vector>

using namespace nocloom::detail;
using nocloom::AddressWindow;
using nocloom::AtomicAccess;
using nocloom::ExclusiveAccess;

namespace {
// Input ports in the combinational cone of a value (the walk stops at
// states).
std::set<std::string> cone_inputs(const HardwareIR &ir, std::size_t root) {
  std::set<std::string> found;
  std::set<std::size_t> seen;
  std::function<void(std::size_t)> walk = [&](std::size_t index) {
    if (!seen.insert(index).second)
      return;
    const auto &v = ir.values.at(index);
    unsigned operands = 0;
    switch (v.op) {
    case Op::Input:
      found.insert(ir.ports.at(v.input_port.index).name);
      return;
    case Op::Constant:
    case Op::State:
      return;
    case Op::ZeroExtend:
    case Op::BitNot:
      operands = 1;
      break;
    case Op::Select:
      operands = 3;
      break;
    default:
      operands = 2;
    }
    for (unsigned k = 0; k < operands; ++k)
      walk(v.operands[k].index);
  };
  walk(root);
  return found;
}
bool network_face(const std::string &endpoint) {
  return endpoint == "wreq" || endpoint == "wrsp" || endpoint == "rreq" || endpoint == "rrsp";
}
} // namespace

TEST_CASE("Burst outlet stages keep the network and target faces apart", "[axi4-outlet]") {
  // One burst per direction (plain, windowed read-only and write-only, timed, network and
  // target exclusive) and several, at the narrowest and widest data.
  std::vector<Axi4OutletProfile> profiles;
  for (unsigned width : {32U, 1024U}) {
    Axi4OutletProfile base{
        "unit", width, 4, 8, 3, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
    profiles.push_back(base);
    auto timed = base;
    timed.timeout_cycles = 1024;
    profiles.push_back(timed);
    auto read_only = timed;
    read_only.read_only = true;
    profiles.push_back(read_only);
    auto write_only = timed;
    write_only.write_only = true;
    profiles.push_back(write_only);
    auto network = base;
    network.exclusive = true;
    network.exclusive_target = {ExclusiveAccess::Network, 4, 8};
    profiles.push_back(network);
    auto target = base;
    target.exclusive = true;
    target.exclusive_target = {ExclusiveAccess::Target, 0, 1};
    target.id_sources = {0, 2};
    profiles.push_back(target);
    auto multi = base;
    multi.max_outstanding = 4;
    multi.id_sources = {0, 1, 3};
    profiles.push_back(multi);
    auto multi_target = multi;
    multi_target.exclusive = true;
    multi_target.exclusive_target = {ExclusiveAccess::Target, 0, 1};
    profiles.push_back(multi_target);
  }
  for (const auto &p : profiles) {
    INFO("data " << p.data_bits << " outstanding " << p.max_outstanding << " timeout "
                 << p.timeout_cycles << " exclusive " << static_cast<int>(p.exclusive_target.mode));
    auto lowered = lower_axi4_outlet(p);
    REQUIRE(lowered);
    const auto &ir = lowered.value().ir;
    REQUIRE(verify(ir));
    std::map<std::string, std::string> face;
    for (const auto &port : ir.ports)
      face[port.name] = port.endpoint;
    unsigned checked = 0;
    for (const auto &driver : ir.drivers) {
      const auto &port = ir.ports.at(driver.port.index);
      const auto inputs = cone_inputs(ir, driver.value.index);
      INFO("output " << port.name);
      for (const auto &input : inputs) {
        INFO("input " << input);
        // Only WREADY reaches the network W ready in the same cycle (the W entry is one forward
        // slot), and with several bursts AWREADY and ARREADY reach the network write and read
        // ready (one AW and one AR stage); a write-only outlet's B reaches its
        // network response; no network port reaches a target output.
        const bool staged = p.max_outstanding > 1;
        const bool passes =
            (port.name == "nl_wreq_ready" && input == "nl_axi_wready") ||
            (staged && port.name == "nl_wreq_ready" && input == "nl_axi_awready") ||
            (staged && port.name == "nl_rreq_ready" && input == "nl_axi_arready") ||
            (p.write_only && port.endpoint == "wrsp" && input.starts_with("nl_axi_b"));
        if (network_face(port.endpoint) && !passes)
          CHECK(face.at(input) != "axi");
        if (port.endpoint == "axi")
          CHECK_FALSE(network_face(face.at(input)));
      }
      // RREADY is a register output; at capacity one the network read ready reads only the
      // offered write head (which takes the last free entry first), and the W ready WREADY
      // besides.
      if (port.name == "nl_axi_rready")
        CHECK(inputs == std::set<std::string>{"nl_reset_n"});
      if (p.max_outstanding == 1 && port.name == "nl_rreq_ready")
        CHECK(inputs == std::set<std::string>{"nl_reset_n", "nl_wreq_valid"});
      if (p.max_outstanding == 1 && port.name == "nl_wreq_ready")
        CHECK(inputs == std::set<std::string>{"nl_reset_n", "nl_axi_wready"});
      if (p.max_outstanding > 1 && (port.name == "nl_wreq_ready" || port.name == "nl_rreq_ready"))
        for (const auto &input : inputs)
          CHECK((input == "nl_reset_n" || input == "nl_axi_wready" || input == "nl_axi_awready" ||
                 input == "nl_axi_arready" || face.at(input) == port.endpoint ||
                 (port.name == "nl_rreq_ready" && input == "nl_wreq_valid")));
      ++checked;
    }
    CHECK(checked > 40);
  }
}

TEST_CASE("Burst outlets expose independent master channels", "[axi4-outlet]") {
  for (unsigned width : {32U, 64U})
    for (unsigned id : {0U, 8U})
      for (unsigned length : {4U, 8U}) {
        const Axi4OutletProfile p{"unit", width, id, length, 7};
        auto h = lower_axi4_outlet(p);
        REQUIRE(h);
        REQUIRE(verify(h.value().ir));
        REQUIRE(emit_verilog(h.value().ir) == emit_verilog(lower_axi4_outlet(p).value().ir));
        for (const auto &port : h.value().ir.ports) {
          REQUIRE(port.name.find("svc") == std::string::npos);
          if (port.name == "nl_axi_wdata") {
            REQUIRE_FALSE(port.input);
            REQUIRE(port.width == width);
          }
          if (port.name == "nl_axi_rdata")
            REQUIRE(port.input);
        }
        auto has = [&](const std::string &n) {
          return std::ranges::any_of(h.value().ir.ports,
                                     [&](const auto &p) { return p.name == n; });
        };
        REQUIRE(has("nl_axi_awid") == (id != 0));
        REQUIRE(has("nl_axi_rid") == (id != 0));
        for (const auto *n : {"nl_axi_awvalid", "nl_axi_wvalid", "nl_axi_bready", "nl_axi_arvalid",
                              "nl_axi_rready"})
          REQUIRE(has(n));
      }
}

TEST_CASE("Burst outlet rejects unsupported geometry", "[axi4-outlet]") {
  Axi4OutletProfile p{"unit"};
  for (unsigned bits : {16U, 96U, 2048U}) {
    p.data_bits = bits;
    REQUIRE_FALSE(lower_axi4_outlet(p));
  }
  // 128- to 1024-bit outlets carry 16- to 128-byte beats (AxSIZE 4 to 7).
  for (unsigned bits : {128U, 256U, 512U, 1024U}) {
    p.data_bits = bits;
    const auto wide = lower_axi4_outlet(p);
    REQUIRE(wide);
    const auto data = std::ranges::find(wide.value().ir.ports, "nl_axi_wdata", &Port::name);
    REQUIRE(data != wide.value().ir.ports.end());
    CHECK(data->width == bits);
  }
  p.data_bits = 32;
  p.id_bits = 17;
  REQUIRE_FALSE(lower_axi4_outlet(p));
  p.id_bits = 0;
  p.packet_len_bits = 3;
  REQUIRE_FALSE(lower_axi4_outlet(p));
  p.packet_len_bits = 8;
  p.source_bits = 9;
  REQUIRE(lower_axi4_outlet(p));
  p.source_bits = 10;
  REQUIRE_FALSE(lower_axi4_outlet(p));
  p.source_bits = 0;
  p.name = "bad/name";
  REQUIRE_FALSE(lower_axi4_outlet(p));
}

TEST_CASE("Burst outlet narrowing cannot truncate local offsets", "[axi4-outlet]") {
  Axi4OutletProfile p{"unit"};
  p.address_bits = 16;
  p.transport_address_bits = 40;
  REQUIRE_FALSE(lower_axi4_outlet(p));
  p.mappings = {{std::uint64_t{1} << 39, 65536}};
  REQUIRE(lower_axi4_outlet(p));
  p.mappings[0].size += 4096;
  REQUIRE_FALSE(lower_axi4_outlet(p));
  p.mappings[0].size = 65536;
  p.transport_address_bits = 31;
  REQUIRE_FALSE(lower_axi4_outlet(p));
  p.transport_address_bits = 48;
  REQUIRE(lower_axi4_outlet(p));
  p.transport_address_bits = 49;
  REQUIRE_FALSE(lower_axi4_outlet(p));
}

namespace {
struct OutletStepper {
  const HardwareIR &ir;
  std::map<std::size_t, std::uint64_t> state, in;
  explicit OutletStepper(const HardwareIR &h) : ir(h) {
    for (std::size_t s = 0; s < ir.states.size(); ++s)
      state[s] = ir.states[s].reset ? ir.states[s].reset->value : 0;
    for (std::size_t p = 0; p < ir.ports.size(); ++p)
      in[p] = 0;
    set("nl_reset_n", 1);
  }
  std::size_t index(const std::string &name) const {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    REQUIRE(it != ir.ports.end());
    return static_cast<std::size_t>(it - ir.ports.begin());
  }
  bool has(const std::string &name) const {
    return std::ranges::any_of(ir.ports, [&](const Port &p) { return p.name == name; });
  }
  void set(const std::string &name, std::uint64_t value) { in[index(name)] = value; }
  std::uint64_t out(const std::string &name) {
    const auto at = index(name);
    const auto d =
        std::ranges::find_if(ir.drivers, [&](const Driver &x) { return x.port.index == at; });
    REQUIRE(d != ir.drivers.end());
    const auto v = evaluate_cone(ir, d->value.index, state, in);
    REQUIRE(v);
    return *v;
  }
  void tick() {
    std::map<std::size_t, std::uint64_t> next;
    for (std::size_t s = 0; s < ir.states.size(); ++s) {
      const auto w = ir.values[ir.states[s].output.index].width;
      if (w > 64)
        continue;
      const auto v = evaluate_cone(ir, ir.states[s].next.index, state, in);
      REQUIRE(v);
      next[s] = w >= 64 ? *v : *v & ((std::uint64_t{1} << w) - 1);
    }
    state = std::move(next);
  }
};
bool is_outlet_control(const std::string &name) {
  static const std::set<std::string> exact{"w.busy",
                                           "w.full",
                                           "w.done",
                                           "w.aw_pending",
                                           "w.reject",
                                           "w.bad",
                                           "w.remaining",
                                           "w.response_full",
                                           "w.miss",
                                           "w.head_pending",
                                           "w.head_beat_in",
                                           "w.spare",
                                           "w.beat_last",
                                           "w.beat_drop",
                                           "w.spare_last",
                                           "w.spare_drop",
                                           "w.response_spare",
                                           "w.b_parked",
                                           "w.b_turn",
                                           "w.fixed_shown",
                                           "w.b_comp_excl",
                                           "pool.count",
                                           "pool.read_first",
                                           "pool.write_turn",
                                           "pool.read_release",
                                           "pool.write_release"};
  return exact.contains(name) || name.ends_with(".valid") || name.ends_with(".local") ||
         name.ends_with(".bad") || name.ends_with(".ahead") || name.ends_with(".lock") ||
         name.ends_with(".response_exclusive") || name.ends_with(".tag") ||
         name.ends_with(".exclusive_fail") || name.ends_with(".b_excl") ||
         name.ends_with(".b_ready") || name.ends_with(".expect_match") ||
         (name.find(".id_pool") != std::string::npos && !name.ends_with(".key")) ||
         name.ends_with(".id_return.full") || name.ends_with(".id_return.spare");
}
unsigned actual_write_payload_bits(const NodeHardware &hw) {
  unsigned bits = 0;
  for (const auto &[name, id] : hw.bindings) {
    if (!name.starts_with("w.") || is_outlet_control(name))
      continue;
    const auto &v = hw.ir.values.at(id.index);
    if (v.op == Op::State)
      bits += v.width;
  }
  return bits;
}
} // namespace

TEST_CASE("Two-part write responses merge in either order with exact storage accounting",
          "[axi4-outlet]") {
  SECTION("Storage accounting matches lowered write payload states across modes") {
    Axi4OutletProfile base{"t0", 64, 4, 8, 2, true};
    base.memory_tags = true;
    base.tag_match = true;
    base.two_part_b = true;
    base.id_sources = {0, 1};
    std::vector<Axi4OutletProfile> cases;
    cases.push_back(base);
    auto wo = base;
    wo.write_only = true;
    cases.push_back(wo);
    auto timed = base;
    timed.timeout_cycles = 16;
    timed.timeout_error_on_expiry = true;
    cases.push_back(timed);
    auto side = base;
    side.response_user_bits = 4;
    side.response_user_port_bits = 4;
    side.data_user_bits_per_byte = 1;
    side.byte_groups.trace = true;
    side.data_ports.trace = true;
    side.carry_groups = true;
    cases.push_back(side);
    auto multi = base;
    multi.max_outstanding = 4;
    cases.push_back(multi);
    auto multi_hints = multi;
    multi_hints.merger_hints = true;
    cases.push_back(multi_hints);
    auto multi_ilv = multi;
    multi_ilv.interleave = true;
    cases.push_back(multi_ilv);
    auto multi_ilv_sep = multi_ilv;
    multi_ilv_sep.separate = true;
    cases.push_back(multi_ilv_sep);
    auto multi_ilv_dir = multi_ilv;
    multi_ilv_dir.response_direct = true;
    cases.push_back(multi_ilv_dir);
    auto multi_side = multi_ilv;
    multi_side.response_user_bits = 4;
    multi_side.response_user_port_bits = 4;
    multi_side.data_user_bits_per_byte = 1;
    multi_side.byte_groups.trace = true;
    multi_side.data_ports.trace = true;
    multi_side.carry_groups = true;
    cases.push_back(multi_side);
    for (const auto &p : cases) {
      const auto hw = lower_axi4_outlet(p);
      REQUIRE(hw);
      REQUIRE(verify(hw.value().ir));
      CHECK(actual_write_payload_bits(hw.value()) == axi4_outlet_outstanding_bits(p).first);
    }
  }

  SECTION("Single outstanding merges Completion-first and Match-first responses") {
    Axi4OutletProfile p{"t0", 64, 4, 8, 2, true};
    p.memory_tags = true;
    p.tag_match = true;
    p.two_part_b = true;
    const auto hw = lower_axi4_outlet(p);
    REQUIRE(hw);
    OutletStepper s(hw.value().ir);
    s.set("nl_axi_awready", 1);
    s.set("nl_axi_wready", 1);
    s.set("nl_wrsp_ready", 1);
    auto send_write = [&](unsigned id) {
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_address", 0x100);
      s.set("nl_wreq_start_address", 0x100);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_count", 8);
      s.set("nl_wreq_id", id);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      REQUIRE(s.out("nl_wreq_ready") == 1);
      s.tick();
      s.set("nl_wreq_valid", 0);
      // AW and W handshake on the next cycle.
      REQUIRE(s.out("nl_axi_awvalid") == 1);
      REQUIRE(s.out("nl_axi_wvalid") == 1);
      s.tick();
    };

    // 1. Completion-only (SLVERR) then Match-only (Pass): preserves SLVERR and Pass.
    send_write(3);
    s.set("nl_axi_bvalid", 1);
    s.set("nl_axi_bid", 3);
    s.set("nl_axi_bresp", 2);
    s.set("nl_axi_bcomp", 1);
    s.set("nl_axi_btagmatch", 1);
    REQUIRE(s.out("nl_axi_bready") == 1);
    s.tick();
    CHECK(s.out("nl_wrsp_valid") == 0);
    s.set("nl_axi_bresp", 0);
    s.set("nl_axi_bcomp", 0);
    s.set("nl_axi_btagmatch", 3);
    REQUIRE(s.out("nl_axi_bready") == 1);
    s.tick();
    s.set("nl_axi_bvalid", 0);
    CHECK(s.out("nl_wrsp_valid") == 1);
    CHECK(s.out("nl_wrsp_result") == 2);
    CHECK(s.out("nl_wrsp_tag_match") == tag_match_pass);
    s.tick();

    // 2. Match-only (SLVERR, Fail) then Completion-only (OKAY): keeps SLVERR and Fail.
    send_write(5);
    s.set("nl_axi_bvalid", 1);
    s.set("nl_axi_bid", 5);
    s.set("nl_axi_bresp", 2);
    s.set("nl_axi_bcomp", 0);
    s.set("nl_axi_btagmatch", 2);
    REQUIRE(s.out("nl_axi_bready") == 1);
    s.tick();
    CHECK(s.out("nl_wrsp_valid") == 0);
    s.set("nl_axi_bcomp", 1);
    s.set("nl_axi_bresp", 0);
    s.set("nl_axi_btagmatch", 1);
    REQUIRE(s.out("nl_axi_bready") == 1);
    s.tick();
    s.set("nl_axi_bvalid", 0);
    CHECK(s.out("nl_wrsp_valid") == 1);
    CHECK(s.out("nl_wrsp_result") == 2);
    CHECK(s.out("nl_wrsp_tag_match") == tag_match_fail);
    s.tick();
  }

  SECTION("Multi outstanding merges out-of-order parts with interleaved responses and pooled IDs") {
    for (unsigned pooled : {0U, 2U}) {
      Axi4OutletProfile p{"t0", 64, 4, 8, 2, true};
      p.max_outstanding = 4;
      p.id_sources = {0, 1};
      p.memory_tags = true;
      p.tag_match = true;
      p.two_part_b = true;
      p.pooled_id_bits = pooled;
      const auto hw = lower_axi4_outlet(p);
      REQUIRE(hw);
      OutletStepper s(hw.value().ir);
      s.set("nl_axi_awready", 1);
      s.set("nl_axi_wready", 1);
      s.set("nl_wrsp_ready", 1);
      std::map<unsigned, unsigned> target_id;
      auto send_write = [&](unsigned src_id) {
        s.set("nl_wreq_valid", 1);
        s.set("nl_wreq_address", 0x100 + src_id * 64U);
        s.set("nl_wreq_start_address", 0x100 + src_id * 64U);
        s.set("nl_wreq_length", 0);
        s.set("nl_wreq_size", 3);
        s.set("nl_wreq_burst", 1);
        s.set("nl_wreq_count", 8);
        s.set("nl_wreq_id", src_id);
        s.set("nl_wreq_first", 1);
        s.set("nl_wreq_last", 1);
        REQUIRE(s.out("nl_wreq_ready") == 1);
        s.tick();
        s.set("nl_wreq_valid", 0);
        REQUIRE(s.out("nl_axi_awvalid") == 1);
        target_id[src_id] = static_cast<unsigned>(s.out("nl_axi_awid"));
        s.tick();
      };

      // Issue writes with IDs 1 and 2, then interleave combined ID 2 between ID 1's two parts.
      send_write(1);
      send_write(2);
      auto drive_b = [&](unsigned tid, unsigned bresp, unsigned bcomp, unsigned btm) {
        s.set("nl_axi_bvalid", 1);
        s.set("nl_axi_bid", tid);
        s.set("nl_axi_bresp", bresp);
        s.set("nl_axi_bcomp", bcomp);
        s.set("nl_axi_btagmatch", btm);
        while (s.out("nl_axi_bready") == 0)
          s.tick();
        s.tick();
        s.set("nl_axi_bvalid", 0);
      };
      // Part 1 of ID 1: Completion-only (SLVERR).
      drive_b(target_id[1], 2, 1, 1);
      for (int c = 0; c < 3; ++c) {
        CHECK(s.out("nl_wrsp_valid") == 0);
        s.tick();
      }
      // Combined B of ID 2 arrives in between and completes immediately.
      drive_b(target_id[2], 0, 1, 0);
      unsigned seen_id2 = 0;
      for (int c = 0; c < 4; ++c) {
        if (s.out("nl_wrsp_valid") == 1) {
          CHECK(s.out("nl_wrsp_id") == 2);
          CHECK(s.out("nl_wrsp_result") == 0);
          CHECK(s.out("nl_wrsp_tag_match") == tag_match_none);
          ++seen_id2;
        }
        s.tick();
      }
      CHECK(seen_id2 == 1);
      // Part 2 of ID 1: Match-only (Pass) completes ID 1 with saved SLVERR and Pass.
      drive_b(target_id[1], 0, 0, 3);
      unsigned seen_id1 = 0;
      for (int c = 0; c < 4; ++c) {
        if (s.out("nl_wrsp_valid") == 1) {
          CHECK(s.out("nl_wrsp_id") == 1);
          CHECK(s.out("nl_wrsp_result") == 2);
          CHECK(s.out("nl_wrsp_tag_match") == tag_match_pass);
          ++seen_id1;
        }
        s.tick();
      }
      CHECK(seen_id1 == 1);
    }
  }

  SECTION("Timeout after Completion-only answers SLVERR instead of the saved OKAY") {
    Axi4OutletProfile p{"t0", 64, 4, 8, 2, true};
    p.max_outstanding = 2;
    p.id_sources = {0, 1};
    p.timeout_cycles = 16;
    p.timeout_error_on_expiry = true;
    p.memory_tags = true;
    p.tag_match = true;
    p.two_part_b = true;
    const auto hw = lower_axi4_outlet(p);
    REQUIRE(hw);
    OutletStepper s(hw.value().ir);
    s.set("nl_axi_awready", 1);
    s.set("nl_axi_wready", 1);
    s.set("nl_wrsp_ready", 1);
    s.set("nl_wreq_valid", 1);
    s.set("nl_wreq_address", 0x100);
    s.set("nl_wreq_start_address", 0x100);
    s.set("nl_wreq_length", 0);
    s.set("nl_wreq_size", 3);
    s.set("nl_wreq_burst", 1);
    s.set("nl_wreq_count", 8);
    s.set("nl_wreq_id", 4);
    s.set("nl_wreq_first", 1);
    s.set("nl_wreq_last", 1);
    s.tick();
    s.set("nl_wreq_valid", 0);
    const auto tid = s.out("nl_axi_awid");
    s.tick();
    // Target sends Completion-only (OKAY) then never sends Match.
    s.set("nl_axi_bvalid", 1);
    s.set("nl_axi_bid", tid);
    s.set("nl_axi_bresp", 0);
    s.set("nl_axi_bcomp", 1);
    s.set("nl_axi_btagmatch", 1);
    s.tick();
    s.set("nl_axi_bvalid", 0);
    unsigned seen = 0;
    for (int c = 0; c < 30; ++c) {
      if (s.out("nl_wrsp_valid") == 1) {
        CHECK(s.out("nl_wrsp_result") == 2);
        CHECK(s.out("nl_wrsp_tag_match") == tag_match_none);
        ++seen;
      }
      s.tick();
    }
    CHECK(seen == 1);
    CHECK(s.out("nl_status_timed_out") == 1);
  }

  SECTION("Same-ID two-part Match responses complete in every order the target can use") {
    for (const unsigned pooled_bits : {0U, 2U}) {
      Axi4OutletProfile p{"t0", 64, 4, 8, 2, true};
      p.max_outstanding = 4;
      p.tag_bits = 2;
      p.id_sources = {0};
      p.source_bits = 2;
      p.pooled_id_bits = pooled_bits;
      p.response_user_bits = 4;
      p.response_user_port_bits = 4;
      p.mte = nocloom::Axi5Tagging::Standard;
      p.memory_tags = true;
      p.tag_match = true;
      p.two_part_b = true;
      const auto hw = lower_axi4_outlet(p);
      REQUIRE(hw);

      struct BBeat {
        unsigned comp, tagmatch, resp, user;
      };
      struct Expect {
        unsigned tag, result, tagmatch, user;
      };
      // Two writes of AXI ID 3, each a tag Match or not. A later Match write of the same target ID
      // waits for the Match of the earlier one before its AW goes out (IHI 0022 Issue L A12.2.6
      // gives a separate Match no order). aw_after lists the AWs out after each B beat.
      const auto run_seq = [&](bool first_match, bool second_match, const std::vector<BBeat> &beats,
                               const std::vector<Expect> &expect,
                               const std::vector<std::size_t> &aw_after = {}) {
        OutletStepper s(hw.value().ir);
        s.set("nl_axi_awready", 1);
        s.set("nl_axi_wready", 1);
        s.set("nl_wrsp_ready", 1);
        std::vector<std::uint64_t> tids;
        const auto step = [&] {
          if (s.out("nl_axi_awvalid") == 1)
            tids.push_back(s.out("nl_axi_awid"));
          s.tick();
        };
        for (unsigned k = 0; k < 2; ++k) {
          s.set("nl_wreq_valid", 1);
          s.set("nl_wreq_address", 0x100 + k * 0x40);
          s.set("nl_wreq_start_address", 0x100 + k * 0x40);
          s.set("nl_wreq_length", 0);
          s.set("nl_wreq_size", 3);
          s.set("nl_wreq_burst", 1);
          s.set("nl_wreq_count", 8);
          s.set("nl_wreq_id", 3);
          s.set("nl_wreq_tag", k);
          const bool is_match = (k == 0) ? first_match : second_match;
          s.set("nl_wreq_tag_op", is_match ? tag_op_match : tag_op_none);
          s.set("nl_wreq_first", 1);
          s.set("nl_wreq_last", 1);
          bool taken = false;
          for (int cyc = 0; cyc < 8 && !taken; ++cyc) {
            taken = s.out("nl_wreq_ready") == 1;
            step();
          }
          REQUIRE(taken);
          s.set("nl_wreq_valid", 0);
          for (int cyc = 0; cyc < 4; ++cyc)
            step();
        }
        REQUIRE_FALSE(tids.empty());

        std::vector<Expect> got;
        const auto sample = [&] {
          if (s.out("nl_wrsp_valid") == 1)
            got.push_back({static_cast<unsigned>(s.out("nl_wrsp_tag")),
                           static_cast<unsigned>(s.out("nl_wrsp_result")),
                           static_cast<unsigned>(s.out("nl_wrsp_tag_match")),
                           static_cast<unsigned>(s.out("nl_wrsp_user"))});
        };
        for (std::size_t i = 0; i < beats.size(); ++i) {
          const auto &b = beats[i];
          s.set("nl_axi_bvalid", 1);
          s.set("nl_axi_bid", tids[0]);
          s.set("nl_axi_bresp", b.resp);
          s.set("nl_axi_bcomp", b.comp);
          s.set("nl_axi_btagmatch", b.tagmatch);
          s.set("nl_axi_buser", b.user);
          bool took = false;
          for (int cyc = 0; cyc < 12; ++cyc) {
            sample();
            if (s.out("nl_axi_bready") == 1) {
              took = true;
              step();
              break;
            }
            step();
          }
          REQUIRE(took);
          s.set("nl_axi_bvalid", 0);
          for (int cyc = 0; cyc < 4; ++cyc) {
            sample();
            step();
          }
          if (i < aw_after.size())
            CHECK(tids.size() == aw_after[i]);
        }
        for (int cyc = 0; cyc < 12 && got.size() < expect.size(); ++cyc) {
          sample();
          step();
        }
        REQUIRE(tids.size() == 2);
        REQUIRE(tids[0] == tids[1]);
        REQUIRE(got.size() == expect.size());
        for (std::size_t i = 0; i < expect.size(); ++i) {
          CHECK(got[i].tag == expect[i].tag);
          CHECK(got[i].result == expect[i].result);
          CHECK(got[i].tagmatch == expect[i].tagmatch);
          CHECK(got[i].user == expect[i].user);
        }
      };

      // Comp0(0xa) leaves the second Match write waiting. Match0(Pass) lets its AW out, then
      // Comp1(0xb, SLVERR) and Match1(DECERR, Fail) test precedence.
      run_seq(true, true, {{1, 1, 0, 0xa}, {0, 3, 2, 1}, {1, 1, 2, 0xb}, {0, 2, 3, 2}},
              {{0, 2, tag_match_pass, 0xa}, {1, 1, tag_match_fail, 0xb}}, {1, 2, 2, 2});
      // mm_cc: Match0(Fail), Match1(Pass), Comp0(0xa), Comp1(0xb).
      run_seq(true, true, {{0, 2, 2, 1}, {0, 3, 3, 2}, {1, 1, 0, 0xa}, {1, 1, 2, 0xb}},
              {{0, 2, tag_match_fail, 0xa}, {1, 1, tag_match_pass, 0xb}}, {2, 2, 2, 2});
      // mc_mc: Match0(Pass), Comp0(0xa), Match1(Fail), Comp1(0xb).
      run_seq(true, true, {{0, 3, 0, 1}, {1, 1, 0, 0xa}, {0, 2, 0, 2}, {1, 1, 0, 0xb}},
              {{0, 0, tag_match_pass, 0xa}, {1, 0, tag_match_fail, 0xb}});
      // mc_comb: Match0(Pass), Comp0(0xa), Combined1(Fail, SLVERR, 0xb).
      run_seq(true, true, {{0, 3, 0, 1}, {1, 1, 0, 0xa}, {1, 2, 2, 0xb}},
              {{0, 0, tag_match_pass, 0xa}, {1, 2, tag_match_fail, 0xb}});
      // cn_m: Match0 + Normal1; Comp0(0xa), Normal1(0xc, SLVERR) deferred, then Match0(Pass).
      run_seq(true, false, {{1, 1, 0, 0xa}, {1, 0, 2, 0xc}, {0, 3, 0, 1}},
              {{0, 0, tag_match_pass, 0xa}, {1, 2, tag_match_none, 0xc}});
      // mn_c: Normal0 + Match1; Match1(Fail) arrives before Normal0(0xc), then Comp1(0xb).
      run_seq(false, true, {{0, 2, 0, 1}, {1, 0, 0, 0xc}, {1, 1, 0, 0xb}},
              {{0, 0, tag_match_none, 0xc}, {1, 0, tag_match_fail, 0xb}});
    }
  }
}

namespace {

struct OutletIrSim {
  const HardwareIR &ir;
  std::map<std::string, std::size_t> in_index;
  std::map<std::string, std::size_t> out_value;
  std::map<std::size_t, std::uint64_t> states;
  std::map<std::size_t, std::uint64_t> inputs;

  explicit OutletIrSim(const HardwareIR &hardware) : ir(hardware) {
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

struct AwBeat {
  std::uint64_t id, addr, len, size, burst, atop;
};
struct WBeat {
  std::uint64_t data, strb, last;
};
struct ArBeat {
  std::uint64_t id, addr, len, size, burst;
};
struct WrspBeat {
  std::uint64_t source, id, tag, result, exclusive;
};
struct RrspBeat {
  std::uint64_t source, id, tag, addr, count, data, first, last, result, exclusive;
};

struct OutletHarness {
  OutletIrSim sim;
  std::vector<AwBeat> aws;
  std::vector<WBeat> ws;
  std::vector<ArBeat> ars;
  std::vector<WrspBeat> wrsps;
  std::vector<RrspBeat> rrsps;

  explicit OutletHarness(const HardwareIR &ir) : sim(ir) {
    sim.set("nl_axi_awready", 1);
    sim.set("nl_axi_wready", 1);
    sim.set("nl_axi_arready", 1);
    sim.set("nl_wrsp_ready", 1);
    sim.set("nl_rrsp_ready", 1);
    if (sim.has_in("nl_hint_write_picked"))
      sim.set("nl_hint_write_picked", 1);
    if (sim.has_in("nl_hint_read_picked"))
      sim.set("nl_hint_read_picked", 1);
  }

  void clear() {
    aws.clear();
    ws.clear();
    ars.clear();
    wrsps.clear();
    rrsps.clear();
  }

  void step() {
    if (sim.get("nl_axi_awvalid") && sim.inputs.at(sim.in_index.at("nl_axi_awready"))) {
      aws.push_back({sim.has_out("nl_axi_awid") ? sim.get("nl_axi_awid") : 0,
                     sim.get("nl_axi_awaddr"), sim.get("nl_axi_awlen"), sim.get("nl_axi_awsize"),
                     sim.get("nl_axi_awburst"),
                     sim.has_out("nl_axi_awatop") ? sim.get("nl_axi_awatop") : 0});
    }
    if (sim.get("nl_axi_wvalid") && sim.inputs.at(sim.in_index.at("nl_axi_wready"))) {
      ws.push_back({sim.get("nl_axi_wdata"), sim.get("nl_axi_wstrb"), sim.get("nl_axi_wlast")});
    }
    if (sim.get("nl_axi_arvalid") && sim.inputs.at(sim.in_index.at("nl_axi_arready"))) {
      ars.push_back({sim.has_out("nl_axi_arid") ? sim.get("nl_axi_arid") : 0,
                     sim.get("nl_axi_araddr"), sim.get("nl_axi_arlen"), sim.get("nl_axi_arsize"),
                     sim.get("nl_axi_arburst")});
    }
    if (sim.get("nl_wrsp_valid") && sim.inputs.at(sim.in_index.at("nl_wrsp_ready"))) {
      wrsps.push_back(
          {sim.has_out("nl_wrsp_source") ? sim.get("nl_wrsp_source") : 0,
           sim.has_out("nl_wrsp_id") ? sim.get("nl_wrsp_id") : 0,
           sim.has_out("nl_wrsp_tag") ? sim.get("nl_wrsp_tag") : 0, sim.get("nl_wrsp_result"),
           sim.has_out("nl_wrsp_exclusive_okay") ? sim.get("nl_wrsp_exclusive_okay") : 0});
    }
    if (sim.get("nl_rrsp_valid") && sim.inputs.at(sim.in_index.at("nl_rrsp_ready"))) {
      rrsps.push_back(
          {sim.has_out("nl_rrsp_source") ? sim.get("nl_rrsp_source") : 0,
           sim.has_out("nl_rrsp_id") ? sim.get("nl_rrsp_id") : 0,
           sim.has_out("nl_rrsp_tag") ? sim.get("nl_rrsp_tag") : 0, sim.get("nl_rrsp_address"),
           sim.get("nl_rrsp_count"), sim.get("nl_rrsp_data"), sim.get("nl_rrsp_first"),
           sim.get("nl_rrsp_last"), sim.get("nl_rrsp_result"),
           sim.has_out("nl_rrsp_exclusive_okay") ? sim.get("nl_rrsp_exclusive_okay") : 0});
    }
    sim.tick();
  }

  void send_wreq(std::uint64_t addr, std::uint64_t len, std::uint64_t size, std::uint64_t atomic,
                 std::uint64_t source, std::uint64_t id, std::uint64_t tag, std::uint64_t pair_tag,
                 const std::vector<std::uint64_t> &datas, std::uint64_t strb,
                 std::uint64_t lock = 0, std::uint64_t cache = 0) {
    const std::uint64_t stride = std::uint64_t{1} << size;
    for (std::size_t k = 0; k < datas.size(); ++k) {
      sim.set("nl_wreq_valid", 1);
      sim.set("nl_wreq_write", 1);
      sim.set("nl_wreq_address", addr + k * stride);
      if (sim.has_in("nl_wreq_start_address"))
        sim.set("nl_wreq_start_address", addr);
      sim.set("nl_wreq_length", len);
      sim.set("nl_wreq_size", size);
      sim.set("nl_wreq_burst", 1);
      sim.set("nl_wreq_cache", cache);
      sim.set("nl_wreq_protection", 0);
      sim.set("nl_wreq_count", stride);
      sim.set("nl_wreq_error", 0);
      if (sim.has_in("nl_wreq_source"))
        sim.set("nl_wreq_source", source);
      if (sim.has_in("nl_wreq_id"))
        sim.set("nl_wreq_id", id);
      if (sim.has_in("nl_wreq_tag"))
        sim.set("nl_wreq_tag", tag);
      if (sim.has_in("nl_wreq_atomic"))
        sim.set("nl_wreq_atomic", atomic);
      if (sim.has_in("nl_wreq_pair_tag"))
        sim.set("nl_wreq_pair_tag", pair_tag);
      if (sim.has_in("nl_wreq_lock"))
        sim.set("nl_wreq_lock", lock);
      sim.set("nl_wreq_data", datas[k]);
      sim.set("nl_wreq_be", strb);
      sim.set("nl_wreq_first", k == 0 ? 1 : 0);
      sim.set("nl_wreq_last", k + 1 == datas.size() ? 1 : 0);
      bool accepted = false;
      for (int cyc = 0; cyc < 30; ++cyc) {
        const bool ready = sim.get("nl_wreq_ready") != 0;
        step();
        if (ready) {
          accepted = true;
          break;
        }
      }
      REQUIRE(accepted);
    }
    sim.set("nl_wreq_valid", 0);
  }

  void send_rreq(std::uint64_t addr, std::uint64_t len, std::uint64_t size, std::uint64_t source,
                 std::uint64_t id, std::uint64_t tag, std::uint64_t lock = 0) {
    sim.set("nl_rreq_valid", 1);
    sim.set("nl_rreq_write", 0);
    sim.set("nl_rreq_address", addr);
    if (sim.has_in("nl_rreq_start_address"))
      sim.set("nl_rreq_start_address", addr);
    sim.set("nl_rreq_length", len);
    sim.set("nl_rreq_size", size);
    sim.set("nl_rreq_burst", 1);
    sim.set("nl_rreq_cache", 0);
    sim.set("nl_rreq_protection", 0);
    sim.set("nl_rreq_count", std::uint64_t{1} << size);
    sim.set("nl_rreq_error", 0);
    if (sim.has_in("nl_rreq_source"))
      sim.set("nl_rreq_source", source);
    if (sim.has_in("nl_rreq_id"))
      sim.set("nl_rreq_id", id);
    if (sim.has_in("nl_rreq_tag"))
      sim.set("nl_rreq_tag", tag);
    if (sim.has_in("nl_rreq_atomic"))
      sim.set("nl_rreq_atomic", 0);
    if (sim.has_in("nl_rreq_pair_tag"))
      sim.set("nl_rreq_pair_tag", 0);
    if (sim.has_in("nl_rreq_lock"))
      sim.set("nl_rreq_lock", lock);
    sim.set("nl_rreq_first", 1);
    sim.set("nl_rreq_last", 1);
    bool accepted = false;
    for (int cyc = 0; cyc < 30; ++cyc) {
      const bool ready = sim.get("nl_rreq_ready") != 0;
      step();
      if (ready) {
        accepted = true;
        break;
      }
    }
    REQUIRE(accepted);
    sim.set("nl_rreq_valid", 0);
  }

  void drive_b(std::uint64_t bid, std::uint64_t bresp = 0) {
    sim.set("nl_axi_bvalid", 1);
    if (sim.has_in("nl_axi_bid"))
      sim.set("nl_axi_bid", bid);
    sim.set("nl_axi_bresp", bresp);
    bool accepted = false;
    for (int cyc = 0; cyc < 30; ++cyc) {
      const bool ready = sim.get("nl_axi_bready") != 0;
      step();
      if (ready) {
        accepted = true;
        break;
      }
    }
    REQUIRE(accepted);
    sim.set("nl_axi_bvalid", 0);
  }

  void drive_r(std::uint64_t rid, const std::vector<std::uint64_t> &datas,
               std::uint64_t rresp = 0) {
    for (std::size_t k = 0; k < datas.size(); ++k) {
      sim.set("nl_axi_rvalid", 1);
      if (sim.has_in("nl_axi_rid"))
        sim.set("nl_axi_rid", rid);
      sim.set("nl_axi_rdata", datas[k]);
      sim.set("nl_axi_rresp", rresp);
      sim.set("nl_axi_rlast", k + 1 == datas.size() ? 1 : 0);
      bool accepted = false;
      for (int cyc = 0; cyc < 30; ++cyc) {
        const bool ready = sim.get("nl_axi_rready") != 0;
        step();
        if (ready) {
          accepted = true;
          break;
        }
      }
      REQUIRE(accepted);
    }
    sim.set("nl_axi_rvalid", 0);
  }
};

Axi4OutletProfile native_atomic_profile(unsigned data_bits, unsigned max_outstanding,
                                        bool interleave) {
  Axi4OutletProfile p;
  p.name = "unit_atomic";
  p.data_bits = data_bits;
  p.id_bits = 4;
  p.packet_len_bits = 8;
  p.source_bits = 2;
  p.tag_bits = 3;
  p.atomic = true;
  p.pair_tag_bits = 3;
  p.atomic_target = AtomicAccess::Target;
  p.axi5_ports.atomic = true;
  p.max_outstanding = max_outstanding;
  p.interleave = interleave;
  p.id_sources = {0, 1};
  p.id_key.index_bits = 1;
  p.id_key.sources = {{{0}, {}}, {{1}, {}}};
  return p;
}

} // namespace

TEST_CASE("Native atomic outlet validates profile and isolates faces", "[axi4-outlet]") {
  // Reject invalid pair_tag_bits and unsupported target combinations.
  {
    auto p = native_atomic_profile(32, 1, false);
    p.pair_tag_bits = 7;
    CHECK_FALSE(lower_axi4_outlet(p));
    p.pair_tag_bits = 2;
    p.atomic = false;
    CHECK_FALSE(lower_axi4_outlet(p));
  }
  {
    auto p = native_atomic_profile(32, 1, false);
    p.axi5_ports.atomic = false;
    CHECK_FALSE(lower_axi4_outlet(p));
    p.axi5_ports.atomic = true;
    p.read_only = true;
    CHECK_FALSE(lower_axi4_outlet(p));
    p.read_only = false;
    p.write_only = true;
    CHECK_FALSE(lower_axi4_outlet(p));
    p.write_only = false;
    p.separate = true;
    CHECK_FALSE(lower_axi4_outlet(p));
    p.separate = false;
    p.pooled_id_bits = 3;
    CHECK_FALSE(lower_axi4_outlet(p));
    p.pooled_id_bits = 0;
    p.id_sources.clear();
    CHECK_FALSE(lower_axi4_outlet(p));
  }
  // An AXI5 target with AWATOP port but no reaching atomic initiator drives AWATOP zero.
  {
    Axi4OutletProfile p{"unit_zero_atop", 32, 4, 8, 0};
    p.axi5_ports.atomic = true;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    REQUIRE(verify(h.value().ir));
    OutletIrSim sim(h.value().ir);
    REQUIRE(sim.has_out("nl_axi_awatop"));
    CHECK(sim.get("nl_axi_awatop") == 0);
  }
  // Face isolation holds across 32, 64 and 1024-bit native atomic targets.
  for (unsigned width : {32U, 64U, 1024U})
    for (unsigned outstanding : {1U, 4U})
      for (bool ilv : {false, true}) {
        const auto p = native_atomic_profile(width, outstanding, ilv);
        const auto h = lower_axi4_outlet(p);
        REQUIRE(h);
        const auto &ir = h.value().ir;
        REQUIRE(verify(ir));
        CHECK(emit_verilog(ir) == emit_verilog(lower_axi4_outlet(p).value().ir));
        std::map<std::string, std::string> face;
        for (const auto &port : ir.ports)
          face[port.name] = port.endpoint;
        for (const auto &driver : ir.drivers) {
          const auto &port = ir.ports.at(driver.port.index);
          const auto inputs = cone_inputs(ir, driver.value.index);
          if (port.endpoint == "axi")
            for (const auto &in : inputs)
              CHECK_FALSE(network_face(face.at(in)));
          if (port.name == "nl_axi_rready")
            CHECK(inputs == std::set<std::string>{"nl_reset_n"});
        }
      }
}

TEST_CASE("Native atomic outlet handles Store, Load, Swap and Compare", "[axi4-outlet]") {
  for (unsigned outstanding : {1U, 4U})
    for (bool ilv : {false, true}) {
      INFO("outstanding=" << outstanding << " ilv=" << ilv);
      const auto p = native_atomic_profile(32, outstanding, ilv);
      const auto h = lower_axi4_outlet(p);
      REQUIRE(h);
      OutletHarness dut(h.value().ir);

      // 1. AtomicStore (ADD LE -> AWATOP 0x10, UMAX BE -> AWATOP 0x1E): B only, 0 R.
      dut.send_wreq(0x1000, 0, 2, atomic_code(AtomicOp::Add, false, false), 0, 3, 1, 0,
                    {0x00000007}, 0xF);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.aws.size() == 1);
      CHECK(dut.aws[0].addr == 0x1000);
      CHECK(dut.aws[0].burst == 1);
      CHECK(dut.aws[0].atop == 0x10);
      REQUIRE(dut.ws.size() == 1);
      CHECK(dut.ws[0].data == 0x00000007);
      CHECK(dut.ws[0].last == 1);
      dut.drive_b(dut.aws[0].id, 0);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.wrsps.size() == 1);
      CHECK(dut.wrsps[0].result == 0);
      CHECK(dut.wrsps[0].id == 3);
      CHECK(dut.wrsps[0].tag == 1);
      CHECK(dut.rrsps.empty());

      dut.clear();
      dut.send_wreq(0x1010, 0, 2, atomic_code(AtomicOp::Umax, true, false), 2, 4, 2, 0,
                    {0x00000009}, 0xF);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.aws.size() == 1);
      CHECK(dut.aws[0].atop == 0x1E);
      dut.drive_b(dut.aws[0].id, 0);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.wrsps.size() == 1);
      CHECK(dut.rrsps.empty());

      // 2. AtomicLoad 8B (2x32b beats, SMIN BE -> AWATOP 0x2D): R before B.
      dut.clear();
      dut.send_wreq(0x1020, 1, 2, atomic_code(AtomicOp::Smin, true, true), 2, 5, 1, 3,
                    {0x11111111, 0x22222222}, 0xF);
      for (int i = 0; i < 5; ++i)
        dut.step();
      REQUIRE(dut.aws.size() == 1);
      CHECK(dut.aws[0].addr == 0x1020);
      CHECK(dut.aws[0].len == 1);
      CHECK(dut.aws[0].size == 2);
      CHECK(dut.aws[0].burst == 1);
      CHECK(dut.aws[0].atop == 0x2D);
      REQUIRE(dut.ws.size() == 2);
      dut.drive_r(dut.aws[0].id, {0xAAAA1111, 0xBBBB2222});
      for (int i = 0; i < 5; ++i)
        dut.step();
      REQUIRE(dut.rrsps.size() == 2);
      CHECK(dut.rrsps[0].source == 3);
      CHECK(dut.rrsps[0].id == 5);
      CHECK(dut.rrsps[0].tag == 3);
      CHECK(dut.rrsps[0].addr == 0x1020);
      CHECK(dut.rrsps[0].data == 0xAAAA1111);
      CHECK(dut.rrsps[0].first == 1);
      CHECK(dut.rrsps[0].last == 0);
      CHECK(dut.rrsps[1].addr == 0x1024);
      CHECK(dut.rrsps[1].data == 0xBBBB2222);
      CHECK(dut.rrsps[1].first == 0);
      CHECK(dut.rrsps[1].last == 1);
      // Pool must remain occupied while B is still pending at capacity 1.
      if (outstanding == 1)
        CHECK(dut.sim.get("nl_wreq_ready") == 0);
      dut.drive_b(dut.aws[0].id, 0);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.wrsps.size() == 1);
      CHECK(dut.wrsps[0].source == 2);
      CHECK(dut.wrsps[0].id == 5);
      CHECK(dut.wrsps[0].tag == 1);
      CHECK(dut.sim.get("nl_wreq_ready") == 1);

      // 3. AtomicSwap 4B (AWATOP 0x30): B before R.
      dut.clear();
      dut.send_wreq(0x1040, 0, 2, atomic_code(AtomicOp::Swap, false, true), 0, 6, 2, 5,
                    {0xDEADBEEF}, 0xF);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.aws.size() == 1);
      CHECK(dut.aws[0].atop == 0x30);
      dut.drive_b(dut.aws[0].id, 0);
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.wrsps.size() == 1);
      CHECK(dut.wrsps[0].id == 6);
      CHECK(dut.wrsps[0].tag == 2);
      if (outstanding == 1)
        CHECK(dut.sim.get("nl_wreq_ready") == 0);
      dut.drive_r(dut.aws[0].id, {0xCAFEBABE});
      for (int i = 0; i < 4; ++i)
        dut.step();
      REQUIRE(dut.rrsps.size() == 1);
      CHECK(dut.rrsps[0].source == 1);
      CHECK(dut.rrsps[0].id == 6);
      CHECK(dut.rrsps[0].tag == 5);
      CHECK(dut.rrsps[0].data == 0xCAFEBABE);
      CHECK(dut.sim.get("nl_wreq_ready") == 1);

      // 4. AtomicCompare upper half, multi-beat (16B container -> 4 W beats, WRAP from base+8,
      // 2 R beats at base+8 and base+12).
      dut.clear();
      dut.send_wreq(0x2000, 3, 2, atomic_code(AtomicOp::CompareHigh, false, true), 0, 9, 3, 4,
                    {0x10, 0x20, 0x30, 0x40}, 0xF);
      for (int i = 0; i < 6; ++i)
        dut.step();
      REQUIRE(dut.aws.size() == 1);
      CHECK(dut.aws[0].addr == 0x2008);
      CHECK(dut.aws[0].burst == 2);
      CHECK(dut.aws[0].len == 3);
      CHECK(dut.aws[0].size == 2);
      CHECK(dut.aws[0].atop == 0x31);
      REQUIRE(dut.ws.size() == 4);
      dut.drive_r(dut.aws[0].id, {0x55550001, 0x55550002});
      dut.drive_b(dut.aws[0].id, 0);
      for (int i = 0; i < 5; ++i)
        dut.step();
      REQUIRE(dut.rrsps.size() == 2);
      CHECK(dut.rrsps[0].addr == 0x2008);
      CHECK(dut.rrsps[0].data == 0x55550001);
      CHECK(dut.rrsps[0].tag == 4);
      CHECK(dut.rrsps[1].addr == 0x200C);
      CHECK(dut.rrsps[1].data == 0x55550002);
      REQUIRE(dut.wrsps.size() == 1);
    }

  // 5. 64-bit native target single-beat upper-half Compare (8B container, WRAP from base+4,
  // 1 R beat of 4 bytes at base+4).
  {
    const auto p = native_atomic_profile(64, 4, true);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);
    dut.send_wreq(0x3000, 0, 3, atomic_code(AtomicOp::CompareHigh, false, true), 0, 2, 1, 6,
                  {0x2222222211111111ULL}, 0xFF);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    CHECK(dut.aws[0].addr == 0x3004);
    CHECK(dut.aws[0].burst == 2);
    CHECK(dut.aws[0].len == 0);
    CHECK(dut.aws[0].size == 3);
    CHECK(dut.aws[0].atop == 0x31);
    dut.drive_r(dut.aws[0].id, {0xABCDEF0100000000ULL});
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].addr == 0x3004);
    CHECK(dut.rrsps[0].count == 4);
    CHECK(dut.rrsps[0].tag == 6);
    CHECK(dut.rrsps[0].first == 1);
    CHECK(dut.rrsps[0].last == 1);
    REQUIRE(dut.wrsps.size() == 1);
  }
}

TEST_CASE("Native atomic outlet routes concurrent reads, timeout and network monitor",
          "[axi4-outlet]") {
  // Concurrent ordinary AR + AtomicLoad + AtomicSwap with out-of-order R and B.
  for (bool ilv : {false, true}) {
    const auto p = native_atomic_profile(32, 4, ilv);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    dut.send_rreq(0x4000, 0, 2, 1, 1, 1);
    dut.send_wreq(0x4010, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 2, 2, 6, {0x01}, 0xF);
    dut.send_wreq(0x4020, 0, 2, atomic_code(AtomicOp::Swap, false, true), 2, 3, 3, 7, {0x02}, 0xF);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    CHECK(dut.ars[0].addr == 0x4000);
    CHECK(dut.ars[0].len == 0);
    CHECK(dut.ars[0].burst == 1);
    REQUIRE(dut.aws.size() == 2);
    const auto ar_id = dut.ars[0].id;
    const auto load_id = dut.aws[0].id;
    const auto swap_id = dut.aws[1].id;
    REQUIRE(ar_id != load_id);
    REQUIRE(load_id != swap_id);
    REQUIRE(ar_id != swap_id);

    // Return R in reverse order: Swap, ordinary Read, Load.
    dut.drive_r(swap_id, {0x33333333});
    dut.drive_r(ar_id, {0x11111111});
    dut.drive_r(load_id, {0x22222222});
    dut.drive_b(swap_id, 0);
    dut.drive_b(load_id, 0);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 3);
    CHECK(dut.rrsps[0].id == 3);
    CHECK(dut.rrsps[0].tag == 7);
    CHECK(dut.rrsps[0].data == 0x33333333);
    CHECK(dut.rrsps[1].id == 1);
    CHECK(dut.rrsps[1].tag == 1);
    CHECK(dut.rrsps[1].data == 0x11111111);
    CHECK(dut.rrsps[2].id == 2);
    CHECK(dut.rrsps[2].tag == 6);
    CHECK(dut.rrsps[2].data == 0x22222222);
    REQUIRE(dut.wrsps.size() == 2);
  }

  // Target timeout (on_expiry: error) produces SLVERR on both B and R.
  {
    auto p = native_atomic_profile(32, 4, true);
    p.timeout_cycles = 16;
    p.timeout_error_on_expiry = true;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);
    dut.send_wreq(0x5000, 1, 2, atomic_code(AtomicOp::Add, false, true), 0, 4, 1, 5, {0x1, 0x2},
                  0xF);
    for (int i = 0; i < 40; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 2);
    REQUIRE(dut.rrsps.size() == 2);
    CHECK(dut.rrsps[0].result == 2);
    CHECK(dut.rrsps[1].result == 2);
    CHECK(dut.rrsps[0].tag == 5);
  }

  // Network exclusive monitor clears an overlapping reservation on a native atomic.
  {
    auto p = native_atomic_profile(32, 4, false);
    p.exclusive = true;
    p.exclusive_target = {ExclusiveAccess::Network, 4, 4};
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    // 1. Exclusive read reserves 0x6000.
    dut.send_rreq(0x6000, 0, 2, 1, 1, 0, 1);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    dut.drive_r(dut.ars[0].id, {0x12345678});
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].exclusive == 1);

    // 2. Native AtomicStore from another source at 0x6000 clears the reservation.
    dut.clear();
    dut.send_wreq(0x6000, 0, 2, atomic_code(AtomicOp::Add, false, false), 2, 2, 0, 0, {0x1}, 0xF);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);

    // 3. Exclusive write from source 0 fails (zero WSTRB and exclusive_okay == 0).
    dut.clear();
    dut.send_wreq(0x6000, 0, 2, 0, 0, 1, 0, 0, {0x99999999}, 0xF, 1);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    REQUIRE(dut.ws.size() == 1);
    CHECK(dut.ws[0].strb == 0);
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].exclusive == 0);
  }
}

TEST_CASE("Outlet profile validates compact capacities, splits and align_wrap", "[axi4-outlet]") {
  for (unsigned bad : {0U, 17U, 48U, 256U}) {
    Axi4OutletProfile p{"unit", 64, 4, 8, 3, true};
    p.id_sources = {0, 1};
    p.max_outstanding = bad;
    CHECK_FALSE(lower_axi4_outlet(p));
  }
  for (const bool ro : {true, false}) {
    Axi4OutletProfile p{"unit", 64, 4, 8, 3, true};
    p.id_sources = {0, 1};
    p.max_outstanding = 32;
    p.read_only = ro;
    p.write_only = !ro;
    p.capacity_split = nocloom::TargetCapacitySplit{16, 16};
    auto rejected = lower_axi4_outlet(p);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.diagnostics().front().code == "NCL_AXI4_CAPACITY");
  }
  {
    Axi4OutletProfile p{"unit", 64, 4, 8, 3, true};
    p.id_sources = {0, 1};
    p.max_outstanding = 32;
    p.capacity_split = nocloom::TargetCapacitySplit{16, 17};
    auto rejected = lower_axi4_outlet(p);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.diagnostics().front().code == "NCL_AXI4_CAPACITY");
  }
  {
    Axi4OutletProfile p{"unit", 64, 4, 8, 3, true};
    p.id_sources = {0, 1};
    p.max_outstanding = 32;
    p.align_wrap = true;
    auto rejected = lower_axi4_outlet(p);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.diagnostics().front().code == "NCL_AXI4_CAPACITY_COMBINATION");
  }
  {
    Axi4OutletProfile p{"unit", 64, 4, 8, 3, true};
    p.id_sources = {0, 1};
    p.max_outstanding = 32;
    p.compact_rows = true;
    REQUIRE(lower_axi4_outlet(p));
    p.fused_merge = true;
    p.read_cursor_bits = 3;
    REQUIRE(lower_axi4_outlet(p));
  }
  {
    Axi4OutletProfile p{"unit", 64, 4, 4, 3, true};
    p.id_sources = {0, 1};
    p.max_outstanding = 32;
    p.axi3 = true;
    p.axi_len_bits = 4;
    p.pooled_id_bits = 2;
    auto rejected = lower_axi4_outlet(p);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.diagnostics().front().code == "NCL_AXI4_CAPACITY_COMBINATION");
  }
}

TEST_CASE("Compact outlet row table handles concurrency, ordering, local errors and timeouts",
          "[axi4-outlet]") {
  auto base_profile = [](unsigned cap) {
    Axi4OutletProfile p;
    p.name = "unit_compact";
    p.data_bits = 64;
    p.id_bits = 4;
    p.packet_len_bits = 8;
    p.axi_len_bits = 8;
    p.source_bits = 2;
    p.start_address = true;
    p.address_bits = 16;
    p.transport_address_bits = 32;
    p.id_sources = {0};
    p.max_outstanding = cap;
    p.compact_rows = true;
    p.interleave = true;
    p.separate = true;
    p.mappings = {nocloom::AddressMapping{0x0000ULL, 0x8000ULL, 0x0000ULL}};
    return p;
  };

  // 1. Same-group dual free-row allocation on the last 2 rows of an 8-row shared pool +
  //    back-to-back same-RID ordering + out-of-order different-RID completion.
  {
    auto p = base_profile(8);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    // Fill 6 rows with reads (2 with ID 1, 4 with IDs 2..5).
    dut.send_rreq(0x100, 1, 3, 1, 1, 0);
    dut.send_rreq(0x120, 0, 3, 1, 1, 0);
    for (unsigned id = 2; id <= 5; ++id)
      dut.send_rreq(0x200 + 0x20 * id, 0, 3, 1, id, 0);
    for (int i = 0; i < 12; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 6);

    // Offer a read (ID 6) and a single-beat write (ID 7) simultaneously into the last 2 rows (6,
    // 7).
    dut.sim.set("nl_rreq_valid", 1);
    dut.sim.set("nl_rreq_write", 0);
    dut.sim.set("nl_rreq_address", 0x300);
    dut.sim.set("nl_rreq_start_address", 0x300);
    dut.sim.set("nl_rreq_length", 0);
    dut.sim.set("nl_rreq_size", 3);
    dut.sim.set("nl_rreq_burst", 1);
    dut.sim.set("nl_rreq_count", 8);
    dut.sim.set("nl_rreq_error", 0);
    dut.sim.set("nl_rreq_source", 1);
    dut.sim.set("nl_rreq_id", 6);
    dut.sim.set("nl_rreq_first", 1);
    dut.sim.set("nl_rreq_last", 1);

    dut.sim.set("nl_wreq_valid", 1);
    dut.sim.set("nl_wreq_write", 1);
    dut.sim.set("nl_wreq_address", 0x400);
    dut.sim.set("nl_wreq_start_address", 0x400);
    dut.sim.set("nl_wreq_length", 0);
    dut.sim.set("nl_wreq_size", 3);
    dut.sim.set("nl_wreq_burst", 1);
    dut.sim.set("nl_wreq_count", 8);
    dut.sim.set("nl_wreq_error", 0);
    dut.sim.set("nl_wreq_source", 0);
    dut.sim.set("nl_wreq_id", 7);
    dut.sim.set("nl_wreq_data", 0xCAFEBABE12345678ULL);
    dut.sim.set("nl_wreq_be", 0xFF);
    dut.sim.set("nl_wreq_first", 1);
    dut.sim.set("nl_wreq_last", 1);
    REQUIRE(dut.sim.get("nl_rreq_ready") == 1);
    REQUIRE(dut.sim.get("nl_wreq_ready") == 1);
    dut.step();
    dut.sim.set("nl_rreq_valid", 0);
    dut.sim.set("nl_wreq_valid", 0);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 7);
    REQUIRE(dut.aws.size() == 1);
    REQUIRE(dut.ws.size() == 1);

    // Complete out-of-order: ID 6 first, then the two ID 1 reads in FIFO order, plus the B for
    // ID 7.
    dut.drive_r(dut.ars[6].id, {0x6666ULL});
    dut.drive_r(dut.ars[0].id, {0x11110001ULL, 0x11110002ULL});
    dut.drive_r(dut.ars[1].id, {0x11110003ULL});
    dut.drive_b(dut.aws[0].id, 0);
    for (unsigned k = 2; k <= 5; ++k)
      dut.drive_r(dut.ars[k].id, {0xA000ULL + k});
    for (int i = 0; i < 12; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].id == 7);
    CHECK(dut.wrsps[0].result == 0);
    REQUIRE(dut.rrsps.size() == 8);
    CHECK(dut.rrsps[0].id == 6);
    CHECK(dut.rrsps[0].data == 0x6666ULL);
    CHECK(dut.rrsps[1].id == 1);
    CHECK(dut.rrsps[1].data == 0x11110001ULL);
    CHECK(dut.rrsps[1].first == 1);
    CHECK(dut.rrsps[1].last == 0);
    CHECK(dut.rrsps[2].id == 1);
    CHECK(dut.rrsps[2].data == 0x11110002ULL);
    CHECK(dut.rrsps[2].first == 0);
    CHECK(dut.rrsps[2].last == 1);
    CHECK(dut.rrsps[3].id == 1);
    CHECK(dut.rrsps[3].data == 0x11110003ULL);
    CHECK(dut.rrsps[3].first == 1);
    CHECK(dut.rrsps[3].last == 1);
  }

  // 2. Local decode miss read interleaved with active native R + single-beat refused write +
  //    B parking under wrsp backpressure.
  {
    auto p = base_profile(8);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    // Send a native read (ID 1) and an out-of-window decode miss read (ID 2, 2 beats).
    dut.send_rreq(0x100, 0, 3, 1, 1, 0);
    dut.send_rreq(0x9000, 1, 3, 1, 2, 0);
    // Send a single-beat out-of-window write (ID 3) -> refused bypasses target AW/W.
    dut.send_wreq(0x9000, 0, 3, 0, 0, 3, 0, 0, {0xDEADULL}, 0xFF);
    for (int i = 0; i < 6; ++i)
      dut.step();
    CHECK(dut.aws.empty());
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].id == 3);
    CHECK(dut.wrsps[0].result == 1);

    // Native read answers while local miss drains through local_active.
    REQUIRE(dut.ars.size() == 1);
    dut.drive_r(dut.ars[0].id, {0xBEEF0001ULL});
    for (int i = 0; i < 16; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 3);
    unsigned native_beats = 0, miss_beats = 0;
    for (const auto &r : dut.rrsps) {
      if (r.id == 1) {
        CHECK(r.result == 0);
        CHECK(r.data == 0xBEEF0001ULL);
        ++native_beats;
      } else {
        CHECK(r.id == 2);
        CHECK(r.result == 1);
        ++miss_beats;
      }
    }
    CHECK(native_beats == 1);
    CHECK(miss_beats == 2);

    // Backpressure wrsp_ready=0 across two native writes to exercise b_parked.
    dut.clear();
    dut.send_wreq(0x200, 0, 3, 0, 0, 4, 0, 0, {0x11ULL}, 0xFF);
    dut.send_wreq(0x208, 0, 3, 0, 0, 5, 0, 0, {0x22ULL}, 0xFF);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 2);
    dut.sim.set("nl_wrsp_ready", 0);
    dut.drive_b(dut.aws[0].id, 0);
    dut.drive_b(dut.aws[1].id, 2);
    for (int i = 0; i < 4; ++i)
      dut.step();
    CHECK(dut.wrsps.empty());
    dut.sim.set("nl_wrsp_ready", 1);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 2);
    CHECK(dut.wrsps[0].id == 4);
    CHECK(dut.wrsps[0].result == 0);
    CHECK(dut.wrsps[1].id == 5);
    CHECK(dut.wrsps[1].result == 2);
  }

  // 3. Fused ID pool (2-bit physical ID across K=32 rows) + timeout error mode.
  {
    auto p = base_profile(32);
    p.pooled_id_bits = 2;
    p.port_id_bits = 4;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);
    for (unsigned id = 0; id < 5; ++id)
      dut.send_rreq(0x100 + 0x10 * id, 0, 3, 1, id, 0);
    for (int i = 0; i < 16; ++i)
      dut.step();
    // Only 4 distinct physical IDs can be active simultaneously; 5th sits in ar_head until one
    // completes, then a 6th distinct ID can enter.
    REQUIRE(dut.ars.size() == 4);
    dut.drive_r(dut.ars[0].id, {0x1000ULL});
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 5);
    dut.send_rreq(0x150, 0, 3, 1, 5, 0);
    for (unsigned k = 1; k < 5; ++k)
      dut.drive_r(dut.ars[k].id, {0x1000ULL + k});
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 6);
    dut.drive_r(dut.ars[5].id, {0x1005ULL});
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 6);
  }
  {
    auto p = base_profile(8);
    p.timeout_cycles = 16;
    p.timeout_error_on_expiry = true;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);
    dut.send_rreq(0x100, 1, 3, 1, 3, 0);
    dut.send_wreq(0x200, 0, 3, 0, 0, 4, 0, 0, {0x55ULL}, 0xFF);
    for (int i = 0; i < 48; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].id == 4);
    CHECK(dut.wrsps[0].result == 2);
    REQUIRE(dut.rrsps.size() == 2);
    CHECK(dut.rrsps[0].id == 3);
    CHECK(dut.rrsps[0].result == 2);
    CHECK(dut.rrsps[1].id == 3);
    CHECK(dut.rrsps[1].result == 2);
  }
}

TEST_CASE("Compact outlet fuses width conversion for writes and reads", "[axi4-outlet]") {
  auto fused_profile = [](unsigned cap, unsigned timeout = 0) {
    Axi4OutletProfile p;
    p.name = "unit_fused";
    p.data_bits = 64;
    p.id_bits = 4;
    p.packet_len_bits = 8;
    p.axi_len_bits = 8;
    p.source_bits = 2;
    p.start_address = true;
    p.address_bits = 16;
    p.transport_address_bits = 32;
    p.id_sources = {0};
    p.max_outstanding = cap;
    p.compact_rows = true;
    p.fused_merge = true;
    p.read_cursor_bits = 8;
    p.interleave = true;
    p.separate = true;
    p.timeout_cycles = timeout;
    p.timeout_error_on_expiry = timeout != 0;
    p.mappings = {nocloom::AddressMapping{0x0000ULL, 0x8000ULL, 0x0000ULL}};
    return p;
  };

  auto send_fused_write =
      [](OutletHarness &dut, std::uint64_t start_addr, std::uint64_t len, std::uint64_t size,
         std::uint64_t burst, std::uint64_t id, const std::vector<std::uint64_t> &addrs,
         const std::vector<std::uint64_t> &datas, const std::vector<std::uint64_t> &strbs) {
        constexpr std::uint64_t kTargetBytes = 8;
        const std::uint64_t beat_mask = (std::uint64_t{1} << size) - 1;
        for (std::size_t k = 0; k < datas.size(); ++k) {
          const bool ends = ((addrs[k] | beat_mask) & (kTargetBytes - 1)) == (kTargetBytes - 1);
          dut.sim.set("nl_wreq_valid", 1);
          dut.sim.set("nl_wreq_write", 1);
          dut.sim.set("nl_wreq_address", addrs[k]);
          dut.sim.set("nl_wreq_start_address", start_addr);
          dut.sim.set("nl_wreq_length", len);
          dut.sim.set("nl_wreq_size", size);
          dut.sim.set("nl_wreq_burst", burst);
          dut.sim.set("nl_wreq_cache", 0);
          dut.sim.set("nl_wreq_protection", 0);
          dut.sim.set("nl_wreq_count", std::uint64_t{1} << size);
          dut.sim.set("nl_wreq_error", 0);
          dut.sim.set("nl_wreq_source", 0);
          dut.sim.set("nl_wreq_id", id);
          dut.sim.set("nl_wreq_data", datas[k]);
          dut.sim.set("nl_wreq_be", strbs[k]);
          dut.sim.set("nl_wreq_first", k == 0 ? 1 : 0);
          dut.sim.set("nl_wreq_last", k + 1 == datas.size() ? 1 : 0);
          if (dut.sim.has_in("nl_wreq_ends"))
            dut.sim.set("nl_wreq_ends", ends ? 1 : 0);
          bool accepted = false;
          for (int cyc = 0; cyc < 30; ++cyc) {
            const bool ready = dut.sim.get("nl_wreq_ready") != 0;
            dut.step();
            if (ready) {
              accepted = true;
              break;
            }
          }
          REQUIRE(accepted);
        }
        dut.sim.set("nl_wreq_valid", 0);
      };

  auto send_fused_read = [](OutletHarness &dut, std::uint64_t start_addr, std::uint64_t len,
                            std::uint64_t size, std::uint64_t burst, std::uint64_t id) {
    dut.sim.set("nl_rreq_valid", 1);
    dut.sim.set("nl_rreq_write", 0);
    dut.sim.set("nl_rreq_address", start_addr);
    dut.sim.set("nl_rreq_start_address", start_addr);
    dut.sim.set("nl_rreq_length", len);
    dut.sim.set("nl_rreq_size", size);
    dut.sim.set("nl_rreq_burst", burst);
    dut.sim.set("nl_rreq_cache", 0);
    dut.sim.set("nl_rreq_protection", 0);
    dut.sim.set("nl_rreq_count", std::uint64_t{1} << size);
    dut.sim.set("nl_rreq_error", 0);
    dut.sim.set("nl_rreq_source", 1);
    dut.sim.set("nl_rreq_id", id);
    dut.sim.set("nl_rreq_first", 1);
    dut.sim.set("nl_rreq_last", 1);
    bool accepted = false;
    for (int cyc = 0; cyc < 30; ++cyc) {
      const bool ready = dut.sim.get("nl_rreq_ready") != 0;
      dut.step();
      if (ready) {
        accepted = true;
        break;
      }
    }
    REQUIRE(accepted);
    dut.sim.set("nl_rreq_valid", 0);
  };

  // 1. Fused write gathering: aligned INCR, unaligned INCR, small WRAP, and shifted multi-word
  // WRAP.
  {
    auto p = fused_profile(32);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    // Aligned INCR: 4 narrow 32-bit beats -> 2 wide 64-bit beats.
    send_fused_write(dut, 0x100, 3, 2, 1, 1, {0x100, 0x104, 0x108, 0x10C},
                     {0x0000000011111111ULL, 0x2222222200000000ULL, 0x0000000033333333ULL,
                      0x4444444400000000ULL},
                     {0x0F, 0xF0, 0x0F, 0xF0});
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    CHECK(dut.aws[0].addr == 0x100);
    CHECK(dut.aws[0].len == 1);
    CHECK(dut.aws[0].size == 3);
    CHECK(dut.aws[0].burst == 1);
    REQUIRE(dut.ws.size() == 2);
    CHECK(dut.ws[0].data == 0x2222222211111111ULL);
    CHECK(dut.ws[0].strb == 0xFF);
    CHECK(dut.ws[0].last == 0);
    CHECK(dut.ws[1].data == 0x4444444433333333ULL);
    CHECK(dut.ws[1].strb == 0xFF);
    CHECK(dut.ws[1].last == 1);
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].id == 1);

    // Unaligned INCR: 3 narrow beats starting at 0x104 -> 2 wide beats (upper half, then full).
    dut.clear();
    send_fused_write(dut, 0x104, 2, 2, 1, 2, {0x104, 0x108, 0x10C},
                     {0xAAAA000100000000ULL, 0x00000000BBBB0002ULL, 0xCCCC000300000000ULL},
                     {0xF0, 0x0F, 0xF0});
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    CHECK(dut.aws[0].addr == 0x104);
    CHECK(dut.aws[0].len == 1);
    CHECK(dut.aws[0].size == 3);
    REQUIRE(dut.ws.size() == 2);
    CHECK(dut.ws[0].data == 0xAAAA000100000000ULL);
    CHECK(dut.ws[0].strb == 0xF0);
    CHECK(dut.ws[1].data == 0xCCCC0003BBBB0002ULL);
    CHECK(dut.ws[1].strb == 0xFF);
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);

    // Small WRAP: 4 x 2B beats in [0x120, 0x128) starting at 0x126 -> 1 wide INCR word.
    dut.clear();
    send_fused_write(dut, 0x126, 3, 1, 2, 3, {0x126, 0x120, 0x122, 0x124},
                     {0x4444000000000000ULL, 0x0000000000001111ULL, 0x0000000022220000ULL,
                      0x0000333300000000ULL},
                     {0xC0, 0x03, 0x0C, 0x30});
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    CHECK(dut.aws[0].addr == 0x120);
    CHECK(dut.aws[0].len == 0);
    CHECK(dut.aws[0].size == 3);
    CHECK(dut.aws[0].burst == 1);
    REQUIRE(dut.ws.size() == 1);
    CHECK(dut.ws[0].data == 0x4444333322221111ULL);
    CHECK(dut.ws[0].strb == 0xFF);
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);

    // Unaligned multi-word WRAP write: 4 x 4B beats in [0x140, 0x150) starting at 0x144 ->
    // shifts start word to 0x148, emits 0x148 then held 0x140.
    dut.clear();
    send_fused_write(dut, 0x144, 3, 2, 2, 4, {0x144, 0x148, 0x14C, 0x140},
                     {0x2222222200000000ULL, 0x0000000033333333ULL, 0x4444444400000000ULL,
                      0x0000000011111111ULL},
                     {0xF0, 0x0F, 0xF0, 0x0F});
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.aws.size() == 1);
    CHECK(dut.aws[0].addr == 0x148);
    CHECK(dut.aws[0].len == 1);
    CHECK(dut.aws[0].size == 3);
    CHECK(dut.aws[0].burst == 2);
    REQUIRE(dut.ws.size() == 2);
    CHECK(dut.ws[0].data == 0x4444444433333333ULL);
    CHECK(dut.ws[0].strb == 0xFF);
    CHECK(dut.ws[1].data == 0x2222222211111111ULL);
    CHECK(dut.ws[1].strb == 0xFF);
    dut.drive_b(dut.aws[0].id, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
  }

  // 2. Fused read serialization: unaligned INCR with prefix/suffix masking, small WRAP,
  //    aligned multi-word WRAP, and unaligned multi-word narrow WRAP mode=0 passthrough.
  {
    auto p = fused_profile(32);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    // Unaligned INCR: 3 narrow 32-bit beats from 0x204 -> 2 wide target words.
    send_fused_read(dut, 0x204, 2, 2, 1, 1);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    CHECK(dut.ars[0].addr == 0x204);
    CHECK(dut.ars[0].len == 1);
    CHECK(dut.ars[0].size == 3);
    CHECK(dut.ars[0].burst == 1);
    dut.drive_r(dut.ars[0].id, {0xAAAA1111DEADBEEFULL, 0xCCCC3333BBBB2222ULL});
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 3);
    CHECK((dut.rrsps[0].addr & 0xFF) == 0x04);
    CHECK(dut.rrsps[0].first == 1);
    CHECK(dut.rrsps[0].last == 0);
    CHECK(dut.rrsps[0].data == 0xAAAA111100000000ULL);
    CHECK((dut.rrsps[1].addr & 0xFF) == 0x08);
    CHECK(dut.rrsps[1].first == 0);
    CHECK(dut.rrsps[1].last == 0);
    CHECK(dut.rrsps[1].data == 0xCCCC3333BBBB2222ULL);
    CHECK((dut.rrsps[2].addr & 0xFF) == 0x0C);
    CHECK(dut.rrsps[2].first == 0);
    CHECK(dut.rrsps[2].last == 1);
    CHECK(dut.rrsps[2].data == 0xCCCC3333BBBB2222ULL);

    // Small WRAP: 4 x 2B beats in [0x240, 0x248) starting at 0x246 -> 1 target word, 4 serialized
    // beats.
    dut.clear();
    send_fused_read(dut, 0x246, 3, 1, 2, 2);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    CHECK(dut.ars[0].addr == 0x240);
    CHECK(dut.ars[0].len == 0);
    CHECK(dut.ars[0].size == 3);
    CHECK(dut.ars[0].burst == 1);
    dut.drive_r(dut.ars[0].id, {0x4444333322221111ULL});
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 4);
    CHECK((dut.rrsps[0].addr & 0xFF) == 0x46);
    CHECK(dut.rrsps[0].first == 1);
    CHECK((dut.rrsps[1].addr & 0xFF) == 0x40);
    CHECK((dut.rrsps[2].addr & 0xFF) == 0x42);
    CHECK((dut.rrsps[3].addr & 0xFF) == 0x44);
    CHECK(dut.rrsps[3].last == 1);

    // Aligned multi-word WRAP: 4 x 4B beats in [0x260, 0x270) starting at 0x268 -> 2 wide WRAP
    // words.
    dut.clear();
    send_fused_read(dut, 0x268, 3, 2, 2, 3);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    CHECK(dut.ars[0].addr == 0x268);
    CHECK(dut.ars[0].len == 1);
    CHECK(dut.ars[0].size == 3);
    CHECK(dut.ars[0].burst == 2);
    dut.drive_r(dut.ars[0].id, {0x2222222211111111ULL, 0x4444444433333333ULL});
    for (int i = 0; i < 10; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 4);
    CHECK((dut.rrsps[0].addr & 0xFF) == 0x68);
    CHECK((dut.rrsps[1].addr & 0xFF) == 0x6C);
    CHECK((dut.rrsps[2].addr & 0xFF) == 0x60);
    CHECK((dut.rrsps[3].addr & 0xFF) == 0x64);
    CHECK(dut.rrsps[3].last == 1);

    // Unaligned multi-word narrow WRAP read: stays mode=0 native passthrough (0 replay!).
    dut.clear();
    send_fused_read(dut, 0x284, 3, 2, 2, 4);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    CHECK(dut.ars[0].addr == 0x284);
    CHECK(dut.ars[0].len == 3);
    CHECK(dut.ars[0].size == 2);
    CHECK(dut.ars[0].burst == 2);
    dut.drive_r(dut.ars[0].id, {0x1111111100000000ULL, 0x0000000022222222ULL, 0x3333333300000000ULL,
                                0x0000000044444444ULL});
    for (int i = 0; i < 10; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 4);
    CHECK((dut.rrsps[0].addr & 0xFF) == 0x84);
    CHECK((dut.rrsps[1].addr & 0xFF) == 0x88);
    CHECK((dut.rrsps[2].addr & 0xFF) == 0x8C);
    CHECK((dut.rrsps[3].addr & 0xFF) == 0x80);
    CHECK(dut.rrsps[3].last == 1);
  }

  // 3. Keyed-opt timeout takeover of a partially received merged read: first 2 beats answer OK
  //    from H, remaining 2 beats complete as SLVERR from local_active with first=0.
  {
    auto p = fused_profile(32, 16);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);

    send_fused_read(dut, 0x300, 3, 2, 1, 5);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    CHECK(dut.ars[0].len == 1);
    // Deliver ONLY the first target word (RLAST=0), then let watchdog expire.
    dut.sim.set("nl_axi_rvalid", 1);
    dut.sim.set("nl_axi_rid", dut.ars[0].id);
    dut.sim.set("nl_axi_rdata", 0x2222222211111111ULL);
    dut.sim.set("nl_axi_rresp", 0);
    dut.sim.set("nl_axi_rlast", 0);
    bool rx = false;
    for (int cyc = 0; cyc < 10; ++cyc) {
      const bool ready = dut.sim.get("nl_axi_rready") != 0;
      dut.step();
      if (ready) {
        rx = true;
        break;
      }
    }
    REQUIRE(rx);
    dut.sim.set("nl_axi_rvalid", 0);
    for (int i = 0; i < 40; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 4);
    CHECK(dut.rrsps[0].result == 0);
    CHECK(dut.rrsps[0].first == 1);
    CHECK(dut.rrsps[0].last == 0);
    CHECK((dut.rrsps[0].addr & 0xFF) == 0x00);
    CHECK(dut.rrsps[1].result == 0);
    CHECK(dut.rrsps[1].first == 0);
    CHECK(dut.rrsps[1].last == 0);
    CHECK((dut.rrsps[1].addr & 0xFF) == 0x04);
    CHECK(dut.rrsps[2].result == 2);
    CHECK(dut.rrsps[2].first == 0);
    CHECK(dut.rrsps[2].last == 0);
    CHECK((dut.rrsps[2].addr & 0xFF) == 0x08);
    CHECK(dut.rrsps[3].result == 2);
    CHECK(dut.rrsps[3].first == 0);
    CHECK(dut.rrsps[3].last == 1);
    CHECK((dut.rrsps[3].addr & 0xFF) == 0x0C);
  }
}

TEST_CASE("Shared width plan matches across all burst shapes and fused read passthrough",
          "[axi4-outlet]") {
  for (unsigned bytes : {8U, 16U, 32U}) {
    const unsigned t = std::bit_width(bytes) - 1;
    const unsigned lb = 8U;
    const unsigned ab = 32U;
    for (bool write : {false, true}) {
      logic::Logic l;
      logic::Fields f{{"start_address", l.in("req", "addr", ab)},
                      {"length", l.in("req", "len", lb)},
                      {"size", l.in("req", "size", 3)},
                      {"burst", l.in("req", "burst", 2)}};
      const auto word = l.num(ab, bytes);
      const auto std_p = axi4_width_plan(l, f, write, bytes, t, lb, ab, word, false);
      const auto fused_p = axi4_width_plan(l, f, write, bytes, t, lb, ab, word, !write);
      l.out("std", "mode", std_p.mode);
      l.out("std", "len", std_p.length);
      l.out("std", "size", std_p.size);
      l.out("std", "start", std_p.start);
      l.out("std", "kind", std_p.kind);
      l.out("fused", "mode", fused_p.mode);
      l.out("fused", "len", fused_p.length);
      l.out("fused", "size", fused_p.size);
      l.out("fused", "start", fused_p.start);
      l.out("fused", "kind", fused_p.kind);
      const auto hw = l.finish("nocloom_unit_width_plan");
      REQUIRE(hw);
      OutletIrSim sim(hw.value().ir);
      for (unsigned burst : {0U, 1U, 2U}) {
        const std::vector<unsigned> lens =
            burst == 2 ? std::vector<unsigned>{1U, 3U, 7U, 15U}
                       : std::vector<unsigned>{0U, 1U, 2U, 3U, 7U, 15U, 31U, 63U, 255U};
        for (unsigned sz = 0; sz <= t; ++sz) {
          const unsigned stride = 1U << sz;
          for (unsigned len : lens) {
            for (unsigned off = 0; off < bytes; off += stride) {
              const std::uint64_t addr = 0x1000ULL + off;
              sim.set("nl_req_addr", addr);
              sim.set("nl_req_len", len);
              sim.set("nl_req_size", sz);
              sim.set("nl_req_burst", burst);
              const bool big_wrap = burst == 2 && ((len + 1U) << sz) > bytes;
              const bool expect_passthrough = !write && big_wrap && (off != 0) && (sz < t);
              if (expect_passthrough) {
                CHECK(sim.get("nl_std_mode") == 2);
                CHECK(sim.get("nl_fused_mode") == 0);
              } else {
                CHECK(sim.get("nl_fused_mode") == sim.get("nl_std_mode"));
                if (sim.get("nl_std_mode") != 0) {
                  CHECK(sim.get("nl_fused_len") == sim.get("nl_std_len"));
                  CHECK(sim.get("nl_fused_size") == sim.get("nl_std_size"));
                  CHECK(sim.get("nl_fused_start") == sim.get("nl_std_start"));
                  CHECK(sim.get("nl_fused_kind") == sim.get("nl_std_kind"));
                }
              }
            }
          }
        }
      }
    }
  }
}

TEST_CASE("Compact outlet enforces illegal RID frontiers, direct bypass, and CMO dataless",
          "[axi4-outlet]") {
  auto make_compact = [](unsigned cap, bool direct = false, unsigned timeout = 0) {
    Axi4OutletProfile p;
    p.name = "unit_compact_rework";
    p.data_bits = 64;
    p.id_bits = 4;
    p.packet_len_bits = 8;
    p.axi_len_bits = 8;
    p.source_bits = 2;
    p.address_bits = 16;
    p.transport_address_bits = 32;
    p.id_sources = {0};
    p.max_outstanding = cap;
    p.compact_rows = true;
    p.interleave = true;
    p.separate = true;
    p.response_direct = direct;
    p.timeout_cycles = timeout;
    p.timeout_error_on_expiry = timeout != 0;
    p.mappings = {nocloom::AddressMapping{0x0000ULL, 0x8000ULL, 0x0000ULL}};
    return p;
  };

  // 1. Interleaved illegal RID fallback with row reuse + H holding tail picks key frontier
  //    (rank 1, 2 beats) instead of reused row 0 (rank 2, 1 beat).
  {
    const auto p = make_compact(32);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);
    // Warm up and free row 0 via key 3.
    dut.send_rreq(0x100, 0, 3, 1, 3, 0);
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 1);
    dut.drive_r(dut.ars[0].id, {0x33ULL});
    for (int i = 0; i < 4; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    dut.clear();

    // Admit three key-1 reads: A (1 beat, row 1), B (2 beats, row 2), C (1 beat, reused row 0).
    // Hold rrsp_ready=0 so A's tail stays buffered in H[0] when illegal RID arrives.
    dut.sim.set("nl_rrsp_ready", 0);
    dut.send_rreq(0x200, 0, 3, 1, 1, 0);
    dut.send_rreq(0x210, 1, 3, 1, 1, 0);
    dut.send_rreq(0x220, 0, 3, 1, 1, 0);
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 3);
    // Return A's tail into H[0].
    dut.drive_r(1, {0xAAULL});
    // Send illegal RID=7, RLAST=0: must target B (beat 0 of 2, SLVERR), NOT C (1 beat).
    dut.sim.set("nl_axi_rvalid", 1);
    dut.sim.set("nl_axi_rid", 7);
    dut.sim.set("nl_axi_rdata", 0xBAD0ULL);
    dut.sim.set("nl_axi_rresp", 0);
    dut.sim.set("nl_axi_rlast", 0);
    bool acc = false;
    for (int i = 0; i < 6; ++i) {
      const bool rdy = dut.sim.get("nl_axi_rready") != 0;
      dut.step();
      if (rdy) {
        acc = true;
        break;
      }
    }
    REQUIRE(acc);
    dut.sim.set("nl_axi_rvalid", 0);
    // Unstall rrsp and complete B's beat 1 and C's beat 0 normally.
    dut.sim.set("nl_rrsp_ready", 1);
    dut.drive_r(1, {0xBB11ULL});
    dut.drive_r(1, {0xCC00ULL});
    for (int i = 0; i < 10; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 4);
    CHECK(dut.rrsps[0].result == 0);
    CHECK(dut.rrsps[0].last == 1);
    CHECK(dut.rrsps[0].data == 0xAAULL);
    CHECK(dut.rrsps[1].result == 2);
    CHECK(dut.rrsps[1].first == 1);
    CHECK(dut.rrsps[1].last == 0);
    CHECK(dut.rrsps[2].result == 0);
    CHECK(dut.rrsps[2].first == 0);
    CHECK(dut.rrsps[2].last == 1);
    CHECK(dut.rrsps[2].data == 0xBB11ULL);
    CHECK(dut.rrsps[3].result == 0);
    CHECK(dut.rrsps[3].first == 1);
    CHECK(dut.rrsps[3].last == 1);
    CHECK(dut.rrsps[3].data == 0xCC00ULL);
  }

  // 2. Direct empty-slot zero-latency bypass: rrsp_valid asserts on the exact cycle rvalid arrives,
  //    and holds bit-identical outputs across rrsp_ready backpressure.
  {
    const auto p = make_compact(32, true);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    OutletHarness dut(h.value().ir);
    dut.send_rreq(0x300, 0, 3, 1, 2, 0);
    dut.send_rreq(0x310, 0, 3, 1, 3, 0);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.ars.size() == 2);
    // Drive beat for ID 2 with rrsp_ready=1: must appear combinationally on rrsp_valid immediately!
    dut.sim.set("nl_rrsp_ready", 1);
    dut.sim.set("nl_axi_rvalid", 1);
    dut.sim.set("nl_axi_rid", 2);
    dut.sim.set("nl_axi_rdata", 0x123456789ABCDEF0ULL);
    dut.sim.set("nl_axi_rresp", 0);
    dut.sim.set("nl_axi_rlast", 1);
    CHECK(dut.sim.get("nl_axi_rready") == 1);
    CHECK(dut.sim.get("nl_rrsp_valid") == 1);
    CHECK(dut.sim.get("nl_rrsp_id") == 2);
    CHECK(dut.sim.get("nl_rrsp_data") == 0x123456789ABCDEF0ULL);
    CHECK(dut.sim.get("nl_rrsp_last") == 1);
    dut.step();
    // Drive beat for ID 3 with rrsp_ready=0: stalls cleanly and stays bit-identical on next cycle.
    dut.sim.set("nl_rrsp_ready", 0);
    dut.sim.set("nl_axi_rid", 3);
    dut.sim.set("nl_axi_rdata", 0xCAFEBABE00001111ULL);
    CHECK(dut.sim.get("nl_rrsp_valid") == 1);
    CHECK(dut.sim.get("nl_rrsp_id") == 3);
    CHECK(dut.sim.get("nl_rrsp_data") == 0xCAFEBABE00001111ULL);
    dut.step();
    dut.sim.set("nl_axi_rvalid", 0);
    dut.sim.set("nl_axi_rdata", 0);
    CHECK(dut.sim.get("nl_rrsp_valid") == 1);
    CHECK(dut.sim.get("nl_rrsp_id") == 3);
    CHECK(dut.sim.get("nl_rrsp_data") == 0xCAFEBABE00001111ULL);
    dut.sim.set("nl_rrsp_ready", 1);
    dut.step();
    REQUIRE(dut.rrsps.size() == 2);
  }

  // Dataless reads allocate a row flag only when CMO is enabled. They use a 64-byte AR
  // line and clear RDATA, data-group RUSER and RPOISON. Interleaved responses keep their
  // response-user and trace bits.
  {
    const auto base = make_compact(32);
    const auto hw_no_cmo = lower_axi4_outlet(base);
    REQUIRE(hw_no_cmo);
    for (const auto &[name, id] : hw_no_cmo.value().bindings)
      CHECK(name.find(".dataless") == std::string::npos);

    auto p = make_compact(32);
    p.axi5_ports.read_cmo = true;
    p.axi5_ports.read_snoop = true;
    p.axi5_ports.domain = true;
    p.axi5_attributes.cmo = 2;
    p.user_bits = 2;
    p.response_user_bits = 4;
    p.response_user_port_bits = 4;
    p.carry_groups = true;
    p.byte_groups.user = 1;
    p.byte_groups.poison = true;
    p.byte_groups.trace = true;
    p.data_user_bits_per_byte = 3;
    p.data_ports.user = 8;
    p.data_ports.poison = true;
    p.data_ports.trace = true;
    const auto hw = lower_axi4_outlet(p);
    REQUIRE(hw);
    REQUIRE(verify(hw.value().ir));
    unsigned dataless_states = 0;
    for (const auto &[name, id] : hw.value().bindings)
      if (name.ends_with(".dataless"))
        ++dataless_states;
    CHECK(dataless_states == 32);

    OutletIrSim sim(hw.value().ir);
    sim.set("nl_axi_arready", 1);
    sim.set("nl_rrsp_ready", 1);
    auto issue_read = [&](std::uint64_t addr, unsigned id, unsigned cmo) {
      sim.set("nl_rreq_valid", 1);
      sim.set("nl_rreq_address", addr);
      sim.set("nl_rreq_length", 0);
      sim.set("nl_rreq_size", 3);
      sim.set("nl_rreq_burst", 1);
      sim.set("nl_rreq_cache", 0xF);
      sim.set("nl_rreq_protection", 0);
      sim.set("nl_rreq_count", 8);
      sim.set("nl_rreq_error", 0);
      sim.set("nl_rreq_source", 1);
      sim.set("nl_rreq_id", id);
      sim.set("nl_rreq_user", cmo);
      sim.set("nl_rreq_first", 1);
      sim.set("nl_rreq_last", 1);
      REQUIRE(sim.get("nl_rreq_ready") == 1);
      sim.tick();
      sim.set("nl_rreq_valid", 0);
    };
    std::vector<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>> ar_log;
    auto poll_ar = [&]() {
      if (sim.get("nl_axi_arvalid") != 0)
        ar_log.emplace_back(sim.get("nl_axi_arid"), sim.get("nl_axi_araddr"),
                            sim.get("nl_axi_arsnoop"), sim.get("nl_axi_ardomain"));
    };
    issue_read(0x108, 1, 0); // Normal read
    poll_ar();
    issue_read(0x228, 2, 1); // CleanShared CMO (arsnoop=8, 64B line base 0x200)
    poll_ar();
    issue_read(0x310, 3, 0); // Normal read
    for (int i = 0; i < 4; ++i) {
      poll_ar();
      sim.tick();
    }
    REQUIRE(ar_log.size() == 3);
    CHECK(std::get<0>(ar_log[1]) == 2);
    CHECK(std::get<1>(ar_log[1]) == 0x200);
    CHECK(std::get<2>(ar_log[1]) == 8);
    CHECK(std::get<3>(ar_log[1]) == 0);

    // Return CMO (ID 2) out of order first, then normal read (ID 1), both carrying non-zero RDATA,
    // RUSER (resp=0xA, data=0xFF), RPOISON=1, RTRACE=1.
    struct ROut {
      std::uint64_t id, data, user, groups;
    };
    std::vector<ROut> r_log;
    auto drive_r_cmo = [&](unsigned id, std::uint64_t data, std::uint64_t ruser_full,
                           std::uint64_t rpoison, std::uint64_t rtrace) {
      sim.set("nl_axi_rvalid", 1);
      sim.set("nl_axi_rid", id);
      sim.set("nl_axi_rdata", data);
      sim.set("nl_axi_rresp", 0);
      sim.set("nl_axi_rlast", 1);
      sim.set("nl_axi_ruser", ruser_full);
      sim.set("nl_axi_rpoison", rpoison);
      sim.set("nl_axi_rtrace", rtrace);
      REQUIRE(sim.get("nl_axi_rready") == 1);
      if (sim.get("nl_rrsp_valid") != 0)
        r_log.push_back({sim.get("nl_rrsp_id"), sim.get("nl_rrsp_data"), sim.get("nl_rrsp_user"),
                         sim.get("nl_rrsp_data_user")});
      sim.tick();
      sim.set("nl_axi_rvalid", 0);
    };
    drive_r_cmo(2, 0xDEADBEEFCAFEBABEULL, (0xFFULL << 4) | 0xAULL, 1, 1);
    drive_r_cmo(1, 0x1122334455667788ULL, (0xFFULL << 4) | 0x5ULL, 1, 1);
    drive_r_cmo(3, 0x99AABBCCDDEEFF00ULL, (0xAAULL << 4) | 0x3ULL, 0, 0);
    for (int i = 0; i < 6; ++i) {
      if (sim.get("nl_rrsp_valid") != 0)
        r_log.push_back({sim.get("nl_rrsp_id"), sim.get("nl_rrsp_data"), sim.get("nl_rrsp_user"),
                         sim.get("nl_rrsp_data_user")});
      sim.tick();
    }
    REQUIRE(r_log.size() == 3);
    // ID 2 (CMO): data==0, resp user==0xA preserved, each 3-bit byte group has only trace bit
    // (0b100).
    CHECK(r_log[0].id == 2);
    CHECK(r_log[0].data == 0);
    CHECK(r_log[0].user == 0xA);
    std::uint64_t expect_trace_only = 0;
    std::uint64_t expect_all_groups = 0;
    for (unsigned byte = 0; byte < 8; ++byte) {
      expect_trace_only |= std::uint64_t{0b100} << (3 * byte);
      expect_all_groups |= std::uint64_t{0b111} << (3 * byte);
    }
    CHECK(r_log[0].groups == expect_trace_only);
    // ID 1 (normal): full data, resp user==0x5, all byte group bits preserved.
    CHECK(r_log[1].id == 1);
    CHECK(r_log[1].data == 0x1122334455667788ULL);
    CHECK(r_log[1].user == 0x5);
    CHECK(r_log[1].groups == expect_all_groups);
  }

  SECTION("network atomic mode wraps compact AXI4 targets and preserves offset and flow") {
    for (bool split : {false, true}) {
      Axi4OutletProfile p;
      p.name = split ? "compact_atomic_split" : "compact_atomic_shared";
      p.data_bits = 64;
      p.id_bits = 2;
      p.source_bits = 1;
      p.id_sources = {0};
      p.max_outstanding = 32;
      if (split)
        p.capacity_split = nocloom::TargetCapacitySplit{16, 16};
      p.interleave = true;
      p.atomic = true;
      p.atomic_target = AtomicAccess::Network;
      p.pair_tag_bits = 3;
      p.read_cursor_bits = 3;
      p.flows = 2;
      p.address_bits = 20;
      p.mappings = {{.base = 0x00000, .size = 0x10000, .local_address = 0x00000, .flow = 0},
                    {.base = 0x10000, .size = 0x10000, .local_address = 0x00000, .flow = 1}};

      auto res = lower_axi4_outlet(p);
      REQUIRE(res);
      const auto &ir = res.value().ir;
      bool has_wreq_atomic = false;
      bool has_wreq_pair_tag = false;
      for (const auto &port : ir.ports) {
        if (port.endpoint == "wreq" && port.signal == "atomic")
          has_wreq_atomic = true;
        if (port.endpoint == "wreq" && port.signal == "pair_tag")
          has_wreq_pair_tag = true;
      }
      CHECK(has_wreq_atomic);
      CHECK(has_wreq_pair_tag);

      auto no_atomic = p;
      no_atomic.atomic = false;
      no_atomic.atomic_target = AtomicAccess::None;
      no_atomic.pair_tag_bits = 0;
      const auto bits_atomic = axi4_outlet_outstanding_bits(p);
      const auto bits_plain = axi4_outlet_outstanding_bits(no_atomic);
      CHECK(bits_atomic.first > bits_plain.first);

      // Execute a 4-byte AtomicLoad(ADD) to Normal memory at offset 4 in flow 1.
      OutletHarness h(ir);
      std::uint64_t b_flow = 0, r_flow = 0;
      h.send_wreq(0x10004, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 1, 0, 2,
                  {0x0000000500000000ULL}, 0xf0, /*lock=*/0, /*cache=*/2);
      for (int i = 0; i < 12 && h.ars.empty(); ++i)
        h.step();
      REQUIRE(h.ars.size() == 1);
      CHECK(h.ars[0].addr == 0x0004);
      CHECK(h.ars[0].size == 2);
      // Old 32-bit value at offset 4 is 0x00000010 (upper lane); lower lane has sentinel.
      h.drive_r(h.ars[0].id, {0x00000010DEAD0000ULL}, 0);
      for (int i = 0; i < 12 && h.ws.empty(); ++i)
        h.step();
      REQUIRE(h.aws.size() == 1);
      REQUIRE(h.ws.size() == 1);
      CHECK(h.aws[0].addr == 0x0004);
      CHECK((h.ws[0].data >> 32) == 0x00000015ULL);
      CHECK(h.ws[0].strb == 0xf0);
      h.drive_b(h.aws[0].id, 0);
      for (int i = 0; i < 16 && (h.wrsps.empty() || h.rrsps.empty()); ++i) {
        if (h.sim.get("nl_wrsp_valid") != 0 && h.sim.has_out("nl_hint_response_flow"))
          b_flow = h.sim.get("nl_hint_response_flow");
        if (h.sim.get("nl_rrsp_valid") != 0 && h.sim.has_out("nl_hint_response_flow"))
          r_flow = h.sim.get("nl_hint_response_flow");
        h.step();
      }
      REQUIRE(h.wrsps.size() == 1);
      REQUIRE(h.rrsps.size() == 1);
      CHECK(h.wrsps[0].result == 0);
      CHECK(h.rrsps[0].result == 0);
      CHECK((h.rrsps[0].data >> 32) == 0x00000010ULL);
      CHECK(b_flow == 1);
      CHECK(r_flow == 1);
    }
  }
}

TEST_CASE("Compact fused-merge outlet monitors pre-merge write ranges", "[axi4-outlet]") {
  for (const bool split : {true, false}) {
    Axi4OutletProfile p;
    p.name = split ? "unit_merge_split" : "unit_merge_deep";
    p.data_bits = 64;
    p.id_bits = 2;
    p.packet_len_bits = 4;
    p.axi_len_bits = 4;
    p.source_bits = 2;
    p.start_address = true;
    p.address_bits = 16;
    p.transport_address_bits = 32;
    p.write_address_bits = 32;
    p.read_cursor_bits = 3;
    p.id_sources = {0, 1};
    p.max_outstanding = split ? 4U : 32U;
    if (split)
      p.capacity_split = nocloom::TargetCapacitySplit{2, 2};
    p.compact_rows = true;
    p.fused_merge = true;
    p.interleave = true;
    p.separate = true;
    p.exclusive = true;
    p.exclusive_target = {ExclusiveAccess::Network, 4, 1};
    p.mappings = {nocloom::AddressMapping{0x10000ULL, 0x1000ULL, 0x0000ULL}};

    const auto hw = lower_axi4_outlet(p);
    REQUIRE(hw);
    REQUIRE(verify(hw.value().ir));
    const auto &b = hw.value().bindings;
    REQUIRE(b.contains("w.aw.orig_size"));
    REQUIRE(b.contains("w.aw.orig_burst"));
    CHECK(hw.value().ir.values.at(b.at("w.aw.orig_size").index).width == 3U);
    CHECK(hw.value().ir.values.at(b.at("w.aw.orig_burst").index).width == 2U);

    // Without network exclusive monitor, no extra pre-merge AW registers are added.
    auto plain = p;
    plain.exclusive = false;
    plain.exclusive_target = {};
    const auto hw_plain = lower_axi4_outlet(plain);
    REQUIRE(hw_plain);
    CHECK_FALSE(hw_plain.value().bindings.contains("w.aw.orig_size"));
    CHECK_FALSE(hw_plain.value().bindings.contains("w.aw.orig_burst"));

    const auto eval_contaminated = [&](OutletStepper &s, std::uint64_t r_addr, unsigned r_size) {
      s.set("nl_rreq_valid", 1);
      s.set("nl_rreq_source", 1);
      s.set("nl_rreq_id", 2);
      s.set("nl_rreq_address", r_addr);
      s.set("nl_rreq_start_address", r_addr);
      s.set("nl_rreq_length", 0);
      s.set("nl_rreq_size", r_size);
      s.set("nl_rreq_burst", 1);
      s.set("nl_rreq_lock", 1);
      s.set("nl_rreq_count", 1ULL << r_size);
      s.set("nl_rreq_first", 1);
      s.set("nl_rreq_last", 1);
      const auto v =
          evaluate_cone(hw.value().ir, b.at("r.exclusive_contaminated").index, s.state, s.in);
      REQUIRE(v);
      s.set("nl_rreq_valid", 0);
      return *v;
    };

    // 1. 2-beat 32-bit WRAP starting at 0x10004 wraps to 0x10000: must contaminate 0x10000
    //    while waiting in AW and while waiting in the row table.
    {
      OutletStepper s(hw.value().ir);
      s.set("nl_wrsp_ready", 1);
      s.set("nl_rrsp_ready", 1);
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 0);
      s.set("nl_axi_arready", 1);
      // Beat 0: 0x10004 (gathered).
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_source", 2);
      s.set("nl_wreq_id", 1);
      s.set("nl_wreq_address", 0x10004);
      s.set("nl_wreq_start_address", 0x10004);
      s.set("nl_wreq_length", 1);
      s.set("nl_wreq_size", 2);
      s.set("nl_wreq_burst", 2);
      s.set("nl_wreq_be", 0xf0);
      s.set("nl_wreq_count", 4);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 0);
      REQUIRE(s.out("nl_wreq_ready") == 1);
      s.tick();
      // Beat 1: 0x10000 (emits merged 64-bit word into AW).
      s.set("nl_wreq_address", 0x10000);
      s.set("nl_wreq_be", 0x0f);
      s.set("nl_wreq_first", 0);
      s.set("nl_wreq_last", 1);
      REQUIRE(s.out("nl_wreq_ready") == 1);
      s.tick();
      s.set("nl_wreq_valid", 0);
      REQUIRE(s.out("nl_axi_awvalid") == 1);
      CHECK(eval_contaminated(s, 0x10000, 2) == 1U);
      CHECK(eval_contaminated(s, 0x10004, 2) == 1U);
      CHECK(eval_contaminated(s, 0x10008, 2) == 0U);
      // Accept AW and W so write moves from AW register to row table.
      s.set("nl_axi_awready", 1);
      s.set("nl_axi_wready", 1);
      s.tick();
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 0);
      REQUIRE(s.out("nl_axi_awvalid") == 0);
      CHECK(eval_contaminated(s, 0x10000, 2) == 1U);
      CHECK(eval_contaminated(s, 0x10004, 2) == 1U);
      CHECK(eval_contaminated(s, 0x10008, 2) == 0U);
    }

    // 2. Unaligned 1-beat INCR at 0x10007 (size 2, beat container 0x10004): must contaminate
    //    0x10007 (size 0) in AW and row table, and must not contaminate 0x10000.
    {
      OutletStepper s(hw.value().ir);
      s.set("nl_wrsp_ready", 1);
      s.set("nl_rrsp_ready", 1);
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 0);
      s.set("nl_axi_arready", 1);
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_source", 2);
      s.set("nl_wreq_id", 1);
      s.set("nl_wreq_address", 0x10004);
      s.set("nl_wreq_start_address", 0x10007);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 2);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_be", 0x80);
      s.set("nl_wreq_count", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      REQUIRE(s.out("nl_wreq_ready") == 1);
      s.tick();
      s.set("nl_wreq_valid", 0);
      REQUIRE(s.out("nl_axi_awvalid") == 1);
      CHECK(eval_contaminated(s, 0x10007, 0) == 1U);
      CHECK(eval_contaminated(s, 0x10000, 2) == 0U);
      s.set("nl_axi_awready", 1);
      s.set("nl_axi_wready", 1);
      s.tick();
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 0);
      REQUIRE(s.out("nl_axi_awvalid") == 0);
      CHECK(eval_contaminated(s, 0x10007, 0) == 1U);
      CHECK(eval_contaminated(s, 0x10000, 2) == 0U);
    }
  }
}
