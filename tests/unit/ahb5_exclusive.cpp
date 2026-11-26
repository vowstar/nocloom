// AHB5 exclusive transfers and user signals: the public fields, their checks, the ports each
// width gives, the map contract and the monitor owner. Transactions are checked by
// ahb5_exclusive_user.py.
#include "../public_artifacts.hpp"
#include "core/exclusive_monitor.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <nocloom/generation.hpp>
#include <string>

using namespace nocloom;

namespace {
// An AHB5 initiator with HEXCL, an AXI4 initiator, an AHB5 target with a network monitor and an
// AHB5 target with its own monitor.
Definition base() {
  Definition d;
  d.name = "ahb5_exclusive";
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  d.connectivity = Connectivity{.all = true};
  d.transport = TransportOptions{};
  d.transport->user_flags = {"o0", "o1"};
  d.transport->data_user_bits_per_byte = 2;
  Initiator h{"h0", "main"};
  h.protocol = Protocol::Ahb5;
  h.data_width = 32;
  h.ahb5 = Ahb5Properties{.hmaster_width = 3, .exclusive = true};
  h.user_width = 2;
  h.data_user_width = 8;
  h.user_flags = {{"o0", {AttributeSource::User, false, 0}},
                  {"o1", {AttributeSource::User, false, 1}}};
  Initiator x{"x0", "main"};
  x.protocol = Protocol::Axi4;
  x.data_width = 32;
  x.id_width = 2;
  x.user_flags = {{"o0", {AttributeSource::One}}, {"o1", {AttributeSource::One}}};
  d.initiators = {h, x};
  Target n{"tn", "main", {{0x1000, 4096}}};
  n.protocol = Protocol::Ahb5;
  n.data_width = 32;
  n.attributes = TargetAttributes::amba();
  n.exclusive = ExclusiveAccess::Network;
  n.data_user_width = 8;
  n.user = {{"o1"}, {"", true}};
  Target t{"tt", "main", {{0x2000, 4096}}};
  t.protocol = Protocol::Ahb5;
  t.data_width = 32;
  t.attributes = TargetAttributes::amba();
  t.exclusive = ExclusiveAccess::Target;
  t.exclusive_owner_flags = {"o0", "o1"};
  t.ahb5 = Ahb5Properties{.hmaster_width = 5};
  d.targets = {n, t};
  return d;
}
bool refused(const Definition &d, const std::string &code, const std::string &field) {
  const auto result = generate(d);
  for (const auto &x : result.diagnostics())
    UNSCOPED_INFO(x.code << " " << x.field << " " << x.message);
  return !result && std::ranges::any_of(result.diagnostics(), [&](const auto &x) {
    return x.code == code && x.field == field;
  });
}
} // namespace

TEST_CASE("AHB5 exclusive and user ports follow their fields", "[ahb5-exclusive]") {
  const auto a = public_artifacts(base());
  for (const auto &[name, width] : {std::pair{"nl_i_h0_hexcl", 1U},
                                    {"nl_i_h0_hexokay", 1U},
                                    {"nl_i_h0_hauser", 2U},
                                    {"nl_i_h0_hwuser", 8U},
                                    {"nl_i_h0_hruser", 8U},
                                    {"nl_t_tn_hauser", 2U},
                                    {"nl_t_tn_hwuser", 8U},
                                    {"nl_t_tn_hruser", 8U},
                                    {"nl_t_tt_hexcl", 1U},
                                    {"nl_t_tt_hexokay", 1U},
                                    {"nl_t_tt_hmaster", 5U}})
    CHECK(a.port_width(name) == width);
  CHECK(a.inputs.contains("nl_i_h0_hexcl"));
  CHECK(a.outputs.contains("nl_t_tt_hexcl"));
  CHECK(a.inputs.contains("nl_t_tt_hexokay"));
  // A network monitor has no target exclusive ports. HBUSER needs a nonzero width.
  for (const auto *absent : {"nl_t_tn_hexcl", "nl_t_tn_hexokay", "nl_i_h0_hbuser", "nl_t_tt_hwuser",
                             "nl_t_tt_hauser", "nl_t_tn_hmaster"})
    CHECK_FALSE(a.has_port(absent));
  const auto &definition = a.map["definition"];
  CHECK(definition["ahb5_properties"]["initiators"]["h0"]["exclusive"] == true);
  CHECK(definition["contract"]["exclusive_access"]["key"] ==
        "exclusive_owner_flags_or_initiator_and_AxID_or_AHB5_HMASTER");
  CHECK(definition["contract"]["exclusive_access"].contains("ahb5_target"));
  CHECK(definition["contract"]["ahb_ingress"].contains("exclusive"));
  CHECK(definition["data_user"]["initiators"]["h0"] == 8);

  // Zero widths remove the ports; HEXCL needs exclusive: true.
  auto d = base();
  d.initiators[0].ahb5->exclusive = false;
  d.initiators[0].user_width = 0;
  d.initiators[0].user_flags = {{"o0", {AttributeSource::Zero}}, {"o1", {AttributeSource::One}}};
  d.initiators[0].data_user_width = 0;
  d.targets[0].data_user_width = 0;
  d.targets[0].user = {};
  d.targets[1].exclusive = ExclusiveAccess::Network;
  d.targets[1].exclusive_owner_flags = {};
  d.targets[1].ahb5 = std::nullopt;
  const auto plain = public_artifacts(d);
  for (const auto *absent :
       {"nl_i_h0_hexcl", "nl_i_h0_hexokay", "nl_i_h0_hauser", "nl_i_h0_hwuser", "nl_i_h0_hruser",
        "nl_t_tn_hauser", "nl_t_tn_hwuser", "nl_t_tn_hruser", "nl_t_tt_hexcl", "nl_t_tt_hexokay"})
    CHECK_FALSE(plain.has_port(absent));
  CHECK_FALSE(plain.map["definition"]["ahb5_properties"]["initiators"]["h0"].contains("exclusive"));
  // An explicit false is the default: the same bytes as an omitted object field.
  auto omitted = d;
  omitted.initiators[0].ahb5 = Ahb5Properties{.hmaster_width = 3};
  CHECK(public_artifacts(omitted).rtl == plain.rtl);
}

TEST_CASE("AHB5 exclusive and user fields are checked", "[ahb5-exclusive]") {
  REQUIRE(generate(base()));
  auto d = base();
  d.targets[0].ahb5 = Ahb5Properties{.exclusive = true};
  CHECK(refused(d, "NCL_AHB5_PROPERTIES", "targets[0].ahb5.exclusive"));
  // The owner flags sit above the widest reaching HMASTER (3 bits).
  for (unsigned width : {0U, 2U, 4U}) {
    d = base();
    d.targets[1].ahb5->hmaster_width = width;
    CHECK(refused(d, "NCL_TARGET_EXCLUSIVE", "targets[1].ahb5.hmaster_width"));
  }
  d = base();
  d.targets[1].exclusive_owner_flags = {};
  CHECK(refused(d, "NCL_TARGET_EXCLUSIVE", "targets[1].exclusive_owner_flags"));
  d = base();
  d.targets[1].protocol = Protocol::AhbLite;
  d.targets[1].ahb5 = std::nullopt;
  CHECK(refused(d, "NCL_TARGET_EXCLUSIVE", "targets[1].exclusive"));
  // Only exclusive-capable sources make exclusive support reachable: an AHB5 source without HEXCL
  // has no owner values.
  d = base();
  d.initiators.pop_back();
  d.initiators[0].ahb5->exclusive = false;
  CHECK(refused(d, "NCL_TARGET_EXCLUSIVE", "targets[0].exclusive"));
  // Three HMASTER bits give eight owner values.
  d = base();
  d.initiators.pop_back();
  d.targets[1].exclusive_owner_flags = {"o0"};
  d.targets[0].exclusive_monitor = ExclusiveMonitorOptions{.reservations = 8};
  CHECK(generate(d));
  d.targets[0].exclusive_monitor->reservations = 9;
  CHECK(refused(d, "NCL_TARGET_EXCLUSIVE", "targets[0].exclusive_monitor.reservations"));
  // HAUSER has 0 to 128 bits. HBUSER has 0 to 16. HWUSER needs one group per byte.
  d = base();
  d.initiators[0].user_width = 128;
  CHECK(generate(d));
  d.initiators[0].user_width = 129;
  CHECK(refused(d, "NCL_AHB5_USER_WIDTH", "initiators[0].user_width"));
  d = base();
  d.initiators[0].response_user_width = 16;
  d.targets[0].response_user_width = 1;
  CHECK(generate(d));
  d.initiators[0].response_user_width = 17;
  CHECK(refused(d, "NCL_AHB5_USER_WIDTH", "initiators[0].response_user_width"));
  d = base();
  d.targets[0].response_user_width = 17;
  CHECK(refused(d, "NCL_AHB5_USER_WIDTH", "targets[0]"));
  d = base();
  d.targets[0].data_user_width = 4;
  CHECK(refused(d, "NCL_DATA_USER_WIDTH", "targets[0].data_user_width"));
  d = base();
  d.transport->data_user_bits_per_byte = 0;
  CHECK(refused(d, "NCL_DATA_USER_WIDTH", "initiators[0].data_user_width"));
  // AHB-Lite has none of these ports.
  d = base();
  d.initiators[0].protocol = Protocol::AhbLite;
  d.initiators[0].ahb5 = std::nullopt;
  CHECK(refused(d, "NCL_USER_FLAGS", "initiators[0].user_width"));
  CHECK(refused(d, "NCL_APB5_DATA_USER_WIDTH", "initiators[0].data_user_width"));
}

TEST_CASE("A network monitor tells AHB5 owners apart by HMASTER", "[ahb5-exclusive]") {
  using namespace nocloom::detail;
  // Three initiators (a four-bit source code with its direction bit), a two-bit AxID and three
  // HMASTER bits after two flags and the eight presence and HPROT bits.
  ExclusiveMonitorProfile p{4, 1, 32, {}, 3, 2};
  CHECK(p.key_bits() == 4U);
  p.master_bits = 3;
  p.master_offset = 10;
  CHECK(p.key_bits() == 5U);
  p.id_bits = 0;
  CHECK(p.key_bits() == 5U);
  // Owner flags replace both.
  p.key_flags = {0, 1};
  CHECK(p.key_bits() == 2U);
  ExclusiveTarget x{ExclusiveAccess::Network, 4, 1, {}, 3, 10};
  const auto keyed = monitor_profile(x, 32, 3, 2);
  CHECK(keyed.master_bits == 3U);
  CHECK(keyed.master_offset == 10U);
  x.id_flags = {1};
  CHECK(monitor_profile(x, 32, 3, 2).master_bits == 0U);
}
