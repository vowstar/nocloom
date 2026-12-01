#include "core/axi4_outlet.hpp"
#include "core/ir_cone.hpp"
#include "core/message.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <map>
#include <set>

using namespace nocloom::detail;
using nocloom::AddressWindow;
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
