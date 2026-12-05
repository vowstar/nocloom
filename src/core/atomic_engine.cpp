#include "atomic_engine.hpp"
#include "atomic.hpp"
#include "ir_component.hpp"
#include "mapping_decode.hpp"
#include "message.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <string>
#include <vector>

namespace nocloom::detail {
namespace {

using logic::Fields;
using logic::Logic;

ValueId bswap64(Logic &l, ValueId v, ValueId size2) {
  auto byte = [&](unsigned i) { return l.b.slice(v, i * 8, 8); };
  auto cat = [&](std::initializer_list<ValueId> parts) {
    ValueId acc{};
    bool first = true;
    // Parts are listed MSB-first.
    for (const auto p : parts) {
      acc = first ? p : l.b.concat(acc, p);
      first = false;
    }
    return acc;
  };
  const auto s0 = v;
  const auto s1 = l.b.concat(l.b.slice(v, 16, 48), cat({byte(0), byte(1)}));
  const auto s2 = l.b.concat(l.b.slice(v, 32, 32), cat({byte(0), byte(1), byte(2), byte(3)}));
  const auto s3 = cat({byte(0), byte(1), byte(2), byte(3), byte(4), byte(5), byte(6), byte(7)});
  const std::array<ValueId, 4> arms{s0, s1, s2, s3};
  return l.by_index(size2, arms);
}

// Right-shift bus_data (data_bits) by byte_offset (offset_bits) bytes via barrel stages, then take
// the low out_bits (at most data_bits).
ValueId barrel_shr_bytes(Logic &l, ValueId data, ValueId offset, unsigned out_bits) {
  const unsigned data_bits = l.width(data);
  const unsigned offset_bits = l.width(offset);
  ValueId cur = data;
  for (unsigned k = 0; k < offset_bits; ++k) {
    const unsigned shift = 8U << k;
    const auto shifted = l.b.concat(l.num(shift, 0), l.b.slice(cur, shift, data_bits - shift));
    cur = l.pick(l.b.slice(offset, k, 1), shifted, cur);
  }
  return out_bits == data_bits ? cur : l.b.slice(cur, 0, out_bits);
}

// Left-shift a value (width == data_bits) by byte_offset (offset_bits) bytes via barrel stages.
ValueId barrel_shl_bytes(Logic &l, ValueId data, ValueId offset) {
  const unsigned data_bits = l.width(data);
  const unsigned offset_bits = l.width(offset);
  ValueId cur = data;
  for (unsigned k = 0; k < offset_bits; ++k) {
    const unsigned shift = 8U << k;
    const auto shifted = l.b.concat(l.b.slice(cur, 0, data_bits - shift), l.num(shift, 0));
    cur = l.pick(l.b.slice(offset, k, 1), shifted, cur);
  }
  return cur;
}

// Left-shift a bit mask (width == data_bytes) by byte_offset (offset_bits) bits.
ValueId barrel_shl_bits(Logic &l, ValueId mask, ValueId offset) {
  const unsigned bits = l.width(mask);
  const unsigned offset_bits = l.width(offset);
  ValueId cur = mask;
  for (unsigned k = 0; k < offset_bits; ++k) {
    const unsigned shift = 1U << k;
    const auto shifted = l.b.concat(l.b.slice(cur, 0, bits - shift), l.num(shift, 0));
    cur = l.pick(l.b.slice(offset, k, 1), shifted, cur);
  }
  return cur;
}

void drive(Logic &l, ValueId into, ValueId value) {
  const auto bits = l.width(into);
  const auto zero = l.num(bits, 0);
  l.b.ir.values.at(into.index) = {bits, Op::BitOr, {value, zero, {}}};
}

} // namespace

AtomicAluResult build_atomic_alu(Logic &l, ValueId op4, ValueId be, ValueId op_size, ValueId old_lo,
                                 ValueId old_hi, ValueId arg_lo0, ValueId arg_lo1, ValueId arg_hi0,
                                 ValueId arg_hi1) {
  const auto size2 = l.b.slice(op_size, 0, 2);
  const auto is_16b = l.eq(op_size, 4);
  const std::array<ValueId, 4> masks{
      l.b.constant(64, 0x00000000000000FFULL), l.b.constant(64, 0x000000000000FFFFULL),
      l.b.constant(64, 0x00000000FFFFFFFFULL), l.b.constant(64, 0xFFFFFFFFFFFFFFFFULL)};
  const auto mask64 = l.by_index(size2, masks);
  const std::array<ValueId, 4> signs{
      l.b.constant(64, 0x0000000000000080ULL), l.b.constant(64, 0x0000000000008000ULL),
      l.b.constant(64, 0x0000000080000000ULL), l.b.constant(64, 0x8000000000000000ULL)};
  const auto sign64 = l.by_index(size2, signs);

  const auto a_in = l.pick(be, bswap64(l, old_lo, size2), old_lo);
  const auto b_in = l.pick(be, bswap64(l, arg_lo0, size2), arg_lo0);
  const auto u_a = l.both(a_in, mask64);
  const auto u_b = l.both(b_in, mask64);

  const auto add_raw = l.both(l.plus(u_a, u_b), mask64);
  const auto u_lt_ab = l.below(u_a, u_b);
  const auto u_lt_ba = l.below(u_b, u_a);
  const auto s_a = l.b.binary(Op::BitXor, u_a, sign64);
  const auto s_b = l.b.binary(Op::BitXor, u_b, sign64);
  const auto s_lt_ab = l.below(s_a, s_b);
  const auto s_lt_ba = l.below(s_b, s_a);

  const auto umax_raw = l.pick(u_lt_ab, u_b, u_a);
  const auto umin_raw = l.pick(u_lt_ba, u_b, u_a);
  const auto smax_raw = l.pick(s_lt_ab, u_b, u_a);
  const auto smin_raw = l.pick(s_lt_ba, u_b, u_a);

  auto finish_arith = [&](ValueId raw) { return l.pick(be, bswap64(l, raw, size2), raw); };

  // Bitwise operations ignore endianness per IHI 0022 A6.4.6.
  const auto clr_res = l.both(old_lo, l.b.unary(Op::BitNot, arg_lo0, 64));
  const auto eor_res = l.b.binary(Op::BitXor, old_lo, arg_lo0);
  const auto set_res = l.either(old_lo, arg_lo0);

  // Compare: lower half puts Compare first (arg_lo) and Swap second (arg_hi); upper half puts Swap
  // first (arg_lo) and Compare second (arg_hi).
  const auto is_cmp_lo = l.eq(op4, static_cast<unsigned>(AtomicOp::CompareLow));
  const auto is_cmp_hi = l.eq(op4, static_cast<unsigned>(AtomicOp::CompareHigh));
  const auto is_cmp = l.either(is_cmp_lo, is_cmp_hi);
  const auto cmp0 = l.pick(is_cmp_hi, arg_hi0, arg_lo0);
  const auto cmp1 = l.pick(is_cmp_hi, arg_hi1, arg_lo1);
  const auto swp0 = l.pick(is_cmp_hi, arg_lo0, arg_hi0);
  const auto swp1 = l.pick(is_cmp_hi, arg_lo1, arg_hi1);
  const auto lo_mask = l.pick(is_16b, l.b.constant(64, 0xFFFFFFFFFFFFFFFFULL), mask64);
  const auto lo_eq = l.same(l.both(old_lo, lo_mask), l.both(cmp0, lo_mask));
  const auto hi_eq = l.pick(is_16b, l.same(old_hi, cmp1), l.bit(1));
  const auto cmp_match = l.both(lo_eq, hi_eq);

  std::vector<ValueId> arms(16, l.b.constant(64, 0));
  arms[static_cast<unsigned>(AtomicOp::Add)] = finish_arith(add_raw);
  arms[static_cast<unsigned>(AtomicOp::Clr)] = l.both(clr_res, mask64);
  arms[static_cast<unsigned>(AtomicOp::Eor)] = l.both(eor_res, mask64);
  arms[static_cast<unsigned>(AtomicOp::Set)] = l.both(set_res, mask64);
  arms[static_cast<unsigned>(AtomicOp::Smax)] = finish_arith(smax_raw);
  arms[static_cast<unsigned>(AtomicOp::Smin)] = finish_arith(smin_raw);
  arms[static_cast<unsigned>(AtomicOp::Umax)] = finish_arith(umax_raw);
  arms[static_cast<unsigned>(AtomicOp::Umin)] = finish_arith(umin_raw);
  arms[static_cast<unsigned>(AtomicOp::Swap)] = l.both(arg_lo0, mask64);
  arms[static_cast<unsigned>(AtomicOp::CompareLow)] = swp0;
  arms[static_cast<unsigned>(AtomicOp::CompareHigh)] = swp0;

  const auto result_lo = l.by_index(op4, arms);
  const auto result_hi = l.pick(is_cmp, swp1, l.b.constant(64, 0));
  const auto do_write = l.pick(is_cmp, cmp_match, l.bit(1));
  return {result_lo, result_hi, do_write};
}

Result<NodeHardware> lower_atomic_alu_module(const std::string &name) {
  Logic l;
  const auto in = [&](const std::string &sig, unsigned w) {
    return l.b.input("nl_" + sig, w, "alu", sig);
  };
  const auto op4 = in("op4", 4);
  const auto be = in("be", 1);
  const auto op_size = in("op_size", 3);
  const auto old_lo = in("old_lo", 64);
  const auto old_hi = in("old_hi", 64);
  const auto arg_lo0 = in("arg_lo0", 64);
  const auto arg_lo1 = in("arg_lo1", 64);
  const auto arg_hi0 = in("arg_hi0", 64);
  const auto arg_hi1 = in("arg_hi1", 64);
  const auto res =
      build_atomic_alu(l, op4, be, op_size, old_lo, old_hi, arg_lo0, arg_lo1, arg_hi0, arg_hi1);
  l.b.output("nl_result_lo", res.result_lo, "alu", "result_lo");
  l.b.output("nl_result_hi", res.result_hi, "alu", "result_hi");
  l.b.output("nl_do_write", res.do_write, "alu", "do_write");
  return l.finish(name);
}

unsigned atomic_engine_payload_bits(const Axi4OutletProfile &p) {
  if (!p.atomic || p.atomic_target != AtomicAccess::Network)
    return 0U;
  const unsigned full_addr =
      p.transport_address_bits ? p.transport_address_bits : std::max(32U, p.address_bits);
  const unsigned address =
      p.arrival.keep && p.arrival.keep < full_addr ? p.arrival.keep : full_addr;
  // 8x32 op_buf (256) + 4x32 old_buf (128) + 4x32 new_buf (128) + base + op_addr + cache (4) +
  // prot (3) + source + id + tag + pair_tag + user + level + r_user + b_user.
  return 256U + 128U + 128U + 2U * address + 4U + 3U + p.source_bits + p.id_bits + p.tag_bits +
         p.pair_tag_bits + p.user_bits + p.level_bits + 2U * p.response_user_bits;
}

Result<NodeHardware> lower_atomic_engine(const NodeHardware &outlet, const Axi4OutletProfile &p) {
  Logic l;
  IrComponent component(l.b, outlet.ir);
  const unsigned data_bits = p.data_bits;
  const unsigned data_bytes = data_bits / 8;
  const unsigned offset_bits = static_cast<unsigned>(std::countr_zero(data_bytes));
  const unsigned words_per_beat = data_bits / 32;
  const unsigned sizes = data_bits <= 64 ? 4 : static_cast<unsigned>(std::bit_width(data_bytes));
  const ValueId zero = l.bit(0), one = l.bit(1);

  Fields up_wreq, up_rreq, dn_wreq, dn_rreq, dn_wrsp, dn_rrsp;
  ValueId up_wrsp_ready{}, up_rrsp_ready{}, dn_wreq_ready{}, dn_rreq_ready{};
  std::optional<ValueId> dn_read_tail, up_read_tail, dn_cut, dn_wrap_end;
  std::optional<ValueId> dn_resp_flow, dn_w_resp_flow, dn_r_resp_flow;
  std::vector<ValueId> wires;

  for (const auto &value : outlet.ir.values) {
    if (value.op != Op::Input)
      continue;
    const auto &port = outlet.ir.ports.at(value.input_port.index);
    const auto &ep = port.endpoint;
    const auto &sig = port.signal;
    ValueId replacement{};
    if (ep.starts_with("domain:")) {
      replacement = sig == "clock" ? l.clock : l.reset;
    } else if (ep == "wreq") {
      if (sig == "tag") {
        if (p.tag_bits)
          up_wreq[sig] = l.b.input(port.name, p.tag_bits, ep, sig);
        replacement = dn_wreq[sig] = wires.emplace_back(l.num(port.width, 0));
      } else {
        up_wreq[sig] = l.b.input(port.name, port.width, ep, sig);
        replacement = dn_wreq[sig] = wires.emplace_back(l.num(port.width, 0));
      }
    } else if (ep == "rreq") {
      if (sig == "tag") {
        if (p.tag_bits)
          up_rreq[sig] = l.b.input(port.name, p.tag_bits, ep, sig);
        replacement = dn_rreq[sig] = wires.emplace_back(l.num(port.width, 0));
      } else {
        up_rreq[sig] = l.b.input(port.name, port.width, ep, sig);
        replacement = dn_rreq[sig] = wires.emplace_back(l.num(port.width, 0));
      }
    } else if (ep == "wrsp" && sig == "ready") {
      up_wrsp_ready = l.b.input(port.name, port.width, ep, sig);
      replacement = dn_wrsp["ready"] = wires.emplace_back(l.num(port.width, 0));
    } else if (ep == "rrsp" && sig == "ready") {
      up_rrsp_ready = l.b.input(port.name, port.width, ep, sig);
      replacement = dn_rrsp["ready"] = wires.emplace_back(l.num(port.width, 0));
    } else if (ep == "hint" && sig == "read_tail") {
      up_read_tail = l.b.input(port.name, port.width, ep, sig);
      dn_read_tail = replacement = wires.emplace_back(l.num(port.width, 0));
    } else {
      replacement = l.b.input(port.name, port.width, ep, sig);
    }
    component.replace(ValueId{static_cast<std::size_t>(&value - outlet.ir.values.data())},
                      replacement);
  }

  // Outer Weft request faces carry atomic (6 bits) and optional pair_tag.
  up_wreq["atomic"] = l.b.input("nl_wreq_atomic", atomic_code_bits, "wreq", "atomic");
  up_rreq["atomic"] = l.b.input("nl_rreq_atomic", atomic_code_bits, "rreq", "atomic");
  if (p.pair_tag_bits) {
    up_wreq["pair_tag"] = l.b.input("nl_wreq_pair_tag", p.pair_tag_bits, "wreq", "pair_tag");
    up_rreq["pair_tag"] = l.b.input("nl_rreq_pair_tag", p.pair_tag_bits, "rreq", "pair_tag");
  }
  if (p.admitted) {
    // Dispatch pipes wire write_admit/read_admit hints to the outlet; inner counts its own pool.
    l.b.input("nl_hint_write_admit", 1, "hint", "write_admit");
    l.b.input("nl_hint_read_admit", 1, "hint", "read_admit");
  }

  for (const auto &driver : outlet.ir.drivers) {
    const auto &port = outlet.ir.ports.at(driver.port.index);
    const auto &ep = port.endpoint;
    const auto &sig = port.signal;
    const auto value = component.get(driver.value);
    if (ep == "wreq" && sig == "ready")
      dn_wreq_ready = value;
    else if (ep == "rreq" && sig == "ready")
      dn_rreq_ready = value;
    else if (ep == "wrsp")
      dn_wrsp[sig] = value;
    else if (ep == "rrsp")
      dn_rrsp[sig] = value;
    else if (ep == "hint" && sig == "cut")
      dn_cut = value;
    else if (ep == "hint" && sig == "wrap_end")
      dn_wrap_end = value;
    else if (ep == "hint" && sig == "response_flow")
      dn_resp_flow = value;
    else if (ep == "hint" && sig == "w_response_flow")
      dn_w_resp_flow = value;
    else if (ep == "hint" && sig == "r_response_flow")
      dn_r_resp_flow = value;
    else
      l.b.output(port.name, value, ep, sig);
  }
  for (const auto &[name, value] : outlet.bindings)
    l.bind(name, component.get(value));
  component.finish();

  const ValueId inner_failed = p.timeout_cycles && outlet.bindings.contains("timeout.failed")
                                   ? component.get(outlet.bindings.at("timeout.failed"))
                                   : zero;
  const unsigned addr_bits = l.width(up_wreq.at("address"));
  l.block = p.arrival;
  l.block_bits = addr_bits;
  const unsigned flight_bits = static_cast<unsigned>(std::bit_width(p.max_outstanding));

  // FSM states: 0 IDLE, 1 CAPTURE, 2 DRAIN, 3 ISSUE_READ, 4 WAIT_READ, 5 COMPUTE, 6 WRITE,
  // 7 ANSWER.
  constexpr unsigned kIdle = 0, kCapture = 1, kDrain = 2, kIssueRead = 3, kWaitRead = 4,
                     kCompute = 5, kWrite = 6, kAnswer = 7;

  const auto state = l.state("w.atomic_state", 3);
  const auto in_flight_w = l.state("w.atomic_in_flight", flight_bits);
  const auto w_in_pkt = l.state("w.atomic_w_in_pkt", 1);
  const auto dn_r_mid = l.state("w.atomic_dn_r_mid", 1);
  const auto beat = l.state("w.atomic_beat", 3);
  const auto w_sent_all = l.state("w.atomic_w_sent_all", 1);
  const auto do_write_reg = l.state("w.atomic_do_write", 1);
  const auto read_res_reg = l.state("w.atomic_read_result", p.result_bits);
  const auto b_sent_reg = l.state("w.atomic_b_sent", 1);
  const auto r_sent_reg = l.state("w.atomic_r_sent", 1);
  const auto w_err_reg = l.state("w.atomic_w_err", 1);
  const auto op_reg = l.state("w.atomic_op", atomic_code_bits);
  const auto alu_size_reg = l.state("w.atomic_alu_size", 3);
  const auto op_size_reg = l.state("w.atomic_op_size", 3);
  const auto op_len_reg = l.state("w.atomic_op_len", p.packet_len_bits);
  const auto w_size_reg = l.state("w.atomic_w_size", 3);
  const auto write_res_reg = l.state("w.atomic_write_result", p.result_bits);
  const auto read_err = l.bind("w.atomic_read_err", l.inv(l.eq(read_res_reg, 0)));

  // Payload buffers (exact widths matched by atomic_engine_payload_bits).
  std::array<ValueId, 8> op_buf{};
  for (unsigned i = 0; i < 8; ++i)
    op_buf[i] = l.state("w.atomic_buf_op" + std::to_string(i), 32);
  std::array<ValueId, 4> old_buf{}, new_buf{};
  for (unsigned i = 0; i < 4; ++i) {
    old_buf[i] = l.state("w.atomic_buf_old" + std::to_string(i), 32);
    new_buf[i] = l.state("w.atomic_buf_new" + std::to_string(i), 32);
  }
  const auto base_reg = l.address_state("w.atomic_buf_base", addr_bits);
  const auto op_addr_reg = l.address_state("w.atomic_buf_op_addr", addr_bits);
  const auto cache_reg = l.state("w.atomic_buf_cache", 4);
  const auto prot_reg = l.state("w.atomic_buf_prot", 3);
  const auto src_reg = p.source_bits ? l.state("w.atomic_buf_source", p.source_bits) : zero;
  const auto id_reg = p.id_bits ? l.state("w.atomic_buf_id", p.id_bits) : zero;
  const auto tag_reg = p.tag_bits ? l.state("w.atomic_buf_tag", p.tag_bits) : zero;
  const auto pair_tag_reg =
      p.pair_tag_bits ? l.state("w.atomic_buf_pair_tag", p.pair_tag_bits) : zero;
  const auto user_reg = p.user_bits ? l.state("w.atomic_buf_user", p.user_bits) : zero;
  const auto level_reg = p.level_bits ? l.state("w.atomic_buf_level", p.level_bits) : zero;
  const auto r_user_reg =
      p.response_user_bits ? l.state("w.atomic_buf_r_user", p.response_user_bits) : zero;
  const auto b_user_reg =
      p.response_user_bits ? l.state("w.atomic_buf_b_user", p.response_user_bits) : zero;

  const auto st_idle = l.eq(state, kIdle);
  const auto st_capture = l.eq(state, kCapture);
  const auto st_drain = l.eq(state, kDrain);
  const auto st_issue_read = l.eq(state, kIssueRead);
  const auto st_wait_read = l.eq(state, kWaitRead);
  const auto st_compute = l.eq(state, kCompute);
  const auto st_write = l.eq(state, kWrite);
  const auto st_answer = l.eq(state, kAnswer);

  // ---------------- Write request path (up_wreq -> engine or dn_wreq) ----------------
  const auto is_atomic_head = l.both(l.inv(w_in_pkt), l.inv(l.eq(up_wreq.at("atomic"), 0)));
  const auto pass_w = l.both(st_idle, l.inv(is_atomic_head));
  const auto up_w_ready =
      l.pick(st_capture, l.active(one),
             l.pick(st_idle, l.pick(is_atomic_head, l.active(one), dn_wreq_ready), zero));
  l.b.output("nl_wreq_ready", up_w_ready, "wreq", "ready");
  const auto up_w_take = l.both(up_wreq.at("valid"), up_w_ready);
  const auto atomic_start = l.both(l.both(st_idle, is_atomic_head), up_w_take);
  const auto atomic_cap = l.either(atomic_start, l.both(st_capture, up_w_take));
  const auto ord_w_take = l.both(pass_w, up_w_take);
  l.b.update(w_in_pkt, l.pick(ord_w_take, l.inv(up_wreq.at("last")), w_in_pkt));

  // Decode operand address, beat size, beat length, and ALU size at atomic_start.
  const auto in_op4 = l.b.slice(up_wreq.at("atomic"), 2, 4);
  const auto in_cmp_lo = l.eq(in_op4, static_cast<unsigned>(AtomicOp::CompareLow));
  const auto in_cmp_hi = l.eq(in_op4, static_cast<unsigned>(AtomicOp::CompareHigh));
  const auto in_cmp = l.either(in_cmp_lo, in_cmp_hi);
  const auto in_single = l.eq(up_wreq.at("length"), 0);
  const auto in_beats = l.plus(l.zext(l.fit(up_wreq.at("length"), 4), 6), l.num(6, 1));
  const auto in_total = l.shl(in_beats, up_wreq.at("size"), std::min(sizes - 1, 5U));
  const auto in_half = l.b.slice(in_total, 1, 5);
  const auto in_op_bytes = l.pick(in_cmp, in_half, l.b.slice(in_total, 0, 5));
  const auto in_alu_size =
      l.pick(l.eq(in_op_bytes, 1), l.num(3, 0),
             l.pick(l.eq(in_op_bytes, 2), l.num(3, 1),
                    l.pick(l.eq(in_op_bytes, 4), l.num(3, 2),
                           l.pick(l.eq(in_op_bytes, 8), l.num(3, 3), l.num(3, 4)))));
  const auto in_op_size = l.pick(l.both(in_cmp, in_single),
                                 l.minus(up_wreq.at("size"), l.num(3, 1)), up_wreq.at("size"));
  const auto in_op_len = l.pick(
      in_cmp,
      l.pick(in_single, l.num(p.packet_len_bits, 0),
             l.zext(l.b.slice(up_wreq.at("length"), 1, p.packet_len_bits - 1), p.packet_len_bits)),
      up_wreq.at("length"));
  const auto in_op_addr =
      l.pick(in_cmp_hi, l.either(up_wreq.at("address"), l.zext(in_half, addr_bits)),
             up_wreq.at("address"));

  // Latch atomic descriptor fields at atomic_start.
  l.b.update(op_reg, l.pick(atomic_start, up_wreq.at("atomic"), op_reg));
  l.b.update(alu_size_reg, l.pick(atomic_start, in_alu_size, alu_size_reg));
  l.b.update(op_size_reg, l.pick(atomic_start, in_op_size, op_size_reg));
  l.b.update(op_len_reg, l.pick(atomic_start, in_op_len, op_len_reg));
  l.b.update(w_size_reg, l.pick(atomic_start, up_wreq.at("size"), w_size_reg));
  l.b.update(base_reg, l.pick(atomic_start, up_wreq.at("address"), base_reg));
  l.b.update(op_addr_reg, l.pick(atomic_start, in_op_addr, op_addr_reg));
  l.b.update(cache_reg, l.pick(atomic_start, up_wreq.at("cache"), cache_reg));
  l.b.update(prot_reg, l.pick(atomic_start, up_wreq.at("protection"), prot_reg));
  if (p.source_bits)
    l.b.update(src_reg, l.pick(atomic_start, up_wreq.at("source"), src_reg));
  if (p.id_bits)
    l.b.update(id_reg, l.pick(atomic_start, up_wreq.at("id"), id_reg));
  if (p.tag_bits)
    l.b.update(tag_reg, l.pick(atomic_start, up_wreq.at("tag"), tag_reg));
  if (p.pair_tag_bits)
    l.b.update(pair_tag_reg, l.pick(atomic_start, up_wreq.at("pair_tag"), pair_tag_reg));
  if (p.user_bits)
    l.b.update(user_reg, l.pick(atomic_start, up_wreq.at("user"), user_reg));
  if (p.level_bits)
    l.b.update(level_reg, l.pick(atomic_start, up_wreq.at("level"), level_reg));
  // IHI 0022L A4.3 and A6.4.10: Device atomics need an atomic endpoint.
  const auto nonmodifiable = l.inv(l.b.slice(up_wreq.at("cache"), 1, 1));
  l.b.update(w_err_reg, l.either(l.pick(atomic_start, nonmodifiable, w_err_reg),
                                 l.both(atomic_cap, up_wreq.at("error"))));

  // Capture outbound container image bytes into op_buf[0..7] (lane-0 aligned).
  const auto cap_idx = l.pick(atomic_start, l.num(3, 0), beat);
  const auto cap_offset = l.b.slice(up_wreq.at("address"), 0, offset_bits);
  const unsigned cap_bits = std::min(data_bits, 256U);
  const auto cap_aligned = barrel_shr_bytes(l, up_wreq.at("data"), cap_offset, cap_bits);
  for (unsigned i = 0; i < 8; ++i) {
    const unsigned b_idx = i / words_per_beat;
    const unsigned w_off = i % words_per_beat;
    const auto hit = l.both(atomic_cap, l.eq(cap_idx, b_idx));
    const auto slice_val = l.b.slice(cap_aligned, w_off * 32, 32);
    l.b.update(op_buf[i], l.pick(hit, slice_val, op_buf[i]));
  }

  // ---------------- Read request path (up_rreq or engine AR -> dn_rreq) ----------------
  const auto returns_data = l.b.slice(op_reg, 0, 1);
  const auto eng_r_source = p.source_bits ? l.either(src_reg, l.num(p.source_bits, 1)) : zero;
  const auto eng_r_tag =
      p.tag_bits ? (p.pair_tag_bits ? l.fit(pair_tag_reg, p.tag_bits) : l.num(p.tag_bits, 0))
                 : zero;
  // The inner outlet carries one extra MSB on tag: 1 for the engine's internal read, 0 for
  // ordinary reads. This keeps AtomicStore internal reads disjoint from concurrent same-ID reads.
  const auto eng_dn_r_tag = p.tag_bits ? l.b.concat(one, eng_r_tag) : one;
  const auto ord_dn_r_tag = p.tag_bits ? l.b.concat(zero, up_rreq.at("tag")) : zero;
  const auto op_stride = l.pow2(op_size_reg, l.width(dn_rreq.at("count")), sizes - 1);
  const auto up_r_ready = l.both(l.inv(st_issue_read), dn_rreq_ready);
  l.b.output("nl_rreq_ready", up_r_ready, "rreq", "ready");
  const auto eng_ar_fire = l.both(st_issue_read, dn_rreq_ready);

  for (const auto &[sig, wire] : dn_rreq) {
    ValueId eng_val = l.num(l.width(wire), 0);
    if (sig == "valid")
      eng_val = one;
    else if (sig == "first" || sig == "last")
      eng_val = one;
    else if (sig == "address" || sig == "start_address")
      eng_val = op_addr_reg;
    else if (sig == "length")
      eng_val = op_len_reg;
    else if (sig == "size")
      eng_val = op_size_reg;
    else if (sig == "burst")
      eng_val = l.num(2, 1);
    else if (sig == "cache")
      eng_val = cache_reg;
    else if (sig == "protection")
      eng_val = prot_reg;
    else if (sig == "count")
      eng_val = op_stride;
    else if (sig == "source")
      eng_val = eng_r_source;
    else if (sig == "id")
      eng_val = id_reg;
    else if (sig == "tag")
      eng_val = eng_dn_r_tag;
    else if (sig == "user")
      eng_val = user_reg;
    else if (sig == "level")
      eng_val = p.level_bits ? l.fit(level_reg, l.width(wire)) : l.num(l.width(wire), 0);
    const auto pass_val = sig == "tag" ? ord_dn_r_tag : up_rreq.at(sig);
    drive(l, wire, l.pick(st_issue_read, eng_val, pass_val));
  }

  // ---------------- Read response path (dn_rrsp -> engine or up_rrsp) ----------------
  // Serialize R before B in ANSWER so joined response paths (p.interleave) never see simultaneous
  // wrsp.valid and rrsp.valid, and ordinary reads never interleave with engine answers.
  const auto eng_r_offer = l.both(st_answer, l.both(l.inv(r_sent_reg), l.inv(dn_r_mid)));
  const auto eng_b_offer =
      l.both(st_answer, l.both(l.inv(b_sent_reg), l.both(r_sent_reg, l.inv(dn_r_mid))));
  const auto eng_ans_own = l.either(eng_r_offer, eng_b_offer);

  const auto r_key_match = l.b.slice(dn_rrsp.at("tag"), p.tag_bits, 1);
  const auto dn_r_match = l.both(st_wait_read, r_key_match);
  const auto dn_r_is_mine = l.both(dn_r_match, dn_rrsp.at("valid"));
  const auto dn_r_ord_valid =
      l.both(dn_rrsp.at("valid"), l.both(l.inv(dn_r_match), l.inv(eng_ans_own)));

  const auto dn_r_ready = l.pick(dn_r_match, one, l.both(l.inv(eng_ans_own), up_rrsp_ready));
  drive(l, dn_rrsp.at("ready"), dn_r_ready);

  const auto dn_r_ord_take = l.both(dn_r_ord_valid, dn_r_ready);
  const auto eng_r_beat_take = dn_r_is_mine; // dn_r_ready == 1 when dn_r_is_mine
  const auto eng_r_done = l.both(eng_r_beat_take, dn_rrsp.at("last"));
  l.b.update(dn_r_mid, l.pick(dn_r_ord_take, l.inv(dn_rrsp.at("last")), dn_r_mid));

  // Capture old bytes from dn_rrsp into old_buf[0..3].
  const auto rd_offset = l.b.slice(dn_rrsp.at("address"), 0, offset_bits);
  const unsigned rd_bits = std::min(data_bits, 128U);
  const auto rd_aligned = barrel_shr_bytes(l, dn_rrsp.at("data"), rd_offset, rd_bits);
  for (unsigned i = 0; i < 4; ++i) {
    const unsigned b_idx = i / words_per_beat;
    const unsigned w_off = i % words_per_beat;
    const auto hit = l.both(eng_r_beat_take, l.eq(beat, b_idx));
    const auto slice_val = l.b.slice(rd_aligned, w_off * 32, 32);
    l.b.update(old_buf[i], l.pick(hit, slice_val, old_buf[i]));
  }
  // Preserve target DECERR (1) and SLVERR (2) across read beats (DECERR > SLVERR > OKAY).
  const auto r_is_decerr = l.eq(dn_rrsp.at("result"), 1);
  const auto r_is_ok = l.eq(dn_rrsp.at("result"), 0);
  const auto beat_r_code = l.pick(
      r_is_decerr, l.num(p.result_bits, 1),
      l.pick(r_is_ok, l.pick(dn_rrsp.at("error"), l.num(p.result_bits, 2), l.num(p.result_bits, 0)),
             dn_rrsp.at("result")));
  const auto next_read_res =
      l.pick(l.eq(beat_r_code, 1), l.num(p.result_bits, 1),
             l.pick(l.both(l.eq(read_res_reg, 0), l.inv(l.eq(beat_r_code, 0))), beat_r_code,
                    read_res_reg));
  if (p.response_user_bits)
    l.b.update(r_user_reg, l.pick(eng_r_beat_take, dn_rrsp.at("user"), r_user_reg));

  // ---------------- Compute phase (1-cycle ALU between registers) ----------------
  const auto old_lo = l.b.concat(old_buf[1], old_buf[0]);
  const auto old_hi = l.b.concat(old_buf[3], old_buf[2]);
  const auto arg_lo0 = l.b.concat(op_buf[1], op_buf[0]);
  const auto arg_lo1 = l.b.concat(op_buf[3], op_buf[2]);
  const auto arg_hi0_1b = l.zext(l.b.slice(op_buf[0], 8, 8), 64);
  const auto arg_hi0_2b = l.zext(l.b.slice(op_buf[0], 16, 16), 64);
  const auto arg_hi0_4b = l.zext(op_buf[1], 64);
  const auto arg_hi0_8b = l.b.concat(op_buf[3], op_buf[2]);
  const auto arg_hi0_16b = l.b.concat(op_buf[5], op_buf[4]);
  const auto arg_hi0 =
      l.pick(l.eq(alu_size_reg, 0), arg_hi0_1b,
             l.pick(l.eq(alu_size_reg, 1), arg_hi0_2b,
                    l.pick(l.eq(alu_size_reg, 2), arg_hi0_4b,
                           l.pick(l.eq(alu_size_reg, 3), arg_hi0_8b, arg_hi0_16b))));
  const auto arg_hi1 =
      l.pick(l.eq(alu_size_reg, 4), l.b.concat(op_buf[7], op_buf[6]), l.b.constant(64, 0));
  const auto alu =
      build_atomic_alu(l, l.b.slice(op_reg, 2, 4), l.b.slice(op_reg, 1, 1), alu_size_reg, old_lo,
                       old_hi, arg_lo0, arg_lo1, arg_hi0, arg_hi1);
  const auto will_write = l.both(l.inv(read_err), alu.do_write);
  l.b.update(new_buf[0], l.pick(st_compute, l.b.slice(alu.result_lo, 0, 32), new_buf[0]));
  l.b.update(new_buf[1], l.pick(st_compute, l.b.slice(alu.result_lo, 32, 32), new_buf[1]));
  l.b.update(new_buf[2], l.pick(st_compute, l.b.slice(alu.result_hi, 0, 32), new_buf[2]));
  l.b.update(new_buf[3], l.pick(st_compute, l.b.slice(alu.result_hi, 32, 32), new_buf[3]));
  l.b.update(do_write_reg,
             l.pick(atomic_start, zero, l.pick(st_compute, will_write, do_write_reg)));

  // ---------------- Write phase (engine AW+W -> dn_wreq, capture dn_wrsp) ----------------
  const auto eng_w_valid = l.both(st_write, l.inv(w_sent_all));
  const auto eng_w_fire = l.both(eng_w_valid, dn_wreq_ready);
  const auto eng_w_last = l.same(beat, l.fit(op_len_reg, 3));
  l.b.update(w_sent_all,
             l.pick(st_compute, zero, l.pick(l.both(eng_w_fire, eng_w_last), one, w_sent_all)));

  // Place a 128-bit buffer (4x32b words) onto the bus lanes at beat_addr.
  auto place_buf_word = [&](const std::array<ValueId, 4> &buf, ValueId beat_idx) -> ValueId {
    const auto op_off = l.b.slice(op_addr_reg, 0, offset_bits);
    if (data_bits == 32) {
      const auto w = l.by_index(l.b.slice(beat_idx, 0, 2), buf);
      return barrel_shl_bytes(l, w, op_off);
    }
    if (data_bits == 64) {
      const auto q =
          l.pick(l.b.slice(beat_idx, 0, 1), l.b.concat(buf[3], buf[2]), l.b.concat(buf[1], buf[0]));
      return barrel_shl_bytes(l, q, op_off);
    }
    const auto full128 = l.b.concat(l.b.concat(buf[3], buf[2]), l.b.concat(buf[1], buf[0]));
    const auto widened = data_bits == 128 ? full128 : l.zext(full128, data_bits);
    return barrel_shl_bytes(l, widened, op_off);
  };

  const auto beat_offset_addr =
      l.shl(l.zext(beat, addr_bits), op_size_reg, std::min(sizes - 1, 5U));
  const auto eng_beat_addr = l.plus(op_addr_reg, beat_offset_addr);
  // Byte strobes covering exactly the active operand bytes (all ones on multi-beat).
  auto mask_for = [&](unsigned nbytes) {
    const unsigned ones = std::min(nbytes, data_bytes);
    if (ones <= 64)
      return l.fit(
          l.b.constant(ones, ones == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << ones) - 1),
          data_bytes);
    return l.b.unary(Op::BitNot, l.num(data_bytes, 0), data_bytes);
  };
  const auto raw_be =
      l.pick(l.eq(alu_size_reg, 0), mask_for(1),
             l.pick(l.eq(alu_size_reg, 1), mask_for(2),
                    l.pick(l.eq(alu_size_reg, 2), mask_for(4),
                           l.pick(l.eq(alu_size_reg, 3), mask_for(8), mask_for(16)))));
  const auto eng_w_be = barrel_shl_bits(l, raw_be, l.b.slice(op_addr_reg, 0, offset_bits));
  const auto eng_w_data = place_buf_word(new_buf, beat);

  for (const auto &[sig, wire] : dn_wreq) {
    ValueId eng_val = l.num(l.width(wire), 0);
    if (sig == "valid")
      eng_val = eng_w_valid;
    else if (sig == "write")
      eng_val = one;
    else if (sig == "first")
      eng_val = l.eq(beat, 0);
    else if (sig == "last")
      eng_val = eng_w_last;
    else if (sig == "address")
      eng_val = eng_beat_addr;
    else if (sig == "start_address")
      eng_val = op_addr_reg;
    else if (sig == "length")
      eng_val = op_len_reg;
    else if (sig == "size")
      eng_val = op_size_reg;
    else if (sig == "burst")
      eng_val = l.num(2, 1);
    else if (sig == "cache")
      eng_val = cache_reg;
    else if (sig == "protection")
      eng_val = prot_reg;
    else if (sig == "count")
      eng_val = op_stride;
    else if (sig == "source")
      eng_val = src_reg;
    else if (sig == "id")
      eng_val = id_reg;
    else if (sig == "tag")
      eng_val = p.tag_bits ? l.b.concat(zero, tag_reg) : zero;
    else if (sig == "user")
      eng_val = user_reg;
    else if (sig == "level")
      eng_val = p.level_bits ? l.fit(level_reg, l.width(wire)) : l.num(l.width(wire), 0);
    else if (sig == "data")
      eng_val = eng_w_data;
    else if (sig == "be")
      eng_val = eng_w_be;
    else if (sig == "ends")
      eng_val = one;
    const auto pass_val = sig == "valid" ? l.both(pass_w, up_wreq.at("valid"))
                          : sig == "tag" ? (p.tag_bits ? l.b.concat(zero, up_wreq.at("tag")) : zero)
                                         : up_wreq.at(sig);
    drive(l, wire, l.pick(st_write, eng_val, pass_val));
  }

  // ---------------- Write response path (dn_wrsp -> engine or up_wrsp) ----------------
  const auto eng_b_take = l.both(l.both(st_write, w_sent_all), dn_wrsp.at("valid"));
  const auto dn_b_ready = l.pick(st_write, w_sent_all, l.both(l.inv(st_answer), up_wrsp_ready));
  drive(l, dn_wrsp.at("ready"), dn_b_ready);
  const auto dn_b_ord_take =
      l.both(l.both(l.inv(st_write), l.inv(st_answer)), l.both(dn_wrsp.at("valid"), dn_b_ready));

  const auto write_res_in =
      p.timeout_cycles && p.timeout_error_on_expiry
          ? l.pick(inner_failed, l.num(p.result_bits, 2), dn_wrsp.at("result"))
          : dn_wrsp.at("result");
  l.b.update(write_res_reg, l.pick(eng_b_take, write_res_in,
                                   l.pick(st_compute, l.num(p.result_bits, 0), write_res_reg)));
  if (p.response_user_bits)
    l.b.update(b_user_reg, l.pick(eng_b_take, dn_wrsp.at("user"), b_user_reg));

  // Read result code: upstream beat error -> SLVERR, target read preserves DECERR/SLVERR.
  l.b.update(read_res_reg, l.pick(atomic_start, l.num(p.result_bits, 0),
                                  l.pick(l.both(st_drain, w_err_reg), l.num(p.result_bits, 2),
                                         l.pick(eng_r_beat_take, next_read_res, read_res_reg))));

  // ---------------- Answer phase (up_wrsp and up_rrsp) ----------------
  const auto eng_b_fire = l.both(eng_b_offer, up_wrsp_ready);
  const auto eng_r_fire = l.both(eng_r_offer, up_rrsp_ready);
  const auto eng_r_ans_last = l.same(beat, l.fit(op_len_reg, 3));
  const auto eng_r_ans_done = l.both(eng_r_fire, eng_r_ans_last);

  const auto b_finished = l.either(b_sent_reg, eng_b_fire);
  const auto r_finished = l.either(r_sent_reg, eng_r_ans_done);
  const auto answer_done = l.both(st_answer, l.both(b_finished, r_finished));

  l.b.update(b_sent_reg, l.pick(st_compute, zero,
                                l.pick(l.both(st_drain, w_err_reg), zero,
                                       l.pick(eng_b_fire, one, b_sent_reg))));
  l.b.update(r_sent_reg, l.pick(st_compute, l.inv(returns_data),
                                l.pick(l.both(st_drain, w_err_reg), l.inv(returns_data),
                                       l.pick(eng_r_ans_done, one, r_sent_reg))));

  // Drive up_wrsp outputs. Per IHI 0022 A6.4.8, both R and B carry any read or write error code.
  const auto b_res_out = l.pick(read_err, read_res_reg, write_res_reg);
  const auto w_stride_out = l.pow2(w_size_reg, l.width(dn_wrsp.at("count")), sizes - 1);
  for (const auto &[sig, inner_val] : dn_wrsp) {
    if (sig == "ready" || (sig == "tag" && !p.tag_bits))
      continue;
    const unsigned out_w = sig == "tag" ? p.tag_bits : l.width(inner_val);
    ValueId eng_val = l.num(out_w, 0);
    if (sig == "valid")
      eng_val = eng_b_offer;
    else if (sig == "first" || sig == "last")
      eng_val = one;
    else if (sig == "address")
      eng_val = base_reg;
    else if (sig == "count")
      eng_val = w_stride_out;
    else if (sig == "result")
      eng_val = b_res_out;
    else if (sig == "source")
      eng_val = src_reg;
    else if (sig == "id")
      eng_val = id_reg;
    else if (sig == "tag")
      eng_val = tag_reg;
    else if (sig == "user")
      eng_val = l.pick(do_write_reg, b_user_reg, l.num(out_w, 0));
    else if (sig == "level")
      eng_val = p.level_bits ? l.fit(level_reg, out_w) : l.num(out_w, 0);
    const auto ord_val = sig == "valid"
                             ? l.both(l.both(l.inv(st_write), l.inv(st_answer)), inner_val)
                         : sig == "tag" ? l.b.slice(inner_val, 0, p.tag_bits)
                                        : inner_val;
    l.b.output("nl_wrsp_" + sig, l.pick(st_answer, eng_val, ord_val), "wrsp", sig);
  }

  // Drive up_rrsp outputs.
  const auto r_res_out = b_res_out;
  const auto ans_err = l.inv(l.eq(r_res_out, 0));
  const auto eng_r_data = l.pick(ans_err, l.num(data_bits, 0), place_buf_word(old_buf, beat));
  for (const auto &[sig, inner_val] : dn_rrsp) {
    if (sig == "ready" || (sig == "tag" && !p.tag_bits))
      continue;
    const unsigned out_w = sig == "tag" ? p.tag_bits : l.width(inner_val);
    ValueId eng_val = l.num(out_w, 0);
    if (sig == "valid")
      eng_val = one;
    else if (sig == "first")
      eng_val = l.eq(beat, 0);
    else if (sig == "last")
      eng_val = eng_r_ans_last;
    else if (sig == "address")
      eng_val = eng_beat_addr;
    else if (sig == "count")
      eng_val = op_stride;
    else if (sig == "data")
      eng_val = eng_r_data;
    else if (sig == "result")
      eng_val = r_res_out;
    else if (sig == "source")
      eng_val = eng_r_source;
    else if (sig == "id")
      eng_val = id_reg;
    else if (sig == "tag")
      eng_val = eng_r_tag;
    else if (sig == "user")
      eng_val = r_user_reg;
    else if (sig == "level")
      eng_val = p.level_bits ? l.fit(level_reg, out_w) : l.num(out_w, 0);
    const auto ord_val = sig == "valid" ? dn_r_ord_valid
                         : sig == "tag" ? l.b.slice(inner_val, 0, p.tag_bits)
                                        : inner_val;
    l.b.output("nl_rrsp_" + sig, l.pick(eng_r_offer, eng_val, ord_val), "rrsp", sig);
  }

  // Hint pass-throughs and read_tail synchronization for p.merged.
  if (dn_read_tail)
    drive(l, *dn_read_tail, l.either(l.both(*up_read_tail, l.inv(eng_r_ans_done)), eng_r_done));
  if (dn_cut)
    l.b.output("nl_hint_cut", l.pick(eng_r_offer, zero, *dn_cut), "hint", "cut");
  if (dn_wrap_end)
    l.b.output("nl_hint_wrap_end", l.pick(eng_r_offer, one, *dn_wrap_end), "hint", "wrap_end");
  if (dn_resp_flow || dn_w_resp_flow || dn_r_resp_flow) {
    const unsigned flow_w = l.width(
        dn_resp_flow ? *dn_resp_flow : (dn_w_resp_flow ? *dn_w_resp_flow : *dn_r_resp_flow));
    const auto eng_flow =
        p.mappings.empty() && p.stripes.empty()
            ? l.num(flow_w, 0)
            : mapping_decode::flow(l, base_reg, addr_bits, p.mappings, p.stripes, flow_w);
    if (dn_resp_flow)
      l.b.output("nl_hint_response_flow",
                 l.pick(l.either(eng_b_offer, eng_r_offer), eng_flow, *dn_resp_flow), "hint",
                 "response_flow");
    if (dn_w_resp_flow)
      l.b.output("nl_hint_w_response_flow", l.pick(eng_b_offer, eng_flow, *dn_w_resp_flow), "hint",
                 "w_response_flow");
    if (dn_r_resp_flow)
      l.b.output("nl_hint_r_response_flow", l.pick(eng_r_offer, eng_flow, *dn_r_resp_flow), "hint",
                 "r_response_flow");
  }

  // Rebind lifecycle anchors for exchange composition checks.
  l.bindings["w.head"] = l.both(up_w_take, up_wreq.at("first"));
  if (l.bindings.contains("pool.write_ok"))
    l.bindings["pool.write_ok"] = l.both(st_idle, l.bindings.at("pool.write_ok"));
  if (l.bindings.contains("r.response_last") &&
      l.b.ir.values.at(l.bindings.at("r.response_last").index).op != Op::State)
    l.bindings["r.response_last"] =
        l.pick(eng_r_offer, eng_r_ans_last, l.bindings.at("r.response_last"));

  // ---------------- In-flight write counter + beat counter + FSM ----------------
  const auto ord_w_start = l.both(ord_w_take, up_wreq.at("first"));
  l.b.update(in_flight_w, l.pick(l.same(ord_w_start, dn_b_ord_take), in_flight_w,
                                 l.pick(ord_w_start, l.inc(in_flight_w), l.dec(in_flight_w))));

  const auto drain_clear = l.eq(in_flight_w, 0);

  // Beat index updates across CAPTURE, WAIT_READ, WRITE, and ANSWER.
  const auto beat_reset = l.either(l.either(eng_ar_fire, st_compute),
                                   l.either(eng_b_take, l.both(st_drain, w_err_reg)));
  const auto beat_step = l.either(l.both(st_capture, up_w_take),
                                  l.either(eng_r_beat_take, l.either(eng_w_fire, eng_r_fire)));
  l.b.update(beat, l.pick(atomic_start, l.num(3, 1),
                          l.pick(beat_reset, l.num(3, 0), l.pick(beat_step, l.inc(beat), beat))));

  // Next FSM state.
  const auto next_idle =
      l.pick(atomic_start, l.pick(up_wreq.at("last"), l.num(3, kDrain), l.num(3, kCapture)),
             l.num(3, kIdle));
  const auto next_capture =
      l.pick(l.both(up_w_take, up_wreq.at("last")), l.num(3, kDrain), l.num(3, kCapture));
  const auto next_drain = l.pick(
      drain_clear, l.pick(w_err_reg, l.num(3, kAnswer), l.num(3, kIssueRead)), l.num(3, kDrain));
  const auto next_issue_read = l.pick(eng_ar_fire, l.num(3, kWaitRead), l.num(3, kIssueRead));
  const auto next_wait_read = l.pick(eng_r_done, l.num(3, kCompute), l.num(3, kWaitRead));
  const auto next_compute = l.pick(will_write, l.num(3, kWrite), l.num(3, kAnswer));
  const auto next_write = l.pick(eng_b_take, l.num(3, kAnswer), l.num(3, kWrite));
  const auto next_answer = l.pick(answer_done, l.num(3, kIdle), l.num(3, kAnswer));

  const std::array<ValueId, 8> next_states{next_idle,       next_capture,   next_drain,
                                           next_issue_read, next_wait_read, next_compute,
                                           next_write,      next_answer};
  l.b.update(state, l.by_index(state, next_states));

  // Verify every internal placeholder was driven.
  if (std::ranges::any_of(wires,
                          [&](ValueId w) { return l.b.ir.values.at(w.index).op == Op::Constant; }))
    return Result<NodeHardware>::failure(
        Diagnostic{"NCL_INTERNAL_IR",
                   outlet.ir.name,
                   "Atomic engine wrapper left an internal signal unconnected",
                   std::nullopt,
                   {}});

  return l.finish_wired(outlet.ir.name);
}

} // namespace nocloom::detail
