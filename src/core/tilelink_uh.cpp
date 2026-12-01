#include "tilelink_uh.hpp"
#include "atomic.hpp"
#include "tilelink.hpp"
#include <algorithm>
#include <bit>

namespace nocloom::detail {
using logic::Fields;
TileLinkUhIngress::TileLinkUhIngress(logic::Logic &logic, const Axi4InitiatorProfile &profile)
    : l(logic), p(profile), word_size(std::countr_zero(p.data_bits / 8)),
      atomics(p.axi5_ports.atomic) {
  for (const auto &[name, bits] :
       std::vector<std::pair<std::string, unsigned>>{{"opcode", 3},
                                                     {"param", 3},
                                                     {"size", p.tl_size_bits},
                                                     {"address", p.address_bits},
                                                     {"mask", p.data_bits / 8},
                                                     {"data", p.data_bits},
                                                     {"corrupt", 1},
                                                     {"valid", 1}})
    a[name] = l.in("tl", "a_" + name, bits);
  a["source"] = p.tl_source_bits ? l.in("tl", "a_source", p.tl_source_bits) : l.bit(0);
  collecting = l.state("tl.collecting", 1);
  collect_local = l.state("tl.collect_local", 1);
  collect_slot = l.state("tl.collect_slot", 6);
  a_left = l.state("tl.a_left", 14);
  writer = l.state("tl.writer", 1);
  aw_pending = l.state("tl.aw_pending", 1);
  ar_pending = l.state("tl.ar_pending", 1);
  w_left = l.state("tl.w_left", 11);
  child_left = l.state("tl.child_left", 9);
  read_left = l.state("tl.read_left", 11);
  q_count = l.state("tl.q_count", 2);
  q_head = l.state("tl.q_head", 1);
  q_tail = l.state("tl.q_tail", 1);
  owner = l.state("tl.owner", 1);
  owner_slot = l.state("tl.owner_slot", 6);
  full = l.state("tl.full", 1);
  d_ready = l.in("tl", "d_ready", 1);
  d_take = l.bind("tl.d_take", l.both(full, d_ready));
  for (const auto &[name, bits] : std::vector<std::pair<std::string, unsigned>>{
           {"slot", 6}, {"address", p.address_bits}, {"size", 3}, {"len", p.axi_len_bits}}) {
    wr[name] = l.state("tl.wr." + name, bits);
    rd[name] = l.state("tl.rd." + name, bits);
  }
  for (unsigned k = 0; k < 2; ++k) {
    const auto key = "tl.q" + std::to_string(k);
    queue.push_back({{"data", l.state(key + ".data", p.data_bits)},
                     {"mask", l.state(key + ".mask", p.data_bits / 8)}});
  }
  for (unsigned k = 0; k < p.tl_message_slots; ++k) {
    Fields slot;
    for (const auto &[name, bits] :
         std::vector<std::pair<std::string, unsigned>>{{"busy", 1},
                                                       {"source", std::max(1U, p.tl_source_bits)},
                                                       {"size", p.tl_size_bits},
                                                       {"opcode", 3},
                                                       {"local", 1},
                                                       {"denied", 1},
                                                       {"error", 1},
                                                       {"a_done", 1},
                                                       {"w_done", 1},
                                                       {"issued", 3},
                                                       {"done", 3},
                                                       {"total", 3},
                                                       {"d_left", 14}})
      slot[name] = l.state("tl.slot" + std::to_string(k) + "." + name, bits);
    if (atomics)
      slot["atomic"] = l.state("tl.slot" + std::to_string(k) + ".atomic", 1);
    slots.push_back(slot);
  }
  if (atomics) {
    // The write code of the message in service. One atomic message is in flight: its returned
    // beats wait here for the write response, at most 8 bytes.
    atomic_code = l.state("tl.atomic.code", atomic_code_bits);
    hold_data = l.state("tl.atomic.data", 64);
    hold_error = l.state("tl.atomic.error", word_size == 2 ? 2 : 1);
    hold_done = l.state("tl.atomic.done", 1);
    if (word_size == 2) {
      atomic_wait = l.state("tl.atomic.wait", 1);
      hold_count = l.state("tl.atomic.count", 1);
      hold_sent = l.state("tl.atomic.sent", 1);
    }
    // Replaced in finish(): the R beat at the engine face belongs to the atomic message.
    r_atomic = l.num(1, 0);
  }
  for (const auto &[name, bits] :
       std::vector<std::pair<std::string, unsigned>>{{"source", std::max(1U, p.tl_source_bits)},
                                                     {"size", p.tl_size_bits},
                                                     {"opcode", 3},
                                                     {"denied", 1},
                                                     {"corrupt", 1},
                                                     {"data", p.data_bits}})
    d[name] = l.state("tl.d_" + name, bits);
  admission();
  continuation();
  request_fields();
}
ValueId TileLinkUhIngress::select(const std::string &field, ValueId index) {
  auto result = l.num(l.width(slots.front().at(field)), 0);
  for (unsigned k = 0; k < slots.size(); ++k)
    result = l.pick(l.eq(index, k), slots[k].at(field), result);
  return result;
}
ValueId TileLinkUhIngress::select_atomic(ValueId index) {
  auto result = l.bit(0);
  for (unsigned k = 0; k < slots.size(); ++k)
    result = l.pick(l.eq(index, k), slots[k].at("atomic"), result);
  return result;
}
// The byte lanes of the offered message's first beat (TileLink 1.8.1 section 4.5).
ValueId TileLinkUhIngress::lane_mask() {
  if (word_size == 3)
    return tilelink_mask64(l, a.at("address"), a.at("size"));
  const auto lane = l.b.slice(a.at("address"), 0, 2);
  auto byte_mask = l.num(4, 1);
  for (unsigned k = 1; k < 4; ++k)
    byte_mask = l.pick(l.eq(lane, k), l.num(4, 1U << k), byte_mask);
  return l.pick(l.eq(a.at("size"), 0), byte_mask,
                l.pick(l.eq(a.at("size"), 1),
                       l.pick(l.b.slice(a.at("address"), 1, 1), l.num(4, 12), l.num(4, 3)),
                       l.num(4, 15)));
}
ValueId TileLinkUhIngress::beat_count(ValueId size) {
  return l.per_size(size, (1U << p.tl_size_bits) - 1, [&](unsigned n) {
    return l.num(14, n <= word_size ? 1 : 1U << (n - word_size));
  });
}
ValueId TileLinkUhIngress::multibeat(ValueId size) {
  return word_size == 2 ? l.inv(l.below(size, l.num(p.tl_size_bits, 3)))
                        : l.below(l.num(p.tl_size_bits, word_size), size);
}
void TileLinkUhIngress::admission() {
  write = l.either(l.eq(a.at("opcode"), 0), l.eq(a.at("opcode"), 1));
  const auto get = l.eq(a.at("opcode"), 4);
  data_response = l.either(get, l.either(l.eq(a.at("opcode"), 2), l.eq(a.at("opcode"), 3)));
  beats = beat_count(a.at("size"));
  legal = l.both(l.either(write, get),
                 l.inv(l.below(l.num(p.tl_size_bits, std::bit_width(p.tl_max_transfer_bytes) - 1),
                               a.at("size"))));
  const auto aligned = l.per_size(a.at("size"), (1U << p.tl_size_bits) - 1, [&](unsigned n) {
    return n == 0               ? l.bit(1)
           : n > p.address_bits ? l.bit(0)
                                : l.eq(l.b.slice(a.at("address"), 0, n), 0);
  });
  legal = l.both(legal, aligned);
  plain_legal = legal;
  if (atomics) {
    // ArithmeticData (MIN, MAX, MINU, MAXU, ADD) and LogicalData (XOR, OR, AND, SWAP) of 1, 2, 4
    // or 8 bytes, aligned, with every byte of the operand selected and no corrupt beat
    // (TileLink 1.8.1 sections 8.2.1 and 8.2.2).
    const auto logical = l.eq(a.at("opcode"), 3);
    atomic_message = l.either(l.eq(a.at("opcode"), 2), logical);
    const auto param_ok =
        l.pick(logical, l.below(a.at("param"), l.num(3, 4)), l.below(a.at("param"), l.num(3, 5)));
    const unsigned top =
        std::min(3U, static_cast<unsigned>(std::bit_width(p.tl_max_transfer_bytes)) - 1);
    const auto size_ok = l.inv(l.below(l.num(p.tl_size_bits, top), a.at("size")));
    lanes = lane_mask();
    atomic_legal =
        l.every(std::vector<ValueId>{atomic_message, param_ok, size_ok, aligned,
                                     l.same(a.at("mask"), lanes), l.inv(a.at("corrupt"))});
    atomic_single = word_size == 2 ? l.below(a.at("size"), l.num(p.tl_size_bits, 3)) : l.bit(1);
    legal = l.either(legal, atomic_legal);
  }
  std::vector<ValueId> available, duplicate, reads, long_reads, atomic_slots;
  free_slot = l.num(6, 0);
  for (unsigned k = 0; k < slots.size(); ++k) {
    const auto &s = slots[k];
    available.push_back(l.inv(s.at("busy")));
    duplicate.push_back(l.both(s.at("busy"), l.same(s.at("source"), a.at("source"))));
    auto read = l.both(s.at("busy"), l.both(l.inv(s.at("local")), l.eq(s.at("opcode"), 1)));
    if (atomics) {
      // The returned beats of an atomic message leave the read path by their ID.
      read = l.both(read, l.inv(s.at("atomic")));
      atomic_slots.push_back(l.both(s.at("busy"), s.at("atomic")));
    }
    reads.push_back(read);
    long_reads.push_back(l.both(read, multibeat(s.at("size"))));
  }
  if (atomics)
    atomic_busy = l.any(atomic_slots);
  for (unsigned k = static_cast<unsigned>(slots.size()); k-- > 0;)
    free_slot = l.pick(available[k], l.num(6, k), free_slot);
  const auto blocked_read =
      l.both(get, l.either(l.any(long_reads), l.both(multibeat(a.at("size")), l.any(reads))));
  const auto long_response =
      l.both(l.eq(select("opcode", owner_slot), 1), multibeat(select("size", owner_slot)));
  const auto locked = l.both(owner, long_response);
  const auto room = l.inv(l.eq(q_count, 2));
  std::vector<ValueId> head{l.any(available),    l.inv(l.any(duplicate)),
                            l.inv(ar_pending),   l.inv(locked),
                            l.inv(blocked_read), l.inv(l.both(write, writer))};
  // An atomic message uses the write path, and waits for the atomic message before it.
  if (atomics)
    head.push_back(l.inv(l.both(atomic_message, l.either(writer, atomic_busy))));
  const auto head_ready = l.every(head);
  const auto ready = l.active(l.pick(collecting, l.either(collect_local, room), head_ready));
  l.out("tl", "a_ready", ready);
  take = l.bind("tl.a_take", l.both(a.at("valid"), ready));
  first = l.both(take, l.inv(collecting));
}
void TileLinkUhIngress::continuation() {
  const auto has_data = l.below(a.at("opcode"), l.num(3, 4));
  const auto more = l.both(has_data, l.inv(l.eq(beats, 1)));
  const auto tail = l.both(l.both(take, collecting), l.eq(a_left, 1));
  l.b.update(collecting, l.pick(first, more, l.pick(tail, l.bit(0), collecting)));
  l.b.update(collect_local, l.pick(first, l.inv(legal), collect_local));
  l.b.update(collect_slot, l.pick(first, free_slot, collect_slot));
  l.b.update(a_left,
             l.pick(first, l.dec(beats), l.pick(l.both(take, collecting), l.dec(a_left), a_left)));
  auto first_push = l.both(legal, write);
  auto later_push = l.inv(collect_local);
  auto data = a.at("data");
  if (atomics) {
    first_push = l.either(first_push, atomic_legal);
    atomic_go = l.both(first, l.both(atomic_legal, atomic_single));
    atomic_fail = l.bit(0);
    if (word_size == 2) {
      // The second beat of an 8-byte operand: a corrupt beat or a partial mask ends the message
      // without network access, else the write starts with both beats.
      const auto second = l.both(l.both(take, collecting), atomic_wait);
      const auto bad = l.either(a.at("corrupt"), l.inv(l.eq(a.at("mask"), 15)));
      atomic_fail = l.both(second, bad);
      atomic_go = l.either(atomic_go, l.both(second, l.inv(bad)));
      later_push = l.both(later_push, l.inv(l.both(atomic_wait, bad)));
      l.b.update(atomic_wait, l.pick(first, l.both(atomic_legal, l.inv(atomic_single)),
                                     l.pick(l.both(take, collecting), l.bit(0), atomic_wait)));
    }
    l.bind("tl.atomic_go", atomic_go);
    // AND travels as CLR of the inverted operand: old AND NOT (NOT value).
    const auto invert = l.both(l.eq(a.at("opcode"), 3), l.eq(a.at("param"), 2));
    data = l.pick(invert, l.b.unary(Op::BitNot, data, p.data_bits), data);
  }
  const auto push = l.both(take, l.pick(collecting, later_push, first_push));
  l.bind("tl.w_push", push);
  const auto mask = atomics ? lanes : lane_mask();
  const auto strobe =
      l.pick(a.at("corrupt"), l.num(p.data_bits / 8, 0), l.both(a.at("mask"), mask));
  for (unsigned k = 0; k < queue.size(); ++k) {
    const auto enable = l.both(push, l.eq(q_tail, k));
    l.b.update(queue[k].at("data"), l.pick(enable, data, queue[k].at("data")));
    l.b.update(queue[k].at("mask"), l.pick(enable, strobe, queue[k].at("mask")));
  }
  l.b.update(q_tail, l.pick(push, l.inv(q_tail), q_tail));
}
void TileLinkUhIngress::request_fields() {
  const auto start_write = l.both(first, l.both(plain_legal, write));
  const auto start_read = l.both(first, l.both(plain_legal, l.inv(write)));
  l.bind("tl.start_write", start_write);
  l.bind("tl.start_read", start_read);
  for (const auto &[channel, fields, valid] : std::vector<std::tuple<std::string, Fields, ValueId>>{
           {"aw", wr, aw_pending}, {"ar", rd, ar_pending}}) {
    inputs[channel + "valid"] = valid;
    inputs[channel + "id"] = l.fit(fields.at("slot"), std::max(1U, p.id_bits));
    inputs[channel + "addr"] = fields.at("address");
    inputs[channel + "len"] = fields.at("len");
    inputs[channel + "size"] = fields.at("size");
    inputs[channel + "burst"] = l.num(2, 1);
    inputs[channel + "cache"] = l.num(4, 0);
    inputs[channel + "prot"] = l.num(3, 2);
    inputs[channel + "lock"] = l.bit(0);
  }
  inputs["wvalid"] = l.both(writer, l.both(l.inv(aw_pending), l.inv(l.eq(q_count, 0))));
  inputs["wdata"] = l.pick(q_head, queue[1].at("data"), queue[0].at("data"));
  inputs["wstrb"] = l.pick(q_head, queue[1].at("mask"), queue[0].at("mask"));
  inputs["wlast"] = l.eq(child_left, 1);
  inputs["bready"] = l.active(l.bit(1));
  if (!atomics) {
    inputs["rready"] = l.active(
        l.every(std::vector<ValueId>{owner, l.inv(full), l.eq(select("opcode", owner_slot), 1),
                                     l.inv(select("local", owner_slot))}));
    return;
  }
  // AWATOP of the write in service: zero for a Put.
  std::vector<ValueId> arithmetic, logical;
  for (const unsigned code : {0x25U, 0x24U, 0x27U, 0x26U, 0x20U, 0x20U, 0x20U, 0x20U})
    arithmetic.push_back(l.num(atomic_code_bits, code)); // MIN, MAX, MINU, MAXU, ADD
  for (const unsigned code : {0x22U, 0x23U, 0x21U, 0x30U, 0x22U, 0x23U, 0x21U, 0x30U})
    logical.push_back(l.num(atomic_code_bits, code)); // XOR, OR, AND as CLR, SWAP
  const auto code = l.pick(l.eq(a.at("opcode"), 3), l.by_index(a.at("param"), logical),
                           l.by_index(a.at("param"), arithmetic));
  l.b.update(atomic_code, l.pick(l.both(first, atomic_legal), code,
                                 l.pick(start_write, l.num(atomic_code_bits, 0), atomic_code)));
  inputs["awatop"] = atomic_code;
  // TileLink atomics have no AxCACHE. Use Normal Non-cacheable for their AXI request.
  inputs["awcache"] = l.pick(l.eq(atomic_code, 0), l.num(4, 0), l.num(4, 2));
  // A read beat goes to the D owner. A returned beat of the atomic message is stored at once, so
  // that it never holds the write response behind it.
  r_get_ready = l.every(
      std::vector<ValueId>{owner, l.inv(full), l.eq(select("opcode", owner_slot), 1),
                           l.inv(select("local", owner_slot)), l.inv(select_atomic(owner_slot))});
  inputs["rready"] = l.active(l.either(r_atomic, r_get_ready));
}
void TileLinkUhIngress::descriptor(const Fields &fields, ValueId start, ValueId advance) {
  const auto size = l.pick(word_size == 2 ? l.below(a.at("size"), l.num(p.tl_size_bits, 3))
                                          : l.inv(multibeat(a.at("size"))),
                           l.fit(a.at("size"), 3), l.num(3, word_size));
  const auto length = l.fit(l.dec(l.lesser(beats, l.num(14, 256))), p.axi_len_bits);
  const Fields next{
      {"slot", free_slot}, {"address", a.at("address")}, {"size", size}, {"len", length}};
  for (const auto &[name, value] : fields) {
    const auto stepped =
        name == "address"
            ? l.plus(value, l.num(p.address_bits,
                                  p.address_bits > word_size + 8 ? 1U << (word_size + 8) : 0))
            : value;
    l.b.update(value, l.pick(start, next.at(name), l.pick(advance, stepped, value)));
  }
}
void TileLinkUhIngress::child_issue(const Fields &outputs) {
  aw_fire = l.both(aw_pending, outputs.at("awready"));
  ar_fire = l.both(ar_pending, outputs.at("arready"));
  w_pop = l.both(inputs.at("wvalid"), outputs.at("wready"));
  last_w = l.both(w_pop, l.eq(w_left, 1));
  const auto start_write = l.bindings.at("tl.start_write");
  const auto start_read = l.bindings.at("tl.start_read");
  const auto next_write = l.both(w_pop, l.both(l.eq(child_left, 1), l.inv(last_w)));
  const auto next_read = l.both(ar_fire, l.below(l.num(11, 256), read_left));
  if (atomics) {
    // The descriptor is taken with the first beat. The write starts when every beat is here.
    descriptor(wr, l.either(start_write, l.both(first, atomic_legal)), next_write);
    descriptor(rd, start_read, next_read);
    l.b.update(read_left, l.pick(start_read, l.fit(beats, 11),
                                 l.pick(ar_fire, l.minus(read_left, l.num(11, 256)), read_left)));
    const auto begin = l.either(start_write, atomic_go);
    const auto pair = word_size == 2 ? l.inv(l.both(first, atomic_legal)) : l.bit(0);
    l.b.update(aw_pending, l.pick(l.either(begin, next_write), l.bit(1),
                                  l.pick(aw_fire, l.bit(0), aw_pending)));
    l.b.update(ar_pending, l.pick(l.either(start_read, next_read), l.bit(1),
                                  l.pick(ar_fire, l.bit(0), ar_pending)));
    l.b.update(writer, l.pick(begin, l.bit(1), l.pick(last_w, l.bit(0), writer)));
    l.b.update(w_left,
               l.pick(atomic_go, l.pick(pair, l.num(11, 2), l.num(11, 1)),
                      l.pick(start_write, l.fit(beats, 11), l.pick(w_pop, l.dec(w_left), w_left))));
    l.b.update(child_left, l.pick(atomic_go, l.pick(pair, l.num(9, 2), l.num(9, 1)),
                                  l.pick(start_write, l.fit(l.lesser(beats, l.num(14, 256)), 9),
                                         l.pick(next_write, l.num(9, 256),
                                                l.pick(w_pop, l.dec(child_left), child_left)))));
    const auto push = l.bindings.at("tl.w_push");
    // A refused second beat drops the stored first beat.
    l.b.update(q_count, l.pick(atomic_fail, l.num(2, 0),
                               l.pick(push, l.pick(w_pop, q_count, l.inc(q_count)),
                                      l.pick(w_pop, l.dec(q_count), q_count))));
    l.b.update(q_head, l.pick(atomic_fail, q_tail, l.pick(w_pop, l.inv(q_head), q_head)));
    return;
  }
  descriptor(wr, start_write, next_write);
  descriptor(rd, start_read, next_read);
  l.b.update(read_left, l.pick(start_read, l.fit(beats, 11),
                               l.pick(ar_fire, l.minus(read_left, l.num(11, 256)), read_left)));
  l.b.update(aw_pending, l.pick(l.either(start_write, next_write), l.bit(1),
                                l.pick(aw_fire, l.bit(0), aw_pending)));
  l.b.update(ar_pending, l.pick(l.either(start_read, next_read), l.bit(1),
                                l.pick(ar_fire, l.bit(0), ar_pending)));
  l.b.update(writer, l.pick(start_write, l.bit(1), l.pick(last_w, l.bit(0), writer)));
  l.b.update(w_left, l.pick(start_write, l.fit(beats, 11), l.pick(w_pop, l.dec(w_left), w_left)));
  l.b.update(child_left, l.pick(start_write, l.fit(l.lesser(beats, l.num(14, 256)), 9),
                                l.pick(next_write, l.num(9, 256),
                                       l.pick(w_pop, l.dec(child_left), child_left))));
  const auto push = l.bindings.at("tl.w_push");
  l.b.update(q_count, l.pick(push, l.pick(w_pop, q_count, l.inc(q_count)),
                             l.pick(w_pop, l.dec(q_count), q_count)));
  l.b.update(q_head, l.pick(w_pop, l.inv(q_head), q_head));
}
void TileLinkUhIngress::child_response(const Fields &outputs) {
  b_fire = l.both(outputs.at("bvalid"), inputs.at("bready"));
  if (atomics) {
    const auto rid = p.id_bits ? outputs.at("rid") : l.bit(0);
    const auto returned = l.both(outputs.at("rvalid"), select_atomic(l.fit(rid, 6)));
    l.b.ir.values.at(r_atomic.index) = {1, Op::BitOr, {returned, l.bit(0), {}}};
    r_atomic_fire = l.both(l.reset, returned);
    r_fire = l.both(l.both(outputs.at("rvalid"), l.active(r_get_ready)), l.inv(returned));
    // The returned beats in order, with the result of each one.
    const auto failed = l.inv(l.eq(outputs.at("rresp"), 0));
    const auto start = l.both(first, atomic_legal);
    if (word_size == 3) {
      l.b.update(hold_data, l.pick(r_atomic_fire, outputs.at("rdata"), hold_data));
      l.b.update(hold_error, l.pick(r_atomic_fire, failed, hold_error));
    } else {
      const auto low = l.both(r_atomic_fire, l.inv(hold_count));
      const auto high = l.both(r_atomic_fire, hold_count);
      l.b.update(hold_data,
                 l.b.concat(l.pick(high, outputs.at("rdata"), l.b.slice(hold_data, 32, 32)),
                            l.pick(low, outputs.at("rdata"), l.b.slice(hold_data, 0, 32))));
      l.b.update(hold_error, l.b.concat(l.pick(high, failed, l.b.slice(hold_error, 1, 1)),
                                        l.pick(low, failed, l.b.slice(hold_error, 0, 1))));
      l.b.update(hold_count,
                 l.pick(start, l.bit(0), l.pick(r_atomic_fire, l.inv(hold_count), hold_count)));
    }
    l.b.update(hold_done, l.pick(start, l.bit(0),
                                 l.either(hold_done, l.both(r_atomic_fire, outputs.at("rlast")))));
  } else {
    r_fire = l.both(outputs.at("rvalid"), inputs.at("rready"));
  }
  l.bind("wr.b_take", b_fire);
}
void TileLinkUhIngress::d_select(const Fields &outputs) {
  const auto rid = p.id_bits ? outputs.at("rid") : l.bit(0);
  std::vector<ValueId> eligible;
  auto selected = l.num(6, 0);
  for (unsigned k = 0; k < slots.size(); ++k) {
    const auto &s = slots[k];
    const auto read = l.both(l.eq(s.at("opcode"), 1), l.both(outputs.at("rvalid"), l.eq(rid, k)));
    const auto written = l.both(s.at("w_done"), l.both(l.same(s.at("issued"), s.at("total")),
                                                       l.same(s.at("done"), s.at("total"))));
    auto network = l.pick(l.eq(s.at("opcode"), 1), read, written);
    // An atomic message answers when its write response and every returned beat are here.
    if (atomics)
      network = l.pick(s.at("atomic"), l.both(written, hold_done), network);
    const auto ready = l.pick(s.at("local"), s.at("a_done"), network);
    eligible.push_back(l.both(s.at("busy"), ready));
  }
  for (unsigned k = static_cast<unsigned>(slots.size()); k-- > 0;)
    selected = l.pick(eligible[k], l.num(6, k), selected);
  // Start after the previous owner, wrapping to the lowest eligible slot.
  auto rotated = selected;
  for (unsigned k = static_cast<unsigned>(slots.size()); k-- > 0;)
    rotated = l.pick(l.both(eligible[k], l.below(owner_slot, l.num(6, k))), l.num(6, k), rotated);
  selected = rotated;
  const auto acquire = l.both(l.inv(owner), l.any(eligible));
  const auto release = l.both(d_take, l.eq(select("d_left", owner_slot), 1));
  l.b.update(owner, l.pick(acquire, l.bit(1), l.pick(release, l.bit(0), owner)));
  l.b.update(owner_slot, l.pick(acquire, selected, owner_slot));
  const auto local = select("local", owner_slot);
  const auto data = l.eq(select("opcode", owner_slot), 1);
  const auto failed = l.inv(l.eq(outputs.at("rresp"), 0));
  ValueId load;
  Fields next{{"source", select("source", owner_slot)},
              {"size", select("size", owner_slot)},
              {"opcode", select("opcode", owner_slot)}};
  if (atomics) {
    // An atomic message: every beat is denied and corrupt with zero data after a failed write
    // response. A failed returned beat alone is corrupt with zero data.
    const auto atomic = select_atomic(owner_slot);
    const auto denied = select("error", owner_slot);
    load = l.both(l.both(owner, l.inv(full)),
                  l.either(l.either(local, atomic), l.either(l.inv(data), r_fire)));
    auto stored = hold_data;
    auto bad = hold_error;
    if (word_size == 2) {
      stored = l.pick(hold_sent, l.b.slice(hold_data, 32, 32), l.b.slice(hold_data, 0, 32));
      bad = l.pick(hold_sent, l.b.slice(hold_error, 1, 1), l.b.slice(hold_error, 0, 1));
      l.b.update(hold_sent, l.pick(l.both(first, atomic_legal), l.bit(0),
                                   l.pick(l.both(load, atomic), l.inv(hold_sent), hold_sent)));
    }
    bad = l.either(bad, denied);
    next["denied"] =
        l.pick(local, select("denied", owner_slot), l.both(l.either(l.inv(data), atomic), denied));
    next["corrupt"] = l.pick(atomic, bad, l.both(data, l.either(local, failed)));
    next["data"] =
        l.pick(atomic, l.pick(bad, l.num(p.data_bits, 0), stored),
               l.pick(l.both(r_fire, l.inv(failed)), outputs.at("rdata"), l.num(p.data_bits, 0)));
  } else {
    load = l.both(l.both(owner, l.inv(full)), l.either(local, l.either(l.inv(data), r_fire)));
    next["denied"] = l.pick(local, select("denied", owner_slot),
                            l.both(l.inv(data), select("error", owner_slot)));
    next["corrupt"] = l.both(data, l.either(local, failed));
    next["data"] =
        l.pick(l.both(r_fire, l.inv(failed)), outputs.at("rdata"), l.num(p.data_bits, 0));
  }
  for (const auto &[name, value] : d) {
    l.b.update(value, l.pick(load, next.at(name), value));
    if (name != "source" || p.tl_source_bits)
      l.out("tl", "d_" + name, value);
  }
  l.b.update(full, l.pick(load, l.bit(1), l.pick(d_take, l.bit(0), full)));
  l.out("tl", "d_valid", l.active(full));
  l.out("tl", "d_param", l.num(2, 0));
  if (p.tl_sink_bits)
    l.out("tl", "d_sink", l.num(p.tl_sink_bits, 0));
  std::vector<ValueId> busy;
  for (const auto &s : slots)
    busy.push_back(s.at("busy"));
  l.bind("tl.busy", l.either(l.any(busy), full));
}
void TileLinkUhIngress::slot_updates() {
  const auto opcode =
      l.pick(data_response, l.num(3, 1), l.pick(l.eq(a.at("opcode"), 5), l.num(3, 2), l.num(3, 0)));
  const auto hint_ok = l.both(
      l.eq(a.at("opcode"), 5),
      l.both(l.below(a.at("param"), l.num(3, 2)),
             l.inv(l.below(l.num(p.tl_size_bits, std::bit_width(p.tl_max_transfer_bytes) - 1),
                           a.at("size")))));
  for (unsigned k = 0; k < slots.size(); ++k) {
    const auto &s = slots[k];
    const auto allocate = l.both(first, l.eq(free_slot, k));
    const auto consume = l.both(d_take, l.eq(owner_slot, k));
    const auto retire = l.both(consume, l.eq(s.at("d_left"), 1));
    const auto continued = l.both(l.both(take, collecting), l.eq(collect_slot, k));
    const auto a_done = l.both(continued, l.eq(a_left, 1));
    const auto written = l.both(last_w, l.eq(wr.at("slot"), k));
    const auto issued =
        l.either(l.both(aw_fire, l.eq(wr.at("slot"), k)), l.both(ar_fire, l.eq(rd.at("slot"), k)));
    const auto write_done = l.both(b_fire, l.eq(bid, k));
    const auto read_done = l.both(r_fire, l.both(rlast, l.eq(owner_slot, k)));
    const auto done = l.either(write_done, read_done);
    const auto error = l.either(l.both(write_done, b_error),
                                l.both(l.both(continued, l.inv(collect_local)), a.at("corrupt")));
    const Fields initial{
        {"busy", l.bit(1)},
        {"source", a.at("source")},
        {"size", a.at("size")},
        {"opcode", opcode},
        {"local", l.inv(legal)},
        {"denied", l.inv(hint_ok)},
        {"error", l.both(write, a.at("corrupt"))},
        {"a_done", l.either(l.inv(l.below(a.at("opcode"), l.num(3, 4))), l.eq(beats, 1))},
        {"w_done", l.bit(0)},
        {"issued", l.num(3, 0)},
        {"done", l.num(3, 0)},
        {"total", l.per_size(a.at("size"), 12,
                             [&](unsigned n) {
                               return l.num(3, n > word_size + 8 ? 1U << (n - word_size - 8) : 1);
                             })},
        {"d_left", l.pick(data_response, beats, l.num(14, 1))}};
    Fields next{{"busy", l.pick(retire, l.bit(0), s.at("busy"))},
                {"a_done", l.either(s.at("a_done"), a_done)},
                {"w_done", l.either(s.at("w_done"), written)},
                {"error", l.either(s.at("error"), error)},
                {"issued", l.pick(issued, l.inc(s.at("issued")), s.at("issued"))},
                {"done", l.pick(done, l.inc(s.at("done")), s.at("done"))},
                {"d_left", l.pick(consume, l.dec(s.at("d_left")), s.at("d_left"))}};
    auto start = initial;
    if (atomics) {
      // A refused second beat turns the message into a local denied answer. The mark clears with
      // the slot, so a free slot never holds it.
      const auto refused = l.both(atomic_fail, l.eq(collect_slot, k));
      start["atomic"] = atomic_legal;
      next["atomic"] = l.both(s.at("atomic"), l.inv(l.either(refused, retire)));
      next["local"] = l.either(s.at("local"), refused);
    }
    for (const auto &[name, value] : s)
      l.b.update(value,
                 l.pick(allocate, start.at(name), next.contains(name) ? next.at(name) : value));
  }
}
void TileLinkUhIngress::finish(const Fields &outputs) {
  rlast = outputs.at("rlast");
  child_issue(outputs);
  child_response(outputs);
  bid = p.id_bits ? outputs.at("bid") : l.bit(0);
  b_error = l.inv(l.eq(outputs.at("bresp"), 0));
  d_select(outputs);
  slot_updates();
}
} // namespace nocloom::detail
