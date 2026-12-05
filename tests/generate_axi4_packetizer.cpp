#include "core/axi4_packetizer.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>

// Emits the bounded packet splitter alone: generate_axi4_packetizer <dir> [multi|stripe].
// Default / multi: one 32-bit source, one 64 KiB window with 16-byte packets.
// stripe: plans a real 4-member striped AXI4 network (G = 16) via build_network_plan and
// packet_profile, then lowers its packetizer so formal proofs test production planning and RTL.
int main(int argc, char **argv) {
  if (argc != 2 && argc != 3)
    return 2;
  using namespace nocloom;
  using namespace nocloom::detail;
  Axi4PacketizerProfile p;
  if (argc == 3 && std::string(argv[2]) == "stripe") {
    Definition def;
    def.schema_version = 10;
    def.name = "stripe_pkt";
    def.address_width = 32;
    def.reset_ports = {{.name = "aresetn"}};
    def.clock_domains = {
        {.name = "main", .clock_port = "aclk", .reset_port = "aresetn", .gated = false}};
    Initiator init;
    init.name = "cpu0";
    init.clock_domain = "main";
    init.protocol = Protocol::Axi4;
    init.data_width = 32;
    init.address_width = 32;
    init.id_width = 2;
    init.len_width = 4;
    init.max_outstanding = 1;
    def.initiators = {init};
    AddressStripe region;
    region.name = "dram";
    region.base = 0x1000;
    region.size = 0x1000;
    region.stripe_bytes = 16;
    for (unsigned i = 0; i < 4; ++i) {
      Target t;
      t.name = "m" + std::to_string(i);
      t.clock_domain = "main";
      t.protocol = Protocol::Axi4;
      t.data_width = 32;
      t.address_width = 16;
      t.id_width = 6;
      t.len_width = 4;
      t.attributes = TargetAttributes::amba();
      def.targets.push_back(t);
      region.members.push_back({.target = t.name, .flow = 0, .local_address = 0});
    }
    def.address_stripes = {region};
    def.connectivity = Connectivity{.all = true};
    auto plan = build_network_plan(def);
    if (!plan) {
      for (const auto &d : plan.diagnostics())
        std::cerr << d.code << ": " << d.message << '\n';
      return 1;
    }
    p = packet_profile(plan.value(), 0);
    p.name = "probe";
  } else {
    p.name = "probe";
    p.id_bits = 2;
    p.data_bits = 32;
    p.windows = {{{0x0, 0x10000}, 16, 4096, 4}};
    if (argc == 3) {
      const std::string mode = argv[2];
      if (mode == "multi") {
        p.max_outstanding = 4;
        p.tag_bits = 6;
        p.split_narrow = true;
      } else if (mode == "wrap" || mode == "wrap_split") {
        p.write = false;
        p.id_bits = p.tag_bits = 1;
        p.max_outstanding = 2;
        p.response_user_bits = 2;
        auto &w = p.windows.front();
        w.max_bytes = mode == "wrap" ? 4096 : 32;
        w.wrap_container_limit = 16;
        w.align_wrap = w.replay_wrap_at_source = true;
      } else {
        return 2;
      }
    }
  }
  auto splitter = lower_axi4_packetizer(p);
  if (!splitter) {
    for (const auto &d : splitter.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  if (!verify(splitter.value().ir))
    return 1;
  const std::filesystem::path path = argv[1];
  std::filesystem::create_directories(path);
  std::ofstream rtl(path / "network.v"), ports(path / "ports.tsv");
  rtl << emit_verilog(splitter.value().ir);
  for (const auto &port : splitter.value().ir.ports)
    ports << port.name << ' ' << port.width << ' ' << port.input << '\n';
  return rtl && ports ? 0 : 1;
}
