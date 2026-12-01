#include "core/atomic_engine.hpp"
#include "core/axi4_outlet.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  using namespace nocloom;
  using namespace nocloom::detail;
  const std::filesystem::path work = argv[1];
  const std::string mode = argv[2];
  auto result = [&]() -> Result<NodeHardware> {
    if (mode == "alu")
      return lower_atomic_alu_module("nocloom_atomic_alu");
    if (mode == "engine") {
      Axi4OutletProfile p;
      p.name = "formal_atomic_engine";
      p.data_bits = 32;
      p.id_bits = 2;
      p.packet_len_bits = 4;
      p.source_bits = 2;
      p.start_address = true;
      p.address_bits = 12;
      p.transport_address_bits = 32;
      p.arrival = {0, 12};
      p.mappings = {{0, 4096, 0}};
      p.max_outstanding = 1;
      p.tag_bits = 0;
      p.pair_tag_bits = 0;
      p.atomic = true;
      p.atomic_target = AtomicAccess::Network;
      p.interleave = false;
      p.id_sources = {0, 1};
      p.id_key.id_bits = 2;
      p.id_key.index_bits = 1;
      p.id_key.sources = {{{0}, {}}, {{1}, {}}};
      return lower_axi4_outlet(p);
    }
    return Result<NodeHardware>::failure(
        Diagnostic{"NCL_FIXTURE_MODE", "mode", "Expected alu or engine", std::nullopt, {}});
  }();
  if (!result) {
    for (const auto &d : result.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  auto h = result.value();
  if (mode == "engine") {
    for (const auto &[name, value] : h.bindings) {
      const bool engine_ctrl = name.starts_with("w.atomic_") && !name.starts_with("w.atomic_buf_");
      const bool inner_ctrl =
          name == "w.busy" || name == "w.full" || name == "w.done" || name == "w.aw_pending" ||
          name == "w.response_full" || name == "w.reject" || name == "w.beat_drop" ||
          name == "w.remaining" || name == "pool.count" || name == "r.count" || name == "r.full" ||
          name == "r.spare" || name == "r.spare_last" || name == "r.received" ||
          name == "r.unissued" || name == "r.response_last" || name == "r.slot0.tag" ||
          name == "r.tail";
      if (!engine_ctrl && !inner_ctrl)
        continue;
      std::string port = "nl_probe_";
      for (const auto ch : name)
        port += ch == '.' ? "_x_" : std::string(1, ch);
      h.ir.ports.push_back({port, false, h.ir.values.at(value.index).width, "probe", name});
      h.ir.drivers.push_back({PortId{h.ir.ports.size() - 1}, value});
    }
  }
  const auto checked = verify(h.ir);
  if (!checked) {
    for (const auto &d : checked.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  std::filesystem::create_directories(work);
  std::ofstream rtl(work / "network.v"), ports(work / "ports.tsv");
  rtl << emit_verilog(h.ir);
  for (const auto &port : h.ir.ports)
    ports << port.name << ' ' << port.width << ' ' << port.input << '\n';
  return rtl && ports ? 0 : 1;
}
