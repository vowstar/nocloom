#include "core/axi4_outlet.hpp"
#include "core/atomic.hpp"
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
                 std::uint64_t lock = 0) {
    const std::uint64_t stride = std::uint64_t{1} << size;
    for (std::size_t k = 0; k < datas.size(); ++k) {
      sim.set("nl_wreq_valid", 1);
      sim.set("nl_wreq_write", 1);
      sim.set("nl_wreq_address", addr + k * stride);
      sim.set("nl_wreq_length", len);
      sim.set("nl_wreq_size", size);
      sim.set("nl_wreq_burst", 1);
      sim.set("nl_wreq_cache", 0);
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
    auto rejected = lower_axi4_outlet(p);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.diagnostics().front().code == "NCL_AXI4_CAPACITY_COMBINATION");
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
