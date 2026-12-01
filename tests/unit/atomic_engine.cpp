#include "core/atomic_engine.hpp"
#include "core/atomic.hpp"
#include "core/axi4_outlet.hpp"
#include "core/ir_cone.hpp"
#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace nocloom::detail;
using nocloom::AtomicAccess;
using nocloom::ExclusiveAccess;

namespace {

struct EngineIrSim {
  const HardwareIR &ir;
  std::map<std::string, std::size_t> in_index;
  std::map<std::string, std::size_t> out_value;
  std::map<std::size_t, std::uint64_t> states;
  std::map<std::size_t, std::uint64_t> inputs;

  explicit EngineIrSim(const HardwareIR &hardware) : ir(hardware) {
    for (std::size_t i = 0; i < ir.ports.size(); ++i)
      if (ir.ports[i].input) {
        in_index[ir.ports[i].name] = i;
        inputs[i] = 0;
      }
    for (const auto &d : ir.drivers)
      out_value[ir.ports.at(d.port.index).name] = d.value.index;
    for (std::size_t i = 0; i < ir.states.size(); ++i)
      states[i] = ir.states[i].reset ? ir.states[i].reset->value : 0;
    if (in_index.contains("nl_reset_n"))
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

std::uint64_t mask_bytes(unsigned n) {
  return n >= 8 ? ~std::uint64_t{0} : (std::uint64_t{1} << (n * 8)) - 1;
}

std::uint64_t ref_bswap(std::uint64_t v, unsigned nbytes) {
  std::uint64_t out = 0;
  for (unsigned i = 0; i < nbytes; ++i)
    out |= ((v >> (8 * i)) & 0xFFULL) << (8 * (nbytes - 1 - i));
  return out;
}

std::int64_t ref_sext(std::uint64_t v, unsigned nbytes) {
  const unsigned shift = 64 - nbytes * 8;
  return static_cast<std::int64_t>(v << shift) >> shift;
}

// Independent specification model of IHI 0022 Table A6.6.
std::uint64_t ref_alu(AtomicOp op, bool be, unsigned nbytes, std::uint64_t old_v,
                      std::uint64_t arg_v) {
  const auto m = mask_bytes(nbytes);
  old_v &= m;
  arg_v &= m;
  if (op == AtomicOp::Clr)
    return (old_v & ~arg_v) & m;
  if (op == AtomicOp::Eor)
    return (old_v ^ arg_v) & m;
  if (op == AtomicOp::Set)
    return (old_v | arg_v) & m;
  if (op == AtomicOp::Swap)
    return arg_v;
  const auto a = be ? ref_bswap(old_v, nbytes) : old_v;
  const auto b = be ? ref_bswap(arg_v, nbytes) : arg_v;
  std::uint64_t res = 0;
  switch (op) {
  case AtomicOp::Add:
    res = (a + b) & m;
    break;
  case AtomicOp::Smax:
    res = ref_sext(a, nbytes) >= ref_sext(b, nbytes) ? a : b;
    break;
  case AtomicOp::Smin:
    res = ref_sext(a, nbytes) <= ref_sext(b, nbytes) ? a : b;
    break;
  case AtomicOp::Umax:
    res = a >= b ? a : b;
    break;
  case AtomicOp::Umin:
    res = a <= b ? a : b;
    break;
  default:
    break;
  }
  return be ? ref_bswap(res, nbytes) : res;
}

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

Axi4OutletProfile engine_profile(unsigned data_bits, unsigned max_outstanding, bool interleave) {
  Axi4OutletProfile p;
  p.name = "unit_eng";
  p.data_bits = data_bits;
  p.id_bits = 4;
  p.packet_len_bits = 8;
  p.source_bits = 2;
  p.tag_bits = 3;
  p.atomic = true;
  p.pair_tag_bits = 3;
  p.atomic_target = AtomicAccess::Network;
  p.max_outstanding = max_outstanding;
  p.interleave = interleave;
  p.id_sources = {0, 1};
  p.id_key.index_bits = 1;
  p.id_key.sources = {{{0}, {}}, {{1}, {}}};
  return p;
}

struct EngWrsp {
  std::uint64_t source = 0, id = 0, tag = 0, result = 0, exclusive = 0;
};
struct EngRrsp {
  std::uint64_t source = 0, id = 0, tag = 0, addr = 0, count = 0, data = 0, first = 0, last = 0,
                result = 0, exclusive = 0;
};

struct AxiRamTarget {
  EngineIrSim sim;
  unsigned data_bytes;
  std::map<std::uint64_t, std::uint8_t> mem;
  std::vector<EngWrsp> wrsps;
  std::vector<EngRrsp> rrsps;
  unsigned aw_count = 0, ar_count = 0;
  std::uint64_t last_wstrb = 0;

  // Target queues for manual or automatic response control.
  struct PendingW {
    std::uint64_t id = 0, addr = 0, len = 0, size = 0;
    unsigned beat = 0;
  };
  struct PendingR {
    std::uint64_t id = 0, addr = 0, len = 0, size = 0;
    unsigned beat = 0;
  };
  std::vector<PendingW> active_w;
  std::vector<std::uint64_t> ready_b_ids;
  std::vector<PendingR> active_r;
  bool auto_b = true;
  bool auto_r = true;
  bool check_joined_mutex = false;
  std::uint64_t force_rresp = 0;
  std::uint64_t force_bresp = 0;

  AxiRamTarget(const HardwareIR &ir, unsigned bits, bool joined = false)
      : sim(ir), data_bytes(bits / 8), check_joined_mutex(joined) {
    sim.set("nl_axi_awready", 1);
    sim.set("nl_axi_wready", 1);
    sim.set("nl_axi_arready", 1);
    sim.set("nl_wrsp_ready", 1);
    sim.set("nl_rrsp_ready", 1);
  }

  void write_mem(std::uint64_t addr, const std::vector<std::uint8_t> &bytes) {
    for (std::size_t i = 0; i < bytes.size(); ++i)
      mem[addr + i] = bytes[i];
  }
  std::vector<std::uint8_t> read_mem(std::uint64_t addr, std::size_t n) const {
    std::vector<std::uint8_t> out(n, 0);
    for (std::size_t i = 0; i < n; ++i)
      if (const auto it = mem.find(addr + i); it != mem.end())
        out[i] = it->second;
    return out;
  }

  void step() {
    // Offer B and R before sampling handshakes.
    const bool offer_b = auto_b && !ready_b_ids.empty();
    sim.set("nl_axi_bvalid", offer_b ? 1 : 0);
    if (offer_b) {
      if (sim.has_in("nl_axi_bid"))
        sim.set("nl_axi_bid", ready_b_ids.front());
      sim.set("nl_axi_bresp", force_bresp);
    }
    const bool offer_r = auto_r && !active_r.empty();
    sim.set("nl_axi_rvalid", offer_r ? 1 : 0);
    if (offer_r) {
      const auto &r = active_r.front();
      if (sim.has_in("nl_axi_rid"))
        sim.set("nl_axi_rid", r.id);
      const std::uint64_t beat_addr = r.addr + r.beat * (std::uint64_t{1} << r.size);
      const std::uint64_t word_base = beat_addr & ~std::uint64_t{data_bytes - 1};
      std::uint64_t word = 0;
      for (unsigned b = 0; b < data_bytes; ++b)
        if (const auto it = mem.find(word_base + b); it != mem.end())
          word |= std::uint64_t{it->second} << (8 * b);
      sim.set("nl_axi_rdata", word);
      sim.set("nl_axi_rresp", force_rresp);
      sim.set("nl_axi_rlast", r.beat == r.len ? 1 : 0);
    }

    // Observe outputs on this cycle.
    if (check_joined_mutex)
      CHECK_FALSE((sim.get("nl_wrsp_valid") && sim.get("nl_rrsp_valid")));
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
    if (sim.get("nl_axi_awvalid") && sim.inputs.at(sim.in_index.at("nl_axi_awready"))) {
      ++aw_count;
      active_w.push_back({sim.has_out("nl_axi_awid") ? sim.get("nl_axi_awid") : 0,
                          sim.get("nl_axi_awaddr"), sim.get("nl_axi_awlen"),
                          sim.get("nl_axi_awsize")});
    }
    if (sim.get("nl_axi_wvalid") && sim.inputs.at(sim.in_index.at("nl_axi_wready"))) {
      REQUIRE_FALSE(active_w.empty());
      auto &w = active_w.front();
      const std::uint64_t beat_addr = w.addr + w.beat * (std::uint64_t{1} << w.size);
      const std::uint64_t word_base = beat_addr & ~std::uint64_t{data_bytes - 1};
      const std::uint64_t data = sim.get("nl_axi_wdata");
      const std::uint64_t strb = sim.get("nl_axi_wstrb");
      last_wstrb = strb;
      for (unsigned b = 0; b < data_bytes; ++b)
        if ((strb >> b) & 1U)
          mem[word_base + b] = static_cast<std::uint8_t>((data >> (8 * b)) & 0xFFU);
      ++w.beat;
      if (sim.get("nl_axi_wlast")) {
        CHECK(w.beat == w.len + 1);
        ready_b_ids.push_back(w.id);
        active_w.erase(active_w.begin());
      }
    }
    if (sim.get("nl_axi_arvalid") && sim.inputs.at(sim.in_index.at("nl_axi_arready"))) {
      ++ar_count;
      active_r.push_back({sim.has_out("nl_axi_arid") ? sim.get("nl_axi_arid") : 0,
                          sim.get("nl_axi_araddr"), sim.get("nl_axi_arlen"),
                          sim.get("nl_axi_arsize")});
    }
    if (offer_b && sim.get("nl_axi_bready"))
      ready_b_ids.erase(ready_b_ids.begin());
    if (offer_r && sim.get("nl_axi_rready")) {
      auto &r = active_r.front();
      if (r.beat == r.len)
        active_r.erase(active_r.begin());
      else
        ++r.beat;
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
      // Atomic operations executed by the engine use Normal Non-cacheable memory.
      sim.set("nl_wreq_cache", atomic ? 2 : 0);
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
      for (int cyc = 0; cyc < 50; ++cyc) {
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
    for (int cyc = 0; cyc < 50; ++cyc) {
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
};

} // namespace

TEST_CASE("Atomic engine ALU matches IHI 0022 Table A6.6 across ops, sizes and endianness",
          "[atomic-engine]") {
  const auto mod = lower_atomic_alu_module();
  REQUIRE(mod);
  REQUIRE(verify(mod.value().ir));
  EngineIrSim sim(mod.value().ir);

  const std::vector<AtomicOp> alu_ops = {AtomicOp::Add,  AtomicOp::Clr,  AtomicOp::Eor,
                                         AtomicOp::Set,  AtomicOp::Smax, AtomicOp::Smin,
                                         AtomicOp::Umax, AtomicOp::Umin, AtomicOp::Swap};
  const std::vector<std::pair<std::uint64_t, std::uint64_t>> pairs = {
      {0x0000000000000000ULL, 0x0000000000000001ULL},
      {0xFFFFFFFFFFFFFFFFULL, 0x0000000000000001ULL},
      {0x8000000000000000ULL, 0x7FFFFFFFFFFFFFFFULL},
      {0x0000000080000000ULL, 0x000000007FFFFFFFULL},
      {0x0000000000008000ULL, 0x0000000000007FFFULL},
      {0x0000000000000080ULL, 0x000000000000007FULL},
      {0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL},
      {0x00FF00FF12345678ULL, 0x0101010187654321ULL},
      {0xFE017F80A55A1234ULL, 0x01FE807F5AA54321ULL},
  };
  for (const auto op : alu_ops)
    for (unsigned sz = 0; sz <= 3; ++sz)
      for (const bool be : {false, true})
        for (const auto &[a, b] : pairs) {
          sim.set("nl_op4", static_cast<std::uint64_t>(op));
          sim.set("nl_be", be ? 1 : 0);
          sim.set("nl_op_size", sz);
          sim.set("nl_old_lo", a);
          sim.set("nl_old_hi", 0);
          sim.set("nl_arg_lo0", b);
          sim.set("nl_arg_lo1", 0);
          sim.set("nl_arg_hi0", 0);
          sim.set("nl_arg_hi1", 0);
          CHECK(sim.get("nl_do_write") == 1);
          CHECK(sim.get("nl_result_hi") == 0);
          CHECK(sim.get("nl_result_lo") == ref_alu(op, be, 1U << sz, a, b));
        }

  // CompareLow and CompareHigh across 1, 2, 4, 8 and 16 bytes (match and mismatch).
  for (const auto op : {AtomicOp::CompareLow, AtomicOp::CompareHigh})
    for (unsigned sz = 0; sz <= 4; ++sz)
      for (const bool match : {true, false}) {
        const std::uint64_t old_lo = 0x1122334455667788ULL;
        const std::uint64_t old_hi = 0x99AABBCCDDEEFF01ULL;
        const std::uint64_t swp_lo = 0xAABBCCDDEEFF1122ULL;
        const std::uint64_t swp_hi = 0x33445566778899AAULL;
        std::uint64_t cmp_lo = old_lo, cmp_hi = old_hi;
        if (!match) {
          if (sz == 4)
            cmp_hi ^= 0x0001000000000000ULL;
          else
            cmp_lo ^= std::uint64_t{1} << ((1U << sz) * 8 - 1);
        }
        const bool hi = op == AtomicOp::CompareHigh;
        sim.set("nl_op4", static_cast<std::uint64_t>(op));
        sim.set("nl_be", 0);
        sim.set("nl_op_size", sz);
        sim.set("nl_old_lo", old_lo);
        sim.set("nl_old_hi", old_hi);
        sim.set("nl_arg_lo0", hi ? swp_lo : cmp_lo);
        sim.set("nl_arg_lo1", hi ? swp_hi : cmp_hi);
        sim.set("nl_arg_hi0", hi ? cmp_lo : swp_lo);
        sim.set("nl_arg_hi1", hi ? cmp_hi : swp_hi);
        CHECK(sim.get("nl_do_write") == (match ? 1ULL : 0ULL));
        CHECK(sim.get("nl_result_lo") == swp_lo);
        CHECK(sim.get("nl_result_hi") == swp_hi);
      }
}

TEST_CASE("Atomic network engine lowers across widths, ID policies and keeps faces isolated",
          "[atomic-engine]") {
  for (unsigned width : {32U, 64U, 128U, 1024U})
    for (unsigned outstanding : {1U, 4U})
      for (bool ilv : {false, true}) {
        auto p = engine_profile(width, outstanding, ilv);
        const auto h = lower_axi4_outlet(p);
        REQUIRE(h);
        const auto &ir = h.value().ir;
        REQUIRE(verify(ir));
        CHECK(emit_verilog(ir) == emit_verilog(lower_axi4_outlet(p).value().ir));
        // Subordinate never sees AWATOP.
        CHECK(std::ranges::none_of(ir.ports,
                                   [](const Port &port) { return port.name == "nl_axi_awatop"; }));
        // Payload accounting matches atomic_engine_payload_bits exactly.
        unsigned buf_bits = 0;
        for (const auto &[name, val] : h.value().bindings)
          if (name.starts_with("w.atomic_buf_") && ir.values.at(val.index).op == Op::State)
            buf_bits += ir.values.at(val.index).width;
        CHECK(buf_bits == atomic_engine_payload_bits(p));
        // Face isolation: no network input reaches any AXI output combinationally.
        std::map<std::string, std::string> face;
        for (const auto &port : ir.ports)
          face[port.name] = port.endpoint;
        for (const auto &driver : ir.drivers) {
          const auto &port = ir.ports.at(driver.port.index);
          if (port.endpoint == "axi")
            for (const auto &in : cone_inputs(ir, driver.value.index))
              CHECK_FALSE(network_face(face.at(in)));
        }
      }

  // Composes cleanly with pooled target IDs and AXI3 targets.
  {
    auto p = engine_profile(32, 4, false);
    p.pooled_id_bits = 2;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    REQUIRE(verify(h.value().ir));
  }
  {
    auto p = engine_profile(32, 4, false);
    p.axi3 = true;
    p.axi_len_bits = 4;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    REQUIRE(verify(h.value().ir));
  }
}

TEST_CASE("Atomic network engine executes hold, drain, RMW, errors, timeout and exclusive",
          "[atomic-engine]") {
  // 1. HOLD & DRAIN: 2 slow ordinary writes in flight -> AtomicLoad waits for both Bs while
  // ordinary reads continue and a 3rd ordinary write is held back until release.
  {
    const auto p = engine_profile(32, 4, true);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 32, true);
    dut.write_mem(0x1000, {0x10, 0x00, 0x00, 0x00});
    dut.write_mem(0x2000, {0xAA, 0xBB, 0xCC, 0xDD});
    dut.auto_b = false;

    // Issue two ordinary writes whose Bs have not returned yet.
    dut.send_wreq(0x1000, 0, 2, 0, 0, 1, 0, 0, {0x00000020}, 0xF);
    dut.send_wreq(0x1004, 0, 2, 0, 2, 2, 1, 0, {0x00000030}, 0xF);
    for (int i = 0; i < 6; ++i)
      dut.step();
    REQUIRE(dut.ready_b_ids.size() == 2);

    // Issue AtomicLoad ADD (+5) at 0x1000.
    dut.send_wreq(0x1000, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 3, 2, 5, {0x00000005},
                  0xF);
    for (int i = 0; i < 4; ++i)
      dut.step();

    // Engine must HOLD new writes (wreq_ready == 0) and NOT issue AR while draining!
    CHECK(dut.sim.get("nl_wreq_ready") == 0);
    CHECK(dut.ar_count == 0);

    // Ordinary reads CONTINUE while engine is holding/draining!
    dut.send_rreq(0x2000, 0, 2, 3, 4, 1);
    for (int i = 0; i < 8; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].id == 4);
    CHECK(dut.rrsps[0].data == 0xDDCCBBAA);
    CHECK(dut.ar_count == 1); // Only the ordinary read, not the atomic read yet!

    // Release earlier write Bs, wait for those 2 Bs to drain, then stall ANSWER (rrsp_ready=0,
    // wrsp_ready=0) to verify hold persists through ANSWER until both R and B leave.
    dut.auto_b = true;
    for (int i = 0; i < 16 && dut.wrsps.size() < 2; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 2);
    dut.sim.set("nl_rrsp_ready", 0);
    dut.sim.set("nl_wrsp_ready", 0);
    for (int i = 0; i < 16 && !dut.sim.get("nl_rrsp_valid"); ++i)
      dut.step();
    // Engine is now in ST_ANSWER waiting on rrsp_ready; wreq_ready MUST stay 0!
    CHECK(dut.sim.get("nl_rrsp_valid") == 1);
    CHECK(dut.sim.get("nl_wreq_ready") == 0);
    const unsigned aw_before_ans_hold = dut.aw_count;
    // Offer an ordinary write while in ST_ANSWER: must not enter the target adapter!
    dut.sim.set("nl_wreq_valid", 1);
    dut.sim.set("nl_wreq_write", 1);
    dut.sim.set("nl_wreq_address", 0x1008);
    dut.sim.set("nl_wreq_length", 0);
    dut.sim.set("nl_wreq_size", 2);
    dut.sim.set("nl_wreq_burst", 1);
    dut.sim.set("nl_wreq_count", 4);
    dut.sim.set("nl_wreq_atomic", 0);
    dut.sim.set("nl_wreq_first", 1);
    dut.sim.set("nl_wreq_last", 1);
    dut.sim.set("nl_wreq_data", 0x12345678);
    dut.sim.set("nl_wreq_be", 0xF);
    for (int i = 0; i < 4; ++i) {
      CHECK(dut.sim.get("nl_wreq_ready") == 0);
      dut.step();
    }
    CHECK(dut.aw_count == aw_before_ans_hold);
    dut.sim.set("nl_wreq_valid", 0);

    // Release ANSWER responses and verify R, B and final memory!
    dut.sim.set("nl_rrsp_ready", 1);
    dut.sim.set("nl_wrsp_ready", 1);
    for (int i = 0; i < 12; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 3);
    REQUIRE(dut.rrsps.size() == 2);
    CHECK(dut.rrsps[1].source == 1);
    CHECK(dut.rrsps[1].id == 3);
    CHECK(dut.rrsps[1].tag == 5);
    CHECK(dut.rrsps[1].first == 1);
    CHECK(dut.rrsps[1].last == 1);
    CHECK(dut.rrsps[1].data == 0x00000020);
    CHECK(dut.rrsps[1].result == 0);
    CHECK(dut.wrsps[2].source == 0);
    CHECK(dut.wrsps[2].id == 3);
    CHECK(dut.wrsps[2].tag == 2);
    CHECK(dut.wrsps[2].result == 0);
    CHECK(dut.read_mem(0x1000, 4) == std::vector<std::uint8_t>{0x25, 0x00, 0x00, 0x00});
    CHECK(dut.sim.get("nl_wreq_ready") == 1);
  }

  // 2. Multi-beat 32-bit target: AtomicLoad 8B SMAX BE, AtomicCompare 32B (16B operand) Lower &
  // Upper match and mismatch!
  {
    const auto p = engine_profile(32, 4, false);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 32);

    // 8B SMAX BE: mem = -2 (0xFF..FE BE), arg = +1 (0x00..01 BE) -> writes +1, returns -2.
    dut.write_mem(0x3000, {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFE});
    dut.send_wreq(0x3000, 1, 2, atomic_code(AtomicOp::Smax, true, true), 0, 1, 0, 3,
                  {0x00000000, 0x01000000}, 0xF);
    for (int i = 0; i < 30; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 2);
    CHECK(dut.rrsps[0].data == 0xFFFFFFFF);
    CHECK(dut.rrsps[1].data == 0xFEFFFFFF);
    CHECK(dut.read_mem(0x3000, 8) ==
          std::vector<std::uint8_t>{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01});

    // 16B container Upper-Half Compare (CompareHigh: first 2 beats Swap, next 2 beats Compare).
    // Address 0x4008..0x400F holds 0x11223344_55667788.
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.aw_count = 0;
    dut.write_mem(0x4008, {0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11});
    // Mismatch first -> ZERO AW issued, memory untouched, returns old value!
    dut.send_wreq(0x4000, 3, 2, atomic_code(AtomicOp::CompareHigh, false, true), 0, 2, 1, 4,
                  {0xAAAAAAAA, 0xBBBBBBBB, 0x55667788, 0x11223345}, 0xF);
    for (int i = 0; i < 30; ++i)
      dut.step();
    CHECK(dut.aw_count == 0);
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 0);
    REQUIRE(dut.rrsps.size() == 2);
    CHECK(dut.rrsps[0].addr == 0x4008);
    CHECK(dut.rrsps[0].data == 0x55667788);
    CHECK(dut.rrsps[1].addr == 0x400C);
    CHECK(dut.rrsps[1].data == 0x11223344);
    CHECK(dut.read_mem(0x4008, 8) ==
          std::vector<std::uint8_t>{0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11});

    // Match -> writes Swap (0xAAAAAAAA, 0xBBBBBBBB) to 0x4008..0x400F!
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.send_wreq(0x4000, 3, 2, atomic_code(AtomicOp::CompareHigh, false, true), 0, 2, 1, 4,
                  {0xAAAAAAAA, 0xBBBBBBBB, 0x55667788, 0x11223344}, 0xF);
    for (int i = 0; i < 35; ++i)
      dut.step();
    CHECK(dut.aw_count == 1);
    REQUIRE(dut.wrsps.size() == 1);
    REQUIRE(dut.rrsps.size() == 2);
    CHECK(dut.read_mem(0x4008, 8) ==
          std::vector<std::uint8_t>{0xAA, 0xAA, 0xAA, 0xAA, 0xBB, 0xBB, 0xBB, 0xBB});

    // 32B container (16B operand) CompareLow & CompareHigh exercising op_buf[6..7] (high 64 bits).
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.aw_count = 0;
    const std::vector<std::uint8_t> init16{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                           0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    dut.write_mem(0x4100, init16);
    dut.write_mem(0x4110, init16);
    // CompareLow mismatch differing only in byte 15 (op_buf[3]) -> zero writes.
    dut.send_wreq(0x4100, 7, 2, atomic_code(AtomicOp::CompareLow, false, true), 0, 3, 1, 5,
                  {0x04030201, 0x08070605, 0x44332211, 0x99776655, 0xA0A1A2A3, 0xB0B1B2B3,
                   0xC0C1C2C3, 0xD0D1D2D3},
                  0xF);
    for (int i = 0; i < 40; ++i)
      dut.step();
    CHECK(dut.aw_count == 0);
    CHECK(dut.read_mem(0x4100, 16) == init16);
    // CompareLow match -> writes all 16 swap bytes including op_buf[6..7]!
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.send_wreq(0x4100, 7, 2, atomic_code(AtomicOp::CompareLow, false, true), 0, 3, 1, 5,
                  {0x04030201, 0x08070605, 0x44332211, 0x88776655, 0xA0A1A2A3, 0xB0B1B2B3,
                   0xC0C1C2C3, 0xD0D1D2D3},
                  0xF);
    for (int i = 0; i < 45; ++i)
      dut.step();
    CHECK(dut.aw_count == 1);
    CHECK(dut.read_mem(0x4100, 16) == std::vector<std::uint8_t>{0xA3, 0xA2, 0xA1, 0xA0, 0xB3, 0xB2,
                                                                0xB1, 0xB0, 0xC3, 0xC2, 0xC1, 0xC0,
                                                                0xD3, 0xD2, 0xD1, 0xD0});
    // CompareHigh mismatch differing only in op_buf[7] -> zero writes; then match -> writes swap!
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.aw_count = 0;
    dut.send_wreq(0x4100, 7, 2, atomic_code(AtomicOp::CompareHigh, false, true), 0, 4, 2, 6,
                  {0xE0E1E2E3, 0xF0F1F2F3, 0x10111213, 0x20212223, 0x04030201, 0x08070605,
                   0x44332211, 0x99776655},
                  0xF);
    for (int i = 0; i < 40; ++i)
      dut.step();
    CHECK(dut.aw_count == 0);
    CHECK(dut.read_mem(0x4110, 16) == init16);
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.send_wreq(0x4100, 7, 2, atomic_code(AtomicOp::CompareHigh, false, true), 0, 4, 2, 6,
                  {0xE0E1E2E3, 0xF0F1F2F3, 0x10111213, 0x20212223, 0x04030201, 0x08070605,
                   0x44332211, 0x88776655},
                  0xF);
    for (int i = 0; i < 45; ++i)
      dut.step();
    CHECK(dut.aw_count == 1);
    CHECK(dut.read_mem(0x4110, 16) == std::vector<std::uint8_t>{0xE3, 0xE2, 0xE1, 0xE0, 0xF3, 0xF2,
                                                                0xF1, 0xF0, 0x13, 0x12, 0x11, 0x10,
                                                                0x23, 0x22, 0x21, 0x20});
  }

  // 3. 64-bit target narrow lane offset (+4 Swap, +2 Store CLR BE, single-beat upper Compare).
  {
    const auto p = engine_profile(64, 4, true);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 64, true);
    dut.write_mem(0x5000, {0x00, 0x11, 0xFF, 0xF0, 0x12, 0x34, 0x56, 0x78});

    // AtomicStore CLR (2B at 0x5002, clearing 0x0F at 0x5002 and 0x50 at 0x5003): B only, 0 R!
    dut.send_wreq(0x5002, 0, 1, atomic_code(AtomicOp::Clr, true, false), 0, 1, 0, 0,
                  {0x00000000500F0000ULL}, 0x0C);
    for (int i = 0; i < 20; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.rrsps.empty());
    CHECK(dut.last_wstrb == 0x0C);
    CHECK(dut.read_mem(0x5000, 8) ==
          std::vector<std::uint8_t>{0x00, 0x11, 0xF0, 0xA0, 0x12, 0x34, 0x56, 0x78});

    // Single-beat 64b Upper-Half Compare (8B container at 0x5000 -> upper half 0x5004..0x5007).
    // Low 4B of container image = Swap (0xCAFEBABE), high 4B = Compare (0x78563412).
    dut.wrsps.clear();
    dut.send_wreq(0x5000, 0, 3, atomic_code(AtomicOp::CompareHigh, false, true), 2, 5, 2, 6,
                  {0x78563412CAFEBABEULL}, 0xFF);
    for (int i = 0; i < 25; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].addr == 0x5004);
    CHECK(dut.rrsps[0].count == 4);
    CHECK(dut.rrsps[0].tag == 6);
    CHECK(dut.rrsps[0].data == 0x7856341200000000ULL);
    CHECK(dut.last_wstrb == 0xF0);
    CHECK(dut.read_mem(0x5000, 8) ==
          std::vector<std::uint8_t>{0x00, 0x11, 0xF0, 0xA0, 0xBE, 0xBA, 0xFE, 0xCA});
  }

  // 4. Error handling: Read SLVERR/DECERR skips write and preserves the error code on both R and B;
  // Write SLVERR/DECERR propagates the target error code onto both R and B per IHI 0022 A6.4.8.
  {
    const auto p = engine_profile(32, 4, false);
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 32);
    dut.write_mem(0x6000, {0x42, 0x00, 0x00, 0x00});

    // Target Read SLVERR (AXI 2 -> Weft 2): skips write, SLVERR on both R and B, zero R data.
    dut.force_rresp = 2;
    dut.send_wreq(0x6000, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 1, 0, 2, {0x1}, 0xF);
    for (int i = 0; i < 25; ++i)
      dut.step();
    CHECK(dut.aw_count == 0);
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 2);
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].result == 2);
    CHECK(dut.rrsps[0].data == 0);

    // Target Read DECERR (AXI 3 -> Weft 1): skips write, preserves DECERR (1) on both R and B!
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.force_rresp = 3;
    dut.send_wreq(0x6000, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 1, 0, 2, {0x1}, 0xF);
    for (int i = 0; i < 25; ++i)
      dut.step();
    CHECK(dut.aw_count == 0);
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 1);
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].result == 1);
    CHECK(dut.rrsps[0].data == 0);

    // Target Write SLVERR (AXI 2 -> Weft 2): SLVERR on both R and B (A6.4.8), zero R data.
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.force_rresp = 0;
    dut.force_bresp = 2;
    dut.send_wreq(0x6000, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 2, 1, 3, {0x1}, 0xF);
    for (int i = 0; i < 25; ++i)
      dut.step();
    CHECK(dut.aw_count == 1);
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 2);
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].result == 2);
    CHECK(dut.rrsps[0].data == 0);

    // Target Write DECERR (AXI 3 -> Weft 1): preserves DECERR (1) on both R and B (A6.4.8).
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.force_bresp = 3;
    dut.send_wreq(0x6000, 0, 2, atomic_code(AtomicOp::Add, false, true), 0, 3, 2, 4, {0x1}, 0xF);
    for (int i = 0; i < 25; ++i)
      dut.step();
    CHECK(dut.aw_count == 2);
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 1);
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].result == 1);
    CHECK(dut.rrsps[0].data == 0);
  }

  // 5. Timeout (on_expiry: error) during WRITE produces SLVERR on both R and B!
  {
    auto p = engine_profile(32, 4, true);
    p.timeout_cycles = 16;
    p.timeout_error_on_expiry = true;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 32, true);
    dut.write_mem(0x7000, {0x99, 0x00, 0x00, 0x00});
    dut.auto_b = false; // Read succeeds, Write B hangs until watchdog expires!
    dut.send_wreq(0x7000, 0, 2, atomic_code(AtomicOp::Swap, false, true), 0, 3, 1, 4, {0x77}, 0xF);
    for (int i = 0; i < 50; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 2);
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].result == 2);
  }

  // 6. exclusive: network interaction: Compare mismatch leaves reservation intact; match clears!
  {
    auto p = engine_profile(32, 4, false);
    p.exclusive = true;
    p.exclusive_target = {ExclusiveAccess::Network, 4, 4};
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 32);
    dut.write_mem(0x8000, {0x11, 0x22, 0x33, 0x44});

    // Exclusive read reserves 0x8000.
    dut.send_rreq(0x8000, 0, 2, 1, 1, 0, 1);
    for (int i = 0; i < 10; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].exclusive == 1);

    // Compare mismatch from another initiator -> NO write -> reservation MUST stay intact!
    dut.wrsps.clear();
    dut.rrsps.clear();
    dut.send_wreq(0x8000, 1, 2, atomic_code(AtomicOp::CompareLow, false, true), 2, 2, 1, 5,
                  {0x99999999, 0xDEADBEEF}, 0xF);
    for (int i = 0; i < 25; ++i)
      dut.step();
    CHECK(dut.aw_count == 0);

    // Exclusive write from initiator 0 SUCCEEDS!
    dut.wrsps.clear();
    dut.send_wreq(0x8000, 0, 2, 0, 0, 1, 0, 0, {0x55667788}, 0xF, 1);
    for (int i = 0; i < 15; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].exclusive == 1);
    CHECK(dut.read_mem(0x8000, 4) == std::vector<std::uint8_t>{0x88, 0x77, 0x66, 0x55});

    // Reserve again, then Compare MATCH -> clears reservation -> exclusive write FAILS!
    dut.rrsps.clear();
    dut.send_rreq(0x8000, 0, 2, 1, 1, 0, 1);
    for (int i = 0; i < 10; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].exclusive == 1);

    dut.wrsps.clear();
    dut.send_wreq(0x8000, 1, 2, atomic_code(AtomicOp::CompareLow, false, true), 2, 2, 1, 5,
                  {0x55667788, 0xCAFEBABE}, 0xF);
    for (int i = 0; i < 30; ++i)
      dut.step();
    CHECK(dut.read_mem(0x8000, 4) == std::vector<std::uint8_t>{0xBE, 0xBA, 0xFE, 0xCA});

    dut.wrsps.clear();
    dut.send_wreq(0x8000, 0, 2, 0, 0, 1, 0, 0, {0x00000001}, 0xF, 1);
    for (int i = 0; i < 15; ++i)
      dut.step();
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].exclusive == 0);
    CHECK(dut.last_wstrb == 0);
    CHECK(dut.read_mem(0x8000, 4) == std::vector<std::uint8_t>{0xBE, 0xBA, 0xFE, 0xCA});
  }

  // 7. Narrowed arrival block payload accounting and 0-bit-ID AtomicStore with in-flight read.
  {
    auto p = engine_profile(32, 4, false);
    p.arrival = {0x10000000ULL, 16};
    p.id_bits = 0;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    unsigned state_payload_bits = 0;
    for (const auto &[name, val] : h.value().bindings) {
      if (!name.starts_with("w.atomic_buf_"))
        continue;
      const auto &v = h.value().ir.values.at(val.index);
      if (v.op == Op::State)
        state_payload_bits += v.width;
      else if (v.op == Op::Concat && h.value().ir.values.at(v.operands[1].index).op == Op::State)
        state_payload_bits += h.value().ir.values.at(v.operands[1].index).width;
    }
    CHECK(state_payload_bits == atomic_engine_payload_bits(p));

    AxiRamTarget dut(h.value().ir, 32);
    dut.write_mem(0x10001000, {0x01, 0x00, 0x00, 0x00});
    dut.write_mem(0x10002000, {0xDE, 0xAD, 0xBE, 0xEF});
    dut.send_rreq(0x10002000, 0, 2, 1, 0, 0);
    dut.step();
    dut.send_wreq(0x10001000, 0, 2, atomic_code(AtomicOp::Add, false, false), 0, 0, 0, 0,
                  {0x00000009}, 0xF);
    for (int i = 0; i < 30; ++i)
      dut.step();
    REQUIRE(dut.rrsps.size() == 1);
    CHECK(dut.rrsps[0].data == 0xEFBEADDE);
    REQUIRE(dut.wrsps.size() == 1);
    CHECK(dut.wrsps[0].result == 0);
    CHECK(dut.read_mem(0x10001000, 4) == std::vector<std::uint8_t>{0x0A, 0x00, 0x00, 0x00});
  }

  // 8. Concurrent same-initiator same-ID ordinary read + AtomicStore (legal per A6.4.4): engine
  // uses a disjoint internal read tag MSB so neither data path aliases, with zero read drain wait.
  for (bool ilv : {false, true})
    for (std::uint64_t tid : {std::uint64_t{0}, std::uint64_t{5}}) {
      auto p = engine_profile(32, 4, ilv);
      const auto h = lower_axi4_outlet(p);
      REQUIRE(h);
      AxiRamTarget dut(h.value().ir, 32, ilv);
      dut.write_mem(0x0040, {0xB6, 0xC3, 0xD0, 0xDD});
      dut.write_mem(0x0080, {0x12, 0x1F, 0x2C, 0x39});
      dut.auto_r = false;

      // Ordinary read to 0x40 on source 1 (initiator 0 read), id=tid, tag=0.
      dut.send_rreq(0x0040, 0, 2, 1, tid, 0);
      // Concurrent AtomicStore ADD +1 to 0x80 on source 0 (initiator 0 write), same id=tid,
      // pair_tag=0!
      dut.send_wreq(0x0080, 0, 2, atomic_code(AtomicOp::Add, false, false), 0, tid, 1, 0,
                    {0x00000001}, 0xF);
      for (int i = 0; i < 8; ++i)
        dut.step();
      // Both ARs are already pipelined at the target without waiting for the first read to drain!
      CHECK(dut.ar_count == 2);

      // Release target R responses: ordinary read gets 0x40, engine gets 0x80 and writes +1.
      dut.auto_r = true;
      for (int i = 0; i < 25; ++i)
        dut.step();
      REQUIRE(dut.rrsps.size() == 1);
      CHECK(dut.rrsps[0].source == 1);
      CHECK(dut.rrsps[0].id == tid);
      CHECK(dut.rrsps[0].tag == 0);
      CHECK(dut.rrsps[0].data == 0xDDD0C3B6);
      REQUIRE(dut.wrsps.size() == 1);
      CHECK(dut.wrsps[0].source == 0);
      CHECK(dut.wrsps[0].id == tid);
      CHECK(dut.wrsps[0].tag == 1);
      CHECK(dut.wrsps[0].result == 0);
      CHECK(dut.read_mem(0x0040, 4) == std::vector<std::uint8_t>{0xB6, 0xC3, 0xD0, 0xDD});
      CHECK(dut.read_mem(0x0080, 4) == std::vector<std::uint8_t>{0x13, 0x1F, 0x2C, 0x39});
    }

  // 9. Ordinary write timeout + late target B: sticky inner timeout.failed prevents any post-expiry
  // atomic from accessing the target, so a hanging pre-timeout write can never overwrite an atomic.
  for (bool error_mode : {true, false}) {
    auto p = engine_profile(32, 4, true);
    p.timeout_cycles = 16;
    p.timeout_error_on_expiry = error_mode;
    const auto h = lower_axi4_outlet(p);
    REQUIRE(h);
    AxiRamTarget dut(h.value().ir, 32, true);
    dut.write_mem(0x9000, {0x10, 0x00, 0x00, 0x00});
    dut.auto_b = false;

    // Issue ordinary write whose B hangs past timeout_cycles.
    dut.send_wreq(0x9000, 0, 2, 0, 0, 1, 0, 0, {0xDEADBEEF}, 0xF);
    for (int i = 0; i < 5; ++i)
      dut.step();
    REQUIRE(dut.aw_count == 1);
    REQUIRE(dut.ready_b_ids.size() == 1);

    // Issue an AtomicLoad while the hanging ordinary write is in flight.
    dut.send_wreq(0x9000, 0, 2, atomic_code(AtomicOp::Add, false, true), 2, 2, 1, 3, {0x00000001},
                  0xF);
    for (int i = 0; i < 30; ++i)
      dut.step();

    // Zero atomic AR or AW ever reaches the target after timeout!
    CHECK(dut.ar_count == 0);
    CHECK(dut.aw_count == 1);
    if (error_mode) {
      REQUIRE(dut.wrsps.size() == 2);
      CHECK(dut.wrsps[0].result == 2);
      CHECK(dut.wrsps[1].result == 2);
      REQUIRE(dut.rrsps.size() == 1);
      CHECK(dut.rrsps[0].result == 2);
      CHECK(dut.rrsps[0].data == 0);
      // Target wakes up and delivers the late B: inner discards it, and later atomics still fail
      // locally without touching the target.
      dut.auto_b = true;
      for (int i = 0; i < 6; ++i)
        dut.step();
      CHECK(dut.ready_b_ids.empty());
      dut.wrsps.clear();
      dut.rrsps.clear();
      dut.send_wreq(0x9000, 0, 2, atomic_code(AtomicOp::Add, false, true), 2, 3, 2, 4, {0x00000001},
                    0xF);
      for (int i = 0; i < 20; ++i)
        dut.step();
      CHECK(dut.ar_count == 0);
      CHECK(dut.aw_count == 1);
      REQUIRE(dut.wrsps.size() == 1);
      CHECK(dut.wrsps[0].result == 2);
      REQUIRE(dut.rrsps.size() == 1);
      CHECK(dut.rrsps[0].result == 2);
      CHECK(dut.rrsps[0].data == 0);
    } else {
      CHECK(dut.wrsps.empty());
      CHECK(dut.rrsps.empty());
    }
  }
}
