#include "core/axi4_initiator.hpp"
#include "core/atomic.hpp"
#include "core/ir_cone.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <set>
#include <vector>

using namespace nocloom;
using namespace nocloom::detail;

namespace {
Axi4InitiatorProfile profile(unsigned data_bits = 32, unsigned len_bits = 8, unsigned id_bits = 4,
                             bool read = true, bool write = true) {
  Axi4InitiatorProfile p;
  p.name = "probe";
  p.data_bits = data_bits;
  p.axi_len_bits = len_bits;
  p.id_bits = id_bits;
  p.read = read;
  p.write = write;
  return p;
}
bool has_diagnostic(const std::vector<Diagnostic> &diagnostics, const std::string &code) {
  return std::ranges::any_of(diagnostics, [&](const auto &d) { return d.code == code; });
}
const Port *find_port(const HardwareIR &ir, const std::string &name) {
  auto it = std::ranges::find_if(ir.ports, [&](const auto &p) { return p.name == name; });
  return it != ir.ports.end() ? &*it : nullptr;
}
void bound_states_zeroed(const NodeHardware &h) {
  std::set<std::size_t> actual;
  for (const auto &[name, id] : h.bindings)
    if (h.ir.values.at(id.index).op == Op::State)
      actual.insert(id.index);
  REQUIRE(actual.size() == h.ir.states.size());
  for (const auto &s : h.ir.states) {
    REQUIRE(actual.contains(s.output.index));
    REQUIRE(s.reset.has_value());
    REQUIRE(s.reset->value == 0);
  }
}
} // namespace

TEST_CASE("AXI4 initiator accepts the parameterized profile matrix", "[axi4-initiator]") {
  for (unsigned data_bits : {32u, 64u, 128u, 256u, 512u, 1024u})
    for (unsigned len_bits : {4u, 8u})
      for (unsigned id_bits : {0u, 1u, 8u})
        for (bool read_only : {false, true}) {
          auto p = profile(data_bits, len_bits, id_bits, true, !read_only);
          CAPTURE(data_bits, len_bits, id_bits, read_only);
          auto lowered = lower_axi4_initiator(p);
          REQUIRE(lowered);
          const auto &h = lowered.value();
          REQUIRE(verify(h.ir));
          REQUIRE(h.ir.name == "nocloom_axi4_initiator_probe");
          bound_states_zeroed(h);
          // Deterministic lowering: repeated generation is byte-identical.
          auto second = lower_axi4_initiator(p);
          REQUIRE(second);
          REQUIRE(emit_verilog(h.ir) == emit_verilog(second.value().ir));
        }
}

TEST_CASE("AXI4 initiator signal face follows the contract field order", "[axi4-initiator]") {
  auto lowered = lower_axi4_initiator(profile(64, 8, 4));
  REQUIRE(lowered);
  const auto &ir = lowered.value().ir;
  // AXI4 slave face, full signal set minus QoS/USER/REGION.
  for (const auto *name :
       {"nl_axi_awid",    "nl_axi_awaddr",  "nl_axi_awlen",   "nl_axi_awsize",  "nl_axi_awburst",
        "nl_axi_awlock",  "nl_axi_awcache", "nl_axi_awprot",  "nl_axi_awvalid", "nl_axi_awready",
        "nl_axi_wdata",   "nl_axi_wstrb",   "nl_axi_wlast",   "nl_axi_wvalid",  "nl_axi_wready",
        "nl_axi_bid",     "nl_axi_bresp",   "nl_axi_bvalid",  "nl_axi_bready",  "nl_axi_arid",
        "nl_axi_araddr",  "nl_axi_arlen",   "nl_axi_arsize",  "nl_axi_arburst", "nl_axi_arlock",
        "nl_axi_arcache", "nl_axi_arprot",  "nl_axi_arvalid", "nl_axi_arready", "nl_axi_rid",
        "nl_axi_rdata",   "nl_axi_rresp",   "nl_axi_rlast",   "nl_axi_rvalid",  "nl_axi_rready"})
    REQUIRE(find_port(ir, name) != nullptr);
  for (const auto *name :
       {"nl_axi_awqos", "nl_axi_awuser", "nl_axi_awregion", "nl_axi_wuser", "nl_axi_buser",
        "nl_axi_arqos", "nl_axi_aruser", "nl_axi_arregion", "nl_axi_ruser"})
    REQUIRE(find_port(ir, name) == nullptr);
  REQUIRE(find_port(ir, "nl_axi_awlen")->width == 8);
  REQUIRE(find_port(ir, "nl_axi_awid")->width == 4);
  REQUIRE(find_port(ir, "nl_axi_wdata")->width == 64);
  REQUIRE(find_port(ir, "nl_axi_wstrb")->width == 8);
  // Weft faces carry the contract fields in travel order.
  const BurstProfile burst{4, 8};
  const auto request = burst_request_fields(64, burst, 0);
  const auto response = burst_response_fields(64, burst, 0);
  std::vector<std::string> wreq_ports, wrsp_ports, rreq_ports, rrsp_ports;
  for (const auto &port : ir.ports) {
    if (port.endpoint == "wreq" && port.signal != "ready" && port.signal != "valid")
      wreq_ports.push_back(port.signal);
    if (port.endpoint == "wrsp" && port.signal != "valid" && port.signal != "ready")
      wrsp_ports.push_back(port.signal);
    if (port.endpoint == "rreq" && port.signal != "ready" && port.signal != "valid")
      rreq_ports.push_back(port.signal);
    if (port.endpoint == "rrsp" && port.signal != "valid" && port.signal != "ready")
      rrsp_ports.push_back(port.signal);
  }
  std::vector<std::string> request_names, response_names;
  for (const auto &[field, width] : request)
    request_names.push_back(field);
  for (const auto &[field, width] : response)
    response_names.push_back(field);
  REQUIRE(wreq_ports == request_names);
  REQUIRE(rreq_ports == request_names);
  REQUIRE(wrsp_ports == response_names);
  REQUIRE(rrsp_ports == response_names);
  // Port widths follow the contract widths.
  for (const auto &[field, width] : request) {
    REQUIRE(find_port(ir, "nl_wreq_" + field)->width == width);
    REQUIRE(find_port(ir, "nl_rreq_" + field)->width == width);
  }
  for (const auto &[field, width] : response) {
    REQUIRE(find_port(ir, "nl_wrsp_" + field)->width == width);
    REQUIRE(find_port(ir, "nl_rrsp_" + field)->width == width);
  }
  // Internal observation bindings for the bench and the designated faults.
  for (const auto *key : {"wr.state",          "wr.remaining",      "wr.beat_addr", "wr.poisoned",
                          "wr.admitted",       "wr.span_cross",     "wr.budget",    "wr.span",
                          "wr.frag_first",     "wr.frag_last",      "wr.accept",    "wr.transfer",
                          "wr.wlast_expected", "wr.wlast_mismatch", "wr.addr_incr", "wr.addr_next",
                          "wr.addr_next_mode", "wr.wrap_turn",      "wr.wrap_base", "wr.wrap_mask",
                          "wr.exclusive_ok",   "wr.size_ok",        "wr.burst_ok",  "wr.wrap_ok",
                          "wr.fixed_ok",       "wr.incr_ok",        "wr.aw_fire",   "wr.wrsp_fire",
                          "wr.beat_step",      "rr.state",          "rr.remaining", "rr.admitted",
                          "rr.accept",         "rr.rsp_full",       "rr.rlast",     "rr.ar_fire",
                          "rr.emit_fire",      "rr.rsp_load",       "wr.refill"})
    REQUIRE(lowered.value().bindings.contains(key));
}

TEST_CASE("AXI4 initiator omits the ID face and the write face per profile", "[axi4-initiator]") {
  {
    auto lowered = lower_axi4_initiator(profile(32, 4, 0));
    REQUIRE(lowered);
    const auto &ir = lowered.value().ir;
    for (const auto *name : {"nl_axi_awid", "nl_axi_bid", "nl_axi_arid", "nl_axi_rid", "nl_wreq_id",
                             "nl_wrsp_id", "nl_rreq_id", "nl_rrsp_id"})
      REQUIRE(find_port(ir, name) == nullptr);
    REQUIRE(find_port(ir, "nl_axi_awlen")->width == 4);
    REQUIRE(find_port(ir, "nl_axi_wdata")->width == 32);
    REQUIRE(find_port(ir, "nl_axi_wstrb")->width == 4);
  }
  {
    auto lowered = lower_axi4_initiator(profile(32, 8, 4, true, false));
    REQUIRE(lowered);
    const auto &ir = lowered.value().ir;
    for (const auto *name : {"nl_axi_awvalid", "nl_axi_wvalid", "nl_axi_bvalid", "nl_axi_awready",
                             "nl_axi_wready", "nl_axi_bresp"})
      REQUIRE(find_port(ir, name) == nullptr);
    for (const auto &port : ir.ports) {
      REQUIRE(port.endpoint != "wreq");
      REQUIRE(port.endpoint != "wrsp");
    }
    REQUIRE(find_port(ir, "nl_axi_arvalid") != nullptr);
    REQUIRE(find_port(ir, "nl_rreq_valid") != nullptr);
  }
}

TEST_CASE("AXI4 initiator rejects out-of-domain parameters", "[axi4-initiator]") {
  for (unsigned data_bits : {8u, 16u, 2048u, 24u}) {
    auto result = lower_axi4_initiator(profile(data_bits));
    CAPTURE(data_bits);
    REQUIRE(!result);
    REQUIRE(has_diagnostic(result.diagnostics(), "NCL_AXI4_INITIATOR_DATA_WIDTH"));
  }
  for (unsigned len_bits : {0u, 3u, 9u, 16u}) {
    auto result = lower_axi4_initiator(profile(32, len_bits));
    CAPTURE(len_bits);
    REQUIRE(!result);
    REQUIRE(has_diagnostic(result.diagnostics(), "NCL_AXI4_INITIATOR_LEN_WIDTH"));
  }
  for (unsigned id_bits : {17u, 32u}) {
    auto result = lower_axi4_initiator(profile(32, 8, id_bits));
    CAPTURE(id_bits);
    REQUIRE(!result);
    REQUIRE(has_diagnostic(result.diagnostics(), "NCL_AXI4_INITIATOR_ID_WIDTH"));
  }
  for (unsigned address_bits : {0u, 49u}) {
    auto p = profile();
    p.address_bits = address_bits;
    auto result = lower_axi4_initiator(p);
    CAPTURE(address_bits);
    REQUIRE(!result);
    REQUIRE(has_diagnostic(result.diagnostics(), "NCL_AXI4_INITIATOR_ADDRESS_WIDTH"));
  }
  {
    // Write-only is rejected: only read-write and
    // read-only sockets are provided.
    auto result = lower_axi4_initiator(profile(32, 8, 4, false, true));
    REQUIRE(!result);
    REQUIRE(has_diagnostic(result.diagnostics(), "NCL_AXI4_INITIATOR_DIRECTION"));
  }
  {
    auto p = profile();
    p.name = "has space";
    auto result = lower_axi4_initiator(p);
    REQUIRE(!result);
    REQUIRE(has_diagnostic(result.diagnostics(), "NCL_AXI4_INITIATOR_NAME"));
  }
}

TEST_CASE("Burst packet contract field families", "[axi4-initiator]") {
  {
    const std::vector<std::pair<std::string, unsigned>> expected{
        {"address", 32}, {"write", 1}, {"protection", 3}, {"length", 8},
        {"size", 3},     {"burst", 2}, {"cache", 4},      {"id", 4},
        {"count", 6},    {"ends", 1},  {"wrap_end", 1},   {"error", 1},
        {"first", 1},    {"last", 1},  {"data", 32},      {"be", 4}};
    REQUIRE(burst_request_fields(32, {4, 8}, 0) == expected);
  }
  {
    const std::vector<std::pair<std::string, unsigned>> expected{
        {"address", 32}, {"result", 2}, {"id", 8},   {"source", 2}, {"count", 6},
        {"error", 1},    {"first", 1},  {"last", 1}, {"data", 64}};
    REQUIRE(burst_response_fields(64, {8, 4}, 2) == expected);
  }
  {
    // No id field and no source field when the widths are zero.
    const auto request = burst_request_fields(32, {0, 4}, 0);
    REQUIRE(request.size() == 15);
    REQUIRE(std::ranges::none_of(request, [](const auto &f) { return f.first == "id"; }));
    REQUIRE(std::ranges::none_of(request, [](const auto &f) { return f.first == "source"; }));
    const auto response = burst_response_fields(32, {0, 4}, 0);
    REQUIRE(response.size() == 7);
    REQUIRE(std::ranges::none_of(response, [](const auto &f) { return f.first == "id"; }));
  }
}

TEST_CASE("AXI4 ingress extends narrow ports into the declared transport", "[axi4-initiator]") {
  auto p = profile();
  p.address_bits = 17;
  p.transport_address_bits = 40;
  auto h = lower_axi4_initiator(p);
  REQUIRE(h);
  REQUIRE(find_port(h.value().ir, "nl_axi_awaddr"));
  CHECK(find_port(h.value().ir, "nl_axi_awaddr")->width == 17);
  REQUIRE(find_port(h.value().ir, "nl_wreq_address"));
  CHECK(find_port(h.value().ir, "nl_wreq_address")->width == 40);
  p.address_bits = 11;
  REQUIRE_FALSE(lower_axi4_initiator(p));
  p.address_bits = 17;
  p.transport_address_bits = 31;
  REQUIRE_FALSE(lower_axi4_initiator(p));
  p.transport_address_bits = 48;
  REQUIRE(lower_axi4_initiator(p));
  p.transport_address_bits = 49;
  REQUIRE_FALSE(lower_axi4_initiator(p));
}

TEST_CASE("Wide full AXI ingress does not widen Lite", "[axi4-initiator]") {
  auto p = profile(128);
  p.lite = true;
  REQUIRE_FALSE(lower_axi4_initiator(p));
}

TEST_CASE("Narrow APB faces retain a legal internal engine", "[axi4-initiator]") {
  for (auto protocol : {Protocol::Apb3, Protocol::Apb4})
    for (unsigned bits : {8U, 16U, 32U}) {
      auto p = profile(32, 8, 0);
      p.lite = true;
      p.apb = protocol;
      p.apb_data_bits = bits;
      auto lowered = lower_axi4_initiator(p);
      REQUIRE(lowered);
      const auto &h = lowered.value();
      REQUIRE(verify(h.ir));
      CHECK(find_port(h.ir, "nl_apb_pwdata")->width == bits);
      CHECK(find_port(h.ir, "nl_apb_prdata")->width == bits);
      CHECK(find_port(h.ir, "nl_wreq_data")->width == 32);
      CHECK(find_port(h.ir, "nl_rrsp_data")->width == 32);
      if (protocol == Protocol::Apb4)
        CHECK(find_port(h.ir, "nl_apb_pstrb")->width == bits / 8);
      else
        CHECK(find_port(h.ir, "nl_apb_pstrb") == nullptr);
      bound_states_zeroed(h);
      p.address_bits = 1;
      auto small_address = lower_axi4_initiator(p);
      REQUIRE(small_address);
      CHECK(verify(small_address.value().ir));
      p.address_bits = 32;
      for (unsigned invalid : {0U, 24U, 64U}) {
        p.apb_data_bits = invalid;
        CHECK_FALSE(lower_axi4_initiator(p));
      }
      p.apb_data_bits = bits;
      p.max_outstanding = 2;
      CHECK_FALSE(lower_axi4_initiator(p));
      p.max_outstanding = 1;
      p.read = false;
      CHECK_FALSE(lower_axi4_initiator(p));
    }
}

TEST_CASE("APB read extraction uses the accepted source word", "[axi4-initiator]") {
  for (unsigned bits : {8U, 16U}) {
    auto p = profile(32, 8, 0);
    p.lite = true;
    p.apb = Protocol::Apb4;
    p.apb_data_bits = bits;
    auto lowered = lower_axi4_initiator(p);
    REQUIRE(lowered);
    const auto &h = lowered.value();
    std::map<std::size_t, std::uint64_t> states, inputs;
    auto set = [&](const char *name, std::uint64_t value) {
      states[h.ir.values.at(h.bindings.at(name).index).state.index] = value;
    };
    for (std::size_t i = 0; i < h.ir.ports.size(); ++i)
      if (h.ir.ports[i].name == "nl_reset_n")
        inputs[i] = 1;
    const auto output = std::ranges::find_if(h.ir.drivers, [&](const auto &driver) {
      return h.ir.ports.at(driver.port.index).name == "nl_apb_prdata";
    });
    REQUIRE(output != h.ir.drivers.end());
    const auto paddr = [&](std::uint64_t value) {
      for (std::size_t i = 0; i < h.ir.ports.size(); ++i)
        if (h.ir.ports[i].name == "nl_apb_paddr")
          inputs[i] = value;
    };
    set("rr.rsp_data", 0xd3a75c19);
    for (unsigned lane = 0; lane < 4; lane += bits / 8) {
      const auto want = (0xd3a75c19U >> (lane * 8)) & ((1U << bits) - 1);
      // The answer: the manager still holds its PADDR.
      set("rr.state", 2);
      set("rr.rsp_full", 1);
      paddr(0x1000 + lane);
      CHECK(evaluate_cone(h.ir, output->value.index, states, inputs) == want);
      set("rr.rsp_error", 1);
      CHECK(evaluate_cone(h.ir, output->value.index, states, inputs) == 0);
      set("rr.rsp_error", 0);
      // Between answers the lane stays whatever the next PADDR says.
      set("rr.state", 0);
      set("rr.rsp_full", 0);
      set("rr.prdata_read", 1);
      set("rr.prdata_lane", lane);
      for (unsigned following = 0; following < 4; ++following) {
        paddr(0x2000 + following);
        CHECK(evaluate_cone(h.ir, output->value.index, states, inputs) == want);
      }
    }
  }
}

TEST_CASE("Explicit transport extends single-transfer source addresses", "[axi4-initiator]") {
  for (unsigned data : {8U, 16U, 32U, 64U}) {
    auto p = profile(data == 64 ? 64 : 32, 8, 0);
    p.lite = true;
    if (data != 64) {
      p.apb = Protocol::Apb4;
      p.apb_data_bits = data;
    }
    p.transport_address_bits = 40;
    const unsigned minimum = p.apb ? 1U : 2U;
    for (unsigned bits : {minimum, 11U}) {
      p.address_bits = bits;
      auto h = lower_axi4_initiator(p);
      REQUIRE(h);
      CHECK(verify(h.value().ir));
      CHECK(find_port(h.value().ir, p.apb ? "nl_apb_paddr" : "nl_axi_awaddr")->width == bits);
      CHECK(find_port(h.value().ir, "nl_wreq_address")->width == 40);
    }
    p.address_bits = minimum - 1;
    CHECK_FALSE(lower_axi4_initiator(p));
  }
}

TEST_CASE("Single-transfer admission windows preserve whole source words", "[axi4-initiator]") {
  auto p = profile(64, 8, 0);
  p.lite = true;
  p.admitted_windows = std::vector<AddressWindow>{{0x1100, 0x90}};
  REQUIRE(lower_axi4_initiator(p));
  p.admitted_windows->front().size = 4;
  CHECK_FALSE(lower_axi4_initiator(p));
  p.admitted_windows->front() = {0x1104, 8};
  CHECK_FALSE(lower_axi4_initiator(p));
  p = profile(32, 8, 0);
  p.lite = true;
  p.apb = Protocol::Apb4;
  p.apb_data_bits = 8;
  p.admitted_windows = std::vector<AddressWindow>{{3, 1}};
  REQUIRE(lower_axi4_initiator(p));
  p.apb.reset();
  p.lite = false;
  p.admitted_windows->front() = {0x1100, 0x90};
  CHECK_FALSE(lower_axi4_initiator(p));
}

TEST_CASE("AXI4 initiator preserves extended ID fields", "[axi4-initiator]") {
  for (unsigned bits : {9U, 16U}) {
    auto lowered = lower_axi4_initiator(profile(32, 8, bits));
    REQUIRE(lowered);
    REQUIRE(verify(lowered.value().ir));
    for (const auto &port : lowered.value().ir.ports)
      if (port.name.ends_with("awid") || port.name.ends_with("arid") ||
          port.name.ends_with("bid") || port.name.ends_with("rid"))
        CHECK(port.width == bits);
  }
}

// A locked INCR fails whole when the packet splitter would cut it, and the splitter cuts by the
// first of its windows holding the start (the most specific mapping): a window holding it later
// (an outer mapping) never decides, and a window the ingress does not check never fails it.
TEST_CASE("A locked burst is checked against the first splitter window holding its start",
          "[axi4-initiator][lock-windows]") {
  auto p = profile(32, 8, 2);
  p.lock_windows = {{{0x1000, 0x1000}, 4096, 4096, 4},
                    {{0x3000, 0x1000}, 4096, 4096, 4, false},
                    {{0x0, 0x10000}, 128, 256, 4}};
  auto lowered = lower_axi4_initiator(p);
  REQUIRE(lowered);
  const auto &n = lowered.value();
  auto state = [&](const std::string &key) {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  };
  auto lock_ok = [&](std::uint64_t addr, std::uint64_t len, std::uint64_t burst = 1,
                     std::uint64_t lock = 1) {
    return evaluate_cone(n.ir, n.bindings.at("rr.lock_ok").index,
                         {{state("rr.state"), 1},
                          {state("rr.desc.addr"), addr},
                          {state("rr.desc.len"), len},
                          {state("rr.desc.size"), 2},
                          {state("rr.desc.burst"), burst},
                          {state("rr.desc.lock"), lock}}) == 1U;
  };
  CHECK(lock_ok(0x1000, 63));       // 256 bytes inside the inner window's limits
  CHECK(lock_ok(0x10f0, 7));        // across the outer window's 256-byte boundary
  CHECK(lock_ok(0x3000, 63));       // a window not checked
  CHECK_FALSE(lock_ok(0x5000, 63)); // the outer window: over its 128-byte packet limit
  CHECK(lock_ok(0x5000, 31));       // 128 bytes from the aligned start
  CHECK_FALSE(lock_ok(0x50f0, 7));  // across its 256-byte boundary
  CHECK(lock_ok(0x5000, 63, 1, 0)); // not locked
  CHECK(lock_ok(0x5000, 63, 0));    // FIXED is never cut
  CHECK(lock_ok(0x20000, 255));     // outside every window
}

namespace {
// Cycle-accurate evaluator for lowered NodeHardware IR (ports <= 64 bits).
struct IrSim {
  const HardwareIR &ir;
  std::map<std::string, std::size_t> in_index;
  std::map<std::string, std::size_t> out_value;
  std::map<std::size_t, std::uint64_t> states;
  std::map<std::size_t, std::uint64_t> inputs;

  explicit IrSim(const HardwareIR &hardware) : ir(hardware) {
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
} // namespace

TEST_CASE("AXI5 atomic initiator ports and profile validation", "[axi4-initiator][axi5][atomic]") {
  for (unsigned data_bits : {32u, 64u, 128u, 256u, 512u, 1024u}) {
    for (unsigned outstanding : {1u, 4u}) {
      for (bool pipes : {false, true}) {
        auto p = profile(data_bits, 8, 4);
        p.axi5_ports.atomic = true;
        p.atomic = true;
        p.start_address = true;
        p.port_pipes = pipes;
        p.max_outstanding = outstanding;
        if (outstanding > 1) {
          p.destinations = {{0x1000, 0x1000}, {0x2000, 0x1000}};
          p.admitted_windows = std::vector<AddressWindow>{{0x1000, 0x1000}, {0x2000, 0x1000}};
          p.miss_window = AddressWindow{0x2000, 0x1000};
          p.miss_destination = 1;
        } else {
          p.admitted_windows = std::vector<AddressWindow>{{0x1000, 0x1000}, {0x2000, 0x1000}};
          p.local_decode_miss = true;
        }
        p.atomic_windows = {{{0x1000, 0x1000}, 32, 4096, 0}};
        auto lowered = lower_axi4_initiator(p);
        REQUIRE(lowered);
        REQUIRE(verify(lowered.value().ir));
        bound_states_zeroed(lowered.value());
        const auto *awatop = find_port(lowered.value().ir, "nl_axi_awatop");
        REQUIRE(awatop != nullptr);
        CHECK(awatop->width == atomic_code_bits);
        const auto *wreq_atomic = find_port(lowered.value().ir, "nl_wreq_atomic");
        REQUIRE(wreq_atomic != nullptr);
        CHECK(wreq_atomic->width == atomic_code_bits);
        CHECK(find_port(lowered.value().ir, "nl_rreq_atomic") != nullptr);
        const auto *pair_tag = find_port(lowered.value().ir, "nl_wreq_pair_tag");
        if (outstanding > 1) {
          REQUIRE(pair_tag != nullptr);
          CHECK(pair_tag->width == 2);
        } else {
          CHECK(pair_tag == nullptr);
        }
      }
    }
  }
  // Reject atomic ports on read-only or Lite faces, and invalid pair_tag_bits.
  auto bad = profile(32, 8, 4, true, false);
  bad.axi5_ports.atomic = true;
  auto res = lower_axi4_initiator(bad);
  CHECK_FALSE(res);
  CHECK(has_diagnostic(res.diagnostics(), "NCL_AXI4_INITIATOR_AXI5"));

  auto bad_tag = profile(32, 8, 4);
  bad_tag.pair_tag_bits = 2;
  res = lower_axi4_initiator(bad_tag);
  CHECK_FALSE(res);
  CHECK(has_diagnostic(res.diagnostics(), "NCL_AXI4_INITIATOR_CAPACITY"));
}

TEST_CASE("AXI5 atomic decode, legality, windows and own code", "[axi4-initiator][axi5][atomic]") {
  auto p = profile(32, 8, 4);
  p.axi5_ports.atomic = true;
  p.axi5_ports.domain = true;
  p.axi5_ports.write_snoop = true;
  p.atomic = true;
  p.start_address = true;
  p.admitted_windows = std::vector<AddressWindow>{{0x1000, 0x1000}, {0x2000, 0x1000}};
  p.miss_window = AddressWindow{0x2000, 0x1000};
  // Window at 0x1000 allows up to 16 bytes (so 32B Compare fails pair limit); 0x2000 is atomic:
  // none.
  p.atomic_windows = {{{0x1000, 0x1000}, 16, 4096, 0}};
  auto lowered = lower_axi4_initiator(p);
  REQUIRE(lowered);
  const auto &n = lowered.value();
  auto state = [&](const std::string &key) {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  };
  auto eval = [&](const std::string &binding, std::uint64_t addr, std::uint64_t len,
                  std::uint64_t size, std::uint64_t burst, std::uint64_t atop,
                  std::uint64_t lock = 0, std::uint64_t coherent = 1) {
    return evaluate_cone(n.ir, n.bindings.at(binding).index,
                         {{state("wr.state"), 1},
                          {state("wr.desc.addr"), addr},
                          {state("wr.desc.len"), len},
                          {state("wr.desc.size"), size},
                          {state("wr.desc.burst"), burst},
                          {state("wr.desc.lock"), lock},
                          {state("wr.desc.coherent"), coherent},
                          {state("wr.desc.atop"), atop}});
  };

  // Exhaustively check all 64 AWATOP values against atomic.hpp.
  for (unsigned atop = 0; atop < 64; ++atop) {
    const auto cls = awatop_class(atop);
    const auto legal = eval("wr.atomic_legal", 0x1000, 0, 2, 1, atop);
    const auto ret = eval("wr.atomic_ret", 0x1000, 0, 2, 1, atop);
    const auto code = eval("wr.atomic_code", 0x1000, 0, 2, 1, atop);
    CHECK(ret == (awatop_returns_data(atop) ? 1U : 0U));
    if (cls == AwatopClass::None) {
      CHECK(eval("wr.atomic_is", 0x1000, 0, 2, 1, atop) == 0U);
      CHECK(code == 0U);
    } else if (cls == AwatopClass::Reserved) {
      CHECK(legal == 0U);
      CHECK(ret == 0U);
      CHECK(code == 0U);
    } else {
      CHECK(legal == 1U);
      CHECK(code == awatop_to_code(atop, false).value());
    }
  }

  // Upper-half Compare: WRAP with len=0 and unaligned AWADDR (4B container at 0x1000,
  // AWADDR=0x1002).
  CHECK(eval("wr.admitted", 0x1002, 0, 2, 2, 0x31) == 1U);
  CHECK(eval("wr.atomic_base", 0x1002, 0, 2, 2, 0x31) == 0x1000U);
  CHECK(eval("wr.atomic_code", 0x1002, 0, 2, 2, 0x31) == awatop_to_code(0x31, true).value());
  // Upper-half Compare with INCR is illegal; lower-half Compare with WRAP is illegal.
  CHECK(eval("wr.atomic_legal", 0x1002, 0, 2, 1, 0x31) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 0, 2, 2, 0x31) == 0U);
  // Multi-beat upper-half Compare (16B container: 4 beats of 4B on 32b bus, AWADDR=0x1008, WRAP).
  CHECK(eval("wr.admitted", 0x1008, 3, 2, 2, 0x31) == 1U);
  CHECK(eval("wr.atomic_base", 0x1008, 3, 2, 2, 0x31) == 0x1000U);
  // 32B Compare (8 beats of 4B) is protocol-legal but exceeds the 16B atomic window limit.
  CHECK(eval("wr.atomic_legal", 0x1000, 7, 2, 1, 0x31) == 1U);
  CHECK(eval("wr.admitted", 0x1000, 7, 2, 1, 0x31) == 0U);
  CHECK(eval("wr.local_miss", 0x1000, 7, 2, 1, 0x31) == 0U);
  // Illegal shapes: lock=1, snoop!=0 (coherent=0), FIXED, WRAP on Load, narrow multi-beat,
  // 1B Compare, 16B Load, unaligned 4B Store.
  CHECK(eval("wr.atomic_legal", 0x1000, 0, 2, 1, 0x20, 1) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 0, 2, 1, 0x20, 0, 0) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 0, 2, 0, 0x20) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 0, 2, 2, 0x20) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 1, 1, 1, 0x20) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 0, 0, 1, 0x31) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1000, 3, 2, 1, 0x20) == 0U);
  CHECK(eval("wr.atomic_legal", 0x1002, 0, 2, 1, 0x10) == 0U);
  // Target atomic: none (0x2000 mapped in admitted_windows, absent from atomic_windows) -> SLVERR.
  CHECK(eval("wr.admitted", 0x2000, 0, 2, 1, 0x30) == 0U);
  CHECK(eval("wr.local_miss", 0x2000, 0, 2, 1, 0x30) == 0U);
  // Decode miss (0x3000 unmapped) -> local DECERR even though miss_window is set.
  CHECK(eval("wr.admitted", 0x3000, 0, 2, 1, 0x20) == 0U);
  CHECK(eval("wr.missing", 0x3000, 0, 2, 1, 0x20) == 0U);
  CHECK(eval("wr.local_miss", 0x3000, 0, 2, 1, 0x20) == 1U);
}

namespace {

struct AtomicWReqBeat {
  std::uint64_t addr, start_addr, burst, len, size, atomic, pair_tag, tag, id, data, be, first,
      last;
};
struct AtomicBResp {
  std::uint64_t id, resp;
};
struct AtomicRBeat {
  std::uint64_t id, data, resp, last;
};

struct AtomicInitiatorHarness {
  IrSim sim;
  unsigned outstanding;
  std::vector<AtomicWReqBeat> wreqs;
  std::vector<AtomicBResp> bs;
  std::vector<AtomicRBeat> rs;

  AtomicInitiatorHarness(const HardwareIR &ir, unsigned max_outstanding)
      : sim(ir), outstanding(max_outstanding) {
    sim.set("nl_wreq_ready", 1);
    sim.set("nl_rreq_ready", 1);
    sim.set("nl_axi_bready", 1);
    sim.set("nl_axi_rready", 1);
  }

  void clear() {
    wreqs.clear();
    bs.clear();
    rs.clear();
  }

  void step() {
    if (sim.get("nl_wreq_valid") && sim.inputs.at(sim.in_index.at("nl_wreq_ready"))) {
      wreqs.push_back({sim.get("nl_wreq_address"), sim.get("nl_wreq_start_address"),
                       sim.get("nl_wreq_burst"), sim.get("nl_wreq_length"), sim.get("nl_wreq_size"),
                       sim.get("nl_wreq_atomic"), outstanding > 1 ? sim.get("nl_wreq_pair_tag") : 0,
                       outstanding > 1 ? sim.get("nl_wreq_tag") : 0, sim.get("nl_wreq_id"),
                       sim.get("nl_wreq_data"), sim.get("nl_wreq_be"), sim.get("nl_wreq_first"),
                       sim.get("nl_wreq_last")});
    }
    if (sim.get("nl_axi_bvalid") && sim.inputs.at(sim.in_index.at("nl_axi_bready")))
      bs.push_back({sim.get("nl_axi_bid"), sim.get("nl_axi_bresp")});
    if (sim.get("nl_axi_rvalid") && sim.inputs.at(sim.in_index.at("nl_axi_rready")))
      rs.push_back({sim.get("nl_axi_rid"), sim.get("nl_axi_rdata"), sim.get("nl_axi_rresp"),
                    sim.get("nl_axi_rlast")});
    sim.tick();
  }

  void send_aw_w(std::uint64_t id, std::uint64_t addr, std::uint64_t len, std::uint64_t size,
                 std::uint64_t burst, std::uint64_t atop, const std::vector<std::uint64_t> &beats) {
    sim.set("nl_axi_awid", id);
    sim.set("nl_axi_awaddr", addr);
    sim.set("nl_axi_awlen", len);
    sim.set("nl_axi_awsize", size);
    sim.set("nl_axi_awburst", burst);
    sim.set("nl_axi_awlock", 0);
    sim.set("nl_axi_awcache", 0);
    sim.set("nl_axi_awprot", 0);
    sim.set("nl_axi_awatop", atop);
    sim.set("nl_axi_awvalid", 1);
    std::size_t w_idx = 0;
    bool aw_done = false;
    for (int cyc = 0; cyc < 40 && (!aw_done || w_idx < beats.size()); ++cyc) {
      if (w_idx < beats.size()) {
        sim.set("nl_axi_wvalid", 1);
        sim.set("nl_axi_wdata", beats[w_idx]);
        sim.set("nl_axi_wstrb", 0xF);
        sim.set("nl_axi_wlast", w_idx + 1 == beats.size() ? 1 : 0);
      } else {
        sim.set("nl_axi_wvalid", 0);
      }
      const bool aw_h = !aw_done && sim.get("nl_axi_awready");
      const bool w_h = w_idx < beats.size() && sim.get("nl_axi_wready");
      step();
      if (aw_h) {
        aw_done = true;
        sim.set("nl_axi_awvalid", 0);
      }
      if (w_h)
        ++w_idx;
    }
    sim.set("nl_axi_awvalid", 0);
    sim.set("nl_axi_wvalid", 0);
    REQUIRE(aw_done);
    REQUIRE(w_idx == beats.size());
  }

  void send_wrsp(std::uint64_t addr, std::uint64_t id, std::uint64_t tag) {
    sim.set("nl_wrsp_valid", 1);
    sim.set("nl_wrsp_address", addr);
    sim.set("nl_wrsp_result", 0);
    sim.set("nl_wrsp_id", id);
    if (outstanding > 1)
      sim.set("nl_wrsp_tag", tag);
    sim.set("nl_wrsp_count", 4);
    sim.set("nl_wrsp_error", 0);
    sim.set("nl_wrsp_first", 1);
    sim.set("nl_wrsp_last", 1);
    for (int cyc = 0; cyc < 10; ++cyc) {
      const bool taken = sim.get("nl_wrsp_ready") != 0;
      step();
      if (taken)
        break;
    }
    sim.set("nl_wrsp_valid", 0);
  }

  void send_rrsp(std::uint64_t addr, std::uint64_t id, std::uint64_t tag, std::uint64_t data,
                 std::uint64_t first, std::uint64_t last) {
    sim.set("nl_rrsp_valid", 1);
    sim.set("nl_rrsp_address", addr);
    sim.set("nl_rrsp_result", 0);
    sim.set("nl_rrsp_id", id);
    if (outstanding > 1)
      sim.set("nl_rrsp_tag", tag);
    sim.set("nl_rrsp_count", 4);
    sim.set("nl_rrsp_error", 0);
    sim.set("nl_rrsp_first", first);
    sim.set("nl_rrsp_last", last);
    sim.set("nl_rrsp_data", data);
    for (int cyc = 0; cyc < 10; ++cyc) {
      const bool taken = sim.get("nl_rrsp_ready") != 0;
      step();
      if (taken)
        break;
    }
    sim.set("nl_rrsp_valid", 0);
  }
};

} // namespace

TEST_CASE("AXI5 atomic initiator issues container images, pair tags and local answers",
          "[axi4-initiator][axi5][atomic]") {
  for (unsigned outstanding : {1u, 4u}) {
    for (bool pipes : {false, true}) {
      auto p = profile(32, 8, 4);
      p.axi5_ports.atomic = true;
      p.atomic = true;
      p.start_address = true;
      p.port_pipes = pipes;
      p.max_outstanding = outstanding;
      p.admitted_windows = std::vector<AddressWindow>{{0x1000, 0x1000}, {0x2000, 0x1000}};
      if (outstanding > 1) {
        p.destinations = {{0x1000, 0x1000}, {0x2000, 0x1000}};
        p.miss_window = AddressWindow{0x2000, 0x1000};
        p.miss_destination = 1;
      } else {
        p.local_decode_miss = true;
      }
      p.atomic_windows = {{{0x1000, 0x1000}, 32, 4096, 0}};
      auto lowered = lower_axi4_initiator(p);
      REQUIRE(lowered);
      AtomicInitiatorHarness h(lowered.value().ir, outstanding);

      // 1. Multi-beat upper-half Compare (16B container at 0x1000, AWADDR=0x1008, WRAP, 4 beats).
      const std::vector<std::uint64_t> cmp_beats = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
      h.clear();
      h.send_aw_w(5, 0x1008, 3, 2, 2, 0x31, cmp_beats);
      REQUIRE(h.wreqs.size() == 4);
      for (std::size_t k = 0; k < 4; ++k) {
        CHECK(h.wreqs[k].addr == 0x1000 + 4 * k);
        CHECK(h.wreqs[k].start_addr == 0x1000);
        CHECK(h.wreqs[k].burst == 1);
        CHECK(h.wreqs[k].len == 3);
        CHECK(h.wreqs[k].size == 2);
        CHECK(h.wreqs[k].id == 5);
        CHECK(h.wreqs[k].data == cmp_beats[k]);
        CHECK(h.wreqs[k].be == 0xF);
        CHECK(h.wreqs[k].atomic == awatop_to_code(0x31, true).value());
        CHECK(h.wreqs[k].pair_tag == h.wreqs[0].pair_tag);
        CHECK(h.wreqs[k].first == (k == 0 ? 1U : 0U));
        CHECK(h.wreqs[k].last == (k == 3 ? 1U : 0U));
      }
      if (outstanding > 1)
        CHECK(h.wreqs[0].pair_tag == outstanding - 1);
      // Deliver R (2 beats) BEFORE B!
      h.send_rrsp(0x1008, 5, h.wreqs[0].pair_tag, 0xAABBCCDD, 1, 0);
      h.send_rrsp(0x100C, 5, h.wreqs[0].pair_tag, 0x55667788, 0, 1);
      // Now deliver B!
      h.send_wrsp(0x1000, 5, h.wreqs[0].tag);
      for (int cyc = 0; cyc < 5; ++cyc)
        h.step();
      REQUIRE(h.rs.size() == 2);
      CHECK(h.rs[0].id == 5);
      CHECK(h.rs[0].data == 0xAABBCCDD);
      CHECK(h.rs[0].resp == 0);
      CHECK(h.rs[0].last == 0);
      CHECK(h.rs[1].id == 5);
      CHECK(h.rs[1].data == 0x55667788);
      CHECK(h.rs[1].resp == 0);
      CHECK(h.rs[1].last == 1);
      REQUIRE(h.bs.size() == 1);
      CHECK(h.bs[0].id == 5);
      CHECK(h.bs[0].resp == 0);

      // 2. Reserved AWATOP (0x35, 2 beats): SLVERR on B only, 0 R beats, 0 wreq.
      h.clear();
      h.send_aw_w(6, 0x1000, 1, 2, 1, 0x35, {0x1, 0x2});
      for (int cyc = 0; cyc < 8; ++cyc)
        h.step();
      CHECK(h.wreqs.empty());
      REQUIRE(h.bs.size() == 1);
      CHECK(h.bs[0].id == 6);
      CHECK(h.bs[0].resp == 2);
      CHECK(h.rs.empty());

      // 3. Illegal multi-beat Compare (AWLEN=3, bad alignment): B=SLVERR and 2 R beats=SLVERR,
      //    verified under RREADY=0 backpressure (AXI A3.2.1 stability).
      h.clear();
      h.sim.set("nl_axi_rready", 0);
      h.send_aw_w(7, 0x1002, 3, 2, 1, 0x31, {1, 2, 3, 4});
      // Hold RREADY=0 for 3 cycles and verify RVALID stays asserted with stable fields.
      bool saw_rvalid = false;
      for (int cyc = 0; cyc < 4; ++cyc) {
        if (h.sim.get("nl_axi_rvalid")) {
          saw_rvalid = true;
          CHECK(h.sim.get("nl_axi_rid") == 7);
          CHECK(h.sim.get("nl_axi_rdata") == 0);
          CHECK(h.sim.get("nl_axi_rresp") == 2);
          CHECK(h.sim.get("nl_axi_rlast") == 0);
        }
        h.step();
      }
      CHECK(saw_rvalid);
      h.sim.set("nl_axi_rready", 1);
      for (int cyc = 0; cyc < 8; ++cyc)
        h.step();
      CHECK(h.wreqs.empty());
      REQUIRE(h.bs.size() == 1);
      CHECK(h.bs[0].id == 7);
      CHECK(h.bs[0].resp == 2);
      REQUIRE(h.rs.size() == 2);
      CHECK(h.rs[0].id == 7);
      CHECK(h.rs[0].resp == 2);
      CHECK(h.rs[0].last == 0);
      CHECK(h.rs[1].id == 7);
      CHECK(h.rs[1].resp == 2);
      CHECK(h.rs[1].last == 1);

      // 4. Legal decode miss (0x3000, AtomicLoad 2 beats): B=DECERR and 2 R beats=DECERR.
      h.clear();
      h.send_aw_w(8, 0x3000, 1, 2, 1, 0x20, {0xAA, 0xBB});
      for (int cyc = 0; cyc < 8; ++cyc)
        h.step();
      CHECK(h.wreqs.empty());
      REQUIRE(h.bs.size() == 1);
      CHECK(h.bs[0].id == 8);
      CHECK(h.bs[0].resp == 3);
      REQUIRE(h.rs.size() == 2);
      CHECK(h.rs[0].id == 8);
      CHECK(h.rs[0].resp == 3);
      CHECK(h.rs[0].last == 0);
      CHECK(h.rs[1].id == 8);
      CHECK(h.rs[1].resp == 3);
      CHECK(h.rs[1].last == 1);

      // 5. Target atomic: none (0x2000, AtomicSwap 1 beat): B=SLVERR and 1 R beat=SLVERR.
      h.clear();
      h.send_aw_w(9, 0x2000, 0, 2, 1, 0x30, {0xCC});
      for (int cyc = 0; cyc < 8; ++cyc)
        h.step();
      CHECK(h.wreqs.empty());
      REQUIRE(h.bs.size() == 1);
      CHECK(h.bs[0].id == 9);
      CHECK(h.bs[0].resp == 2);
      REQUIRE(h.rs.size() == 1);
      CHECK(h.rs[0].id == 9);
      CHECK(h.rs[0].resp == 2);
      CHECK(h.rs[0].last == 1);

      // 6. AtomicStore (0x10, 4B single beat): no read slot allocated, pair_tag 0, B only.
      h.clear();
      h.send_aw_w(10, 0x1004, 0, 2, 1, 0x10, {0x12345678});
      REQUIRE(h.wreqs.size() == 1);
      CHECK(h.wreqs[0].addr == 0x1004);
      CHECK(h.wreqs[0].atomic == awatop_to_code(0x10, false).value());
      CHECK(h.wreqs[0].pair_tag == 0);
      h.send_wrsp(0x1004, 10, h.wreqs[0].tag);
      for (int cyc = 0; cyc < 5; ++cyc)
        h.step();
      REQUIRE(h.bs.size() == 1);
      CHECK(h.bs[0].id == 10);
      CHECK(h.bs[0].resp == 0);
      CHECK(h.rs.empty());

      // 7. Concurrent AR + AtomicLoad (multi-outstanding, B before R): disjoint read slots.
      if (outstanding > 1) {
        h.clear();
        // Issue one ordinary read (ID 1) first so read slot 0 is occupied.
        h.sim.set("nl_axi_arid", 1);
        h.sim.set("nl_axi_araddr", 0x1040);
        h.sim.set("nl_axi_arlen", 0);
        h.sim.set("nl_axi_arsize", 2);
        h.sim.set("nl_axi_arburst", 1);
        h.sim.set("nl_axi_arvalid", 1);
        if (pipes)
          h.sim.set("nl_hint_read_taken", 1);
        std::uint64_t ar_tag = 0;
        bool ar_sent = false;
        for (int cyc = 0; cyc < 10; ++cyc) {
          if (h.sim.get("nl_rreq_valid")) {
            ar_tag = h.sim.get("nl_rreq_tag");
            ar_sent = true;
          }
          const bool ar_h = h.sim.get("nl_axi_arready") != 0;
          h.step();
          if (ar_h) {
            h.sim.set("nl_axi_arvalid", 0);
            break;
          }
        }
        h.sim.set("nl_axi_arvalid", 0);
        if (pipes)
          h.sim.set("nl_hint_read_taken", 0);
        REQUIRE(ar_sent);
        // Issue AtomicLoad ADD 8B (2 beats, ID 11): takes highest free read slot (distinct).
        h.send_aw_w(11, 0x1010, 1, 2, 1, 0x20, {0x00000001, 0x00000002});
        REQUIRE(h.wreqs.size() == 2);
        CHECK(h.wreqs[0].pair_tag != ar_tag);
        // Deliver B of AtomicLoad first.
        h.send_wrsp(0x1010, 11, h.wreqs[0].tag);
        // Deliver R of the ordinary read (slot ar_tag), then 2 R beats of AtomicLoad (pair_tag).
        h.send_rrsp(0x1010, 1, ar_tag, 0xCAFEBABE, 1, 1);
        h.send_rrsp(0x1010, 11, h.wreqs[0].pair_tag, 0xDEAD0001, 1, 0);
        h.send_rrsp(0x1010, 11, h.wreqs[0].pair_tag, 0xDEAD0002, 0, 1);
        for (int cyc = 0; cyc < 5; ++cyc)
          h.step();
        REQUIRE(h.bs.size() == 1);
        CHECK(h.bs[0].id == 11);
        CHECK(h.bs[0].resp == 0);
        REQUIRE(h.rs.size() == 3);
        CHECK(h.rs[0].id == 1);
        CHECK(h.rs[0].data == 0xCAFEBABE);
        CHECK(h.rs[0].last == 1);
        CHECK(h.rs[1].id == 11);
        CHECK(h.rs[1].data == 0xDEAD0001);
        CHECK(h.rs[1].last == 0);
        CHECK(h.rs[2].id == 11);
        CHECK(h.rs[2].data == 0xDEAD0002);
        CHECK(h.rs[2].last == 1);
      }
    }
  }
}
