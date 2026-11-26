#include "axi5_check.hpp"
#include "exchange_composition.hpp"
#include "hardware_builder.hpp"
#include <algorithm>
#include <initializer_list>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace nocloom::detail {
namespace {
struct Signal {
  ValueId value;
  bool input = false;
};
using Face = std::map<std::string, Signal, std::less<>>;

// Fixed groups use a single parity bit. Byte groups number their bits from the low end
// of the concatenation. Within a group, the first field is at the low end.
struct Group {
  const char *check = "";
  std::initializer_list<const char *> fields;
  bool bytes = false;
  bool completion = false;
};
// IHI 0022 Issue L, Table A16.4, restricted to signals this port can expose. BCOMP has
// the default value one. Other absent members of these implemented groups have even parity.
const Group address_groups[] = {{"idchk", {"id", "idunq"}, true},
                                {"addrchk", {"addr"}, true},
                                {"lenchk", {"len"}},
                                {"ctlchk0", {"size", "burst", "lock", "prot"}},
                                {"ctlchk1", {"region", "cache", "qos"}},
                                {"ctlchk2", {"domain", "snoop"}},
                                {"paschk", {"pas"}},
                                {"instprivchk", {"inst", "priv"}},
                                {"userchk", {"user"}, true},
                                {"tracechk", {"trace"}},
                                {"loopchk", {"loop"}, true},
                                {"pbhachk", {"pbha"}},
                                {"nsaidchk", {"nsaid"}},
                                {"mpamchk", {"mpam"}},
                                {"subsysidchk", {"subsysid"}}};
const Group write_groups[] = {{"datachk", {"data"}, true},     {"strbchk", {"strb"}, true},
                              {"lastchk", {"last"}},           {"userchk", {"user"}, true},
                              {"poisonchk", {"poison"}, true}, {"tracechk", {"trace"}}};
const Group write_response_groups[] = {{"idchk", {"id", "idunq"}, true},
                                       {"respchk", {"resp"}, false, true},
                                       {"userchk", {"user"}, true},
                                       {"tracechk", {"trace"}},
                                       {"loopchk", {"loop"}, true}};
const Group read_response_groups[] = {{"idchk", {"id", "idunq"}, true},
                                      {"datachk", {"data"}, true},
                                      {"respchk", {"resp"}},
                                      {"lastchk", {"last"}},
                                      {"userchk", {"user"}, true},
                                      {"poisonchk", {"poison"}, true},
                                      {"tracechk", {"trace"}},
                                      {"loopchk", {"loop"}, true}};

struct Channel {
  const char *name = "";
  std::span<const Group> groups;
};
const Channel channels[] = {{"aw", address_groups},
                            {"w", write_groups},
                            {"b", write_response_groups},
                            {"ar", address_groups},
                            {"r", read_response_groups}};

class Interface {
public:
  Interface(Builder &builder, ExchangeHardware &hardware, std::string endpoint, std::string prefix,
            std::string scope, const Face &face)
      : b(builder), h(hardware), endpoint_(std::move(endpoint)), prefix_(std::move(prefix)),
        scope_(std::move(scope)), face_(face) {
    const auto &domain = h.plan.clocked() ? h.plan.object_domains.at(scope_) : h.plan.domain.name;
    clk = h.bindings.at("domain/" + domain + ".clock");
    reset = h.bindings.at("domain/" + domain + ".reset_port");
  }
  void add(Axi5InterfaceCheck mode) {
    std::optional<ValueId> error;
    for (const auto &ch : channels) {
      const auto event = channel(ch, mode);
      error = error ? b.concat(event, *error) : event;
    }
    b.output(prefix_ + "check_error", *error, endpoint_, "check_error");
  }

private:
  Builder &b;
  ExchangeHardware &h;
  const std::string endpoint_, prefix_, scope_;
  const Face &face_;
  ValueId clk, reset;

  unsigned width(ValueId value) const { return b.ir.values.at(value.index).width; }
  ValueId inv(ValueId value) { return b.unary(Op::BitNot, value, width(value)); }
  ValueId either(ValueId a, ValueId z) { return b.binary(Op::BitOr, a, z); }
  ValueId both(ValueId a, ValueId z) { return b.binary(Op::BitAnd, a, z); }
  ValueId state(const std::string &name) {
    const auto q = b.state(1, clk, reset);
    h.bindings.emplace("axi5_check/" + scope_ + "." + name, q);
    return q;
  }
  ValueId xor_bits(ValueId value) {
    const auto w = width(value);
    if (w == 1)
      return value;
    const auto half = w / 2;
    const auto low = xor_bits(b.slice(value, 0, half));
    const auto high = xor_bits(b.slice(value, half, w - half));
    return b.binary(Op::BitXor, low, high);
  }
  ValueId parity(ValueId payload, bool bytes, bool completion) {
    if (!bytes) {
      const auto even = xor_bits(payload);
      return completion ? even : inv(even);
    }
    std::optional<ValueId> result;
    const auto size = width(payload);
    for (unsigned offset = 0; offset < size; offset += 8) {
      const auto bits = b.slice(payload, offset, std::min(8U, size - offset));
      const auto odd = inv(xor_bits(bits));
      result = result ? b.concat(odd, *result) : odd;
    }
    return *result;
  }
  // Outgoing checks use the values driving the port. Incoming checks compare the physical input
  // with the received check vector. This logic never drives a transaction signal.
  std::optional<ValueId> check(const std::string &name, Signal expected) {
    if (!expected.input) {
      b.output(prefix_ + name, expected.value, endpoint_, name);
      return std::nullopt;
    }
    const auto received = b.input(prefix_ + name, width(expected.value), endpoint_, name);
    return inv(b.binary(Op::Equal, received, expected.value));
  }
  std::optional<ValueId> payload_check(const Channel &ch, const Group &group, bool input) {
    std::optional<ValueId> payload;
    for (const auto *field : group.fields)
      if (const auto it = face_.find(std::string(ch.name) + field); it != face_.end())
        payload = payload ? b.concat(it->second.value, *payload) : it->second.value;
    if (!payload)
      return std::nullopt;
    return check(std::string(ch.name) + group.check,
                 {parity(*payload, group.bytes, group.completion), input});
  }
  // VALID and READY are checked independently of the payload. One continuous control mismatch
  // reports once. A payload can become bad on any cycle of an offered beat, including a stall.
  ValueId channel(const Channel &ch, Axi5InterfaceCheck mode) {
    const std::string name = ch.name;
    const auto v = face_.find(name + "valid");
    const auto zero = b.constant(1, 0);
    if (v == face_.end())
      return zero;
    const auto valid = v->second, ready = face_.at(name + "ready");
    auto control_event = zero, payload_event = zero;
    if (mode == Axi5InterfaceCheck::All) {
      const auto vbad = check(name + "validchk", {inv(valid.value), valid.input});
      const auto rbad = check(name + "readychk", {inv(ready.value), ready.input});
      const auto bad = valid.input ? *vbad : *rbad;
      const auto previous = state(name + ".control_seen");
      b.update(previous, bad);
      control_event = both(bad, inv(previous));
    }
    std::optional<ValueId> payload_bad;
    for (const auto &group : ch.groups)
      if (mode == Axi5InterfaceCheck::All || std::string_view(group.check) == "datachk")
        if (const auto bad = payload_check(ch, group, valid.input))
          payload_bad = payload_bad ? either(*payload_bad, *bad) : *bad;
    if (payload_bad) {
      const auto seen = state(name + ".payload_seen");
      const auto bad = both(valid.value, *payload_bad);
      b.update(seen, both(both(valid.value, inv(ready.value)), either(seen, bad)));
      payload_event = both(bad, inv(seen));
    }
    if (!payload_bad && mode != Axi5InterfaceCheck::All)
      return zero;
    const auto report = state(name + ".error");
    b.update(report, either(control_event, payload_event));
    return report;
  }
};

std::optional<Axi5InterfaceCheck> check_mode(const auto &port) {
  if (port.axi5 && port.axi5->interface_check != Axi5InterfaceCheck::None)
    return port.axi5->interface_check;
  return std::nullopt;
}
} // namespace

void add_axi5_interface_checks(Builder &b, ExchangeHardware &h) {
  std::map<std::string, Face> faces;
  for (const auto &source : h.plan.sources)
    if (check_mode(source))
      faces.try_emplace("initiator:" + source.name);
  for (const auto &target : h.plan.targets)
    if (check_mode(target))
      faces.try_emplace("target:" + target.name);
  if (faces.empty())
    return;
  const auto record = [&](const Port &port, ValueId value) {
    if (const auto it = faces.find(port.endpoint); it != faces.end())
      it->second.emplace(port.signal, Signal{value, port.input});
  };
  for (std::size_t i = 0; i < b.ir.values.size(); ++i)
    if (const auto &v = b.ir.values[i]; v.op == Op::Input)
      record(b.ir.ports.at(v.input_port.index), ValueId{i});
  for (const auto &d : b.ir.drivers)
    record(b.ir.ports.at(d.port.index), d.value);

  for (const auto &source : h.plan.sources)
    if (const auto mode = check_mode(source)) {
      const auto endpoint = "initiator:" + source.name;
      Interface{
          b, h, endpoint, "nl_i_" + source.name + "_", "source/" + source.name, faces.at(endpoint)}
          .add(*mode);
    }
  for (const auto &target : h.plan.targets)
    if (const auto mode = check_mode(target)) {
      const auto endpoint = "target:" + target.name;
      Interface{
          b, h, endpoint, "nl_t_" + target.name + "_", "target/" + target.name, faces.at(endpoint)}
          .add(*mode);
    }
}
} // namespace nocloom::detail
