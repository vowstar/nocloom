// Emits generated Verilog modules and binding metadata for wide-word formal proofs:
// 1. 2:1 request burst serializers and deserializers (128x64, 64x32), with data user
//    bits and isolated fault controls.
// 2. 2:1 response burst serializers (128x64, 64x32) and arbitrary-ratio response
//    assemblers (128x64, 64x32, 128x32, 128x4, 64x4), with data user bits and fault controls.
// 3. 32-byte, 64-byte and 128-byte multi-input switch outputs (Full input slices,
//    RoundRobin treadle arbiter, Forward output slice).
// 4. 32-byte, 64-byte and 128-byte half-rate link pipes.
#include "core/link_pipeline.hpp"
#include "core/treadle.hpp"
#include "core/width_adapter.hpp"
#include <algorithm>
#include <bit>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

using namespace nocloom::detail;

namespace {

nlohmann::json dump_meta(const HardwareIR &ir, const std::map<std::string, ValueId> &bindings) {
  nlohmann::json j;
  j["module"] = ir.name;
  for (const auto &[key, id] : bindings)
    j["bindings"][key] = id.index;
  for (const auto &p : ir.ports)
    j["ports"].push_back({{"name", p.name},
                          {"input", p.input},
                          {"width", p.width},
                          {"endpoint", p.endpoint},
                          {"signal", p.signal}});
  return j;
}

bool finish_hw(HardwareIR &ir, std::map<std::string, ValueId> &bindings) {
  std::vector<ValueId> kept;
  kept.reserve(bindings.size());
  std::ranges::transform(bindings, std::back_inserter(kept),
                         [](const auto &entry) { return entry.second; });
  const auto mapped = canonicalize(ir, kept, {});
  if (mapped.empty())
    return false;
  for (auto &[k, id] : bindings) {
    (void)k;
    id.index = mapped.at(id.index);
  }
  return static_cast<bool>(verify_structure(ir));
}

bool apply_req_fault(NodeHardware &ser, NodeHardware &des, unsigned slices_narrow,
                     const std::string &fault) {
  if (fault.empty() || fault == "none")
    return true;
  if (fault == "drop_high_data") {
    unsigned hit = 0;
    for (const auto &d : ser.ir.drivers) {
      const auto &p = ser.ir.ports[d.port.index];
      if (!p.signal.starts_with("data") || p.signal.starts_with("data_user"))
        continue;
      const auto &top = ser.ir.values.at(d.value.index);
      const std::size_t sel_idx = top.op == Op::Slice ? top.operands[0].index : d.value.index;
      auto &sel = ser.ir.values.at(sel_idx);
      if (sel.op != Op::Select)
        return false;
      Value zero;
      zero.width = sel.width;
      zero.op = Op::Constant;
      zero.literal = 0;
      ser.ir.values.push_back(zero);
      sel.operands[1] = ValueId{ser.ir.values.size() - 1};
      ++hit;
    }
    return hit == slices_narrow;
  }
  if (fault == "copy_first_be") {
    unsigned hit = 0;
    for (const auto &d : ser.ir.drivers) {
      const auto &p = ser.ir.ports[d.port.index];
      if (!p.signal.starts_with("be"))
        continue;
      auto &sel = ser.ir.values.at(d.value.index);
      if (sel.op != Op::Select)
        return false;
      sel.operands[1] = sel.operands[2];
      ++hit;
    }
    return hit == slices_narrow;
  }
  if (fault == "bad_second_addr") {
    // Keep the unshifted wide address on the second narrow fragment.
    for (const auto &d : ser.ir.drivers) {
      const auto &p = ser.ir.ports[d.port.index];
      if (p.signal != "address")
        continue;
      auto &sel = ser.ir.values.at(d.value.index);
      if (sel.op != Op::Select)
        return false;
      sel.operands[1] = sel.operands[2];
      return true;
    }
    return false;
  }
  if (fault == "swap_des_halves") {
    std::map<std::string, std::size_t> by_sig;
    for (std::size_t i = 0; i < des.ir.drivers.size(); ++i)
      by_sig[des.ir.ports[des.ir.drivers[i].port.index].signal] = i;
    for (unsigned j = 0; j < slices_narrow; ++j) {
      const unsigned hi = j + slices_narrow;
      for (const std::string stem : {"data", "data_user", "be"}) {
        const auto lo_it = by_sig.find(stem + std::to_string(j));
        const auto hi_it = by_sig.find(stem + std::to_string(hi));
        if (lo_it == by_sig.end() || hi_it == by_sig.end())
          return false;
        std::swap(des.ir.drivers[lo_it->second].value, des.ir.drivers[hi_it->second].value);
      }
    }
    return true;
  }
  return false;
}

bool apply_rsp_fault(NodeHardware *ser, NodeHardware &des, unsigned wide_bytes,
                     unsigned narrow_bytes, const std::string &fault) {
  if (fault.empty() || fault == "none")
    return true;
  const unsigned slices_narrow = narrow_bytes / 4;
  if (fault == "rsp_drop_high_reach" && ser != nullptr) {
    // Clear the top bit of high_used's reach term, simulating reach truncation on 128->64.
    const auto hi_id = ser->bindings.at("ser.high_used");
    auto &hi = ser->ir.values.at(hi_id.index);
    if (hi.op != Op::BitOr)
      return false;
    Value zero;
    zero.width = 1;
    zero.op = Op::Constant;
    zero.literal = 0;
    ser->ir.values.push_back(zero);
    hi.operands[1] = ValueId{ser->ir.values.size() - 1};
    return true;
  }
  if (fault == "drop_high_data" && ser != nullptr) {
    unsigned hit = 0;
    for (const auto &d : ser->ir.drivers) {
      const auto &p = ser->ir.ports[d.port.index];
      if (!p.signal.starts_with("data") || p.signal.starts_with("data_user"))
        continue;
      const auto &top = ser->ir.values.at(d.value.index);
      const std::size_t sel_idx = top.op == Op::Slice ? top.operands[0].index : d.value.index;
      auto &sel = ser->ir.values.at(sel_idx);
      if (sel.op != Op::Select)
        return false;
      Value zero;
      zero.width = sel.width;
      zero.op = Op::Constant;
      zero.literal = 0;
      ser->ir.values.push_back(zero);
      sel.operands[1] = ValueId{ser->ir.values.size() - 1};
      ++hit;
    }
    return hit == slices_narrow;
  }
  if (fault == "swap_rsp_groups") {
    const unsigned groups = wide_bytes / narrow_bytes;
    if (groups < 2)
      return false;
    std::map<std::string, std::size_t> by_sig;
    for (std::size_t i = 0; i < des.ir.drivers.size(); ++i)
      by_sig[des.ir.ports[des.ir.drivers[i].port.index].signal] = i;
    const unsigned top_base = (groups - 1) * slices_narrow;
    for (unsigned j = 0; j < slices_narrow; ++j) {
      for (const std::string stem : {"data", "data_user"}) {
        const auto lo_it = by_sig.find(stem + std::to_string(j));
        const auto hi_it = by_sig.find(stem + std::to_string(top_base + j));
        if (lo_it == by_sig.end() || hi_it == by_sig.end())
          return false;
        std::swap(des.ir.drivers[lo_it->second].value, des.ir.drivers[hi_it->second].value);
      }
    }
    return true;
  }
  return false;
}

int emit_req_adapter(unsigned wide, unsigned narrow, const std::filesystem::path &out,
                     const std::string &fault) {
  BurstProfile bp;
  bp.address_bits = 32;
  bp.packet_len_bits = 8;
  bp.occupancy_bits = std::max(6U, static_cast<unsigned>(std::bit_width(wide)));
  bp.data_user_bits_per_byte = 1;
  const WidthAdapterParameters params{wide, narrow, false, 0, bp, false};
  auto ser = lower_width_serializer(params);
  auto des = lower_width_deserializer(params);
  if (!ser || !des) {
    for (const auto &d : ser.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    for (const auto &d : des.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  if (!apply_req_fault(ser.value(), des.value(), narrow / 4, fault)) {
    std::cerr << "failed to inject request fault " << fault << '\n';
    return 2;
  }
  std::filesystem::create_directories(out);
  std::ofstream(out / "serializer.v") << emit_verilog(ser.value().ir);
  std::ofstream(out / "deserializer.v") << emit_verilog(des.value().ir);
  nlohmann::json meta;
  meta["wide_bytes"] = wide;
  meta["narrow_bytes"] = narrow;
  meta["response"] = false;
  meta["fault"] = fault;
  meta["serializer"] = dump_meta(ser.value().ir, ser.value().bindings);
  meta["deserializer"] = dump_meta(des.value().ir, des.value().bindings);
  std::ofstream(out / "bindings.json") << meta.dump(2) << '\n';
  return 0;
}

int emit_rsp_adapter(unsigned wide, unsigned narrow, const std::filesystem::path &out,
                     const std::string &fault) {
  BurstProfile bp;
  bp.address_bits = 32;
  bp.packet_len_bits = 8;
  bp.occupancy_bits = std::max(6U, static_cast<unsigned>(std::bit_width(wide)));
  bp.segments = true;
  bp.response_runs = true;
  bp.data_user_bits_per_byte = 1;
  const WidthAdapterParameters params{wide, narrow, true, 0, bp, false};
  auto des = lower_width_deserializer(params);
  if (!des) {
    for (const auto &d : des.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  std::optional<NodeHardware> ser_opt;
  if (wide == 2 * narrow) {
    auto ser = lower_width_serializer(params);
    if (!ser) {
      for (const auto &d : ser.diagnostics())
        std::cerr << d.code << ": " << d.message << '\n';
      return 1;
    }
    ser_opt = std::move(ser).value();
  }
  if (!apply_rsp_fault(ser_opt ? &*ser_opt : nullptr, des.value(), wide, narrow, fault)) {
    std::cerr << "failed to inject response fault " << fault << '\n';
    return 2;
  }
  std::filesystem::create_directories(out);
  if (ser_opt)
    std::ofstream(out / "serializer.v") << emit_verilog(ser_opt->ir);
  std::ofstream(out / "deserializer.v") << emit_verilog(des.value().ir);
  nlohmann::json meta;
  meta["wide_bytes"] = wide;
  meta["narrow_bytes"] = narrow;
  meta["response"] = true;
  meta["fault"] = fault;
  if (ser_opt)
    meta["serializer"] = dump_meta(ser_opt->ir, ser_opt->bindings);
  meta["deserializer"] = dump_meta(des.value().ir, des.value().bindings);
  std::ofstream(out / "bindings.json") << meta.dump(2) << '\n';
  return 0;
}

int emit_half_pipe(unsigned word_bytes, const std::filesystem::path &out) {
  const unsigned slices = word_bytes / 4;
  Builder b;
  b.ir.name = "nocloom_wide_half_pipe_" + std::to_string(word_bytes);
  const auto clk = b.input("nl_clk", 1, "domain:main", "clock");
  const auto rst = b.input("nl_reset_n", 1, "domain:main", "reset_n");
  const auto in_valid = b.input("nl_in_valid", 1, "in", "valid");
  const auto out_ready = b.input("nl_out_ready", 1, "out", "ready");
  std::vector<ValueId> payload;
  payload.push_back(b.input("nl_in_last", 1, "in", "last"));
  payload.push_back(b.input("nl_in_header", 8, "in", "header"));
  for (unsigned k = 0; k < slices; ++k) {
    payload.push_back(
        b.input("nl_in_data" + std::to_string(k), 32, "in", "data" + std::to_string(k)));
    payload.push_back(b.input("nl_in_be" + std::to_string(k), 4, "in", "be" + std::to_string(k)));
    payload.push_back(
        b.input("nl_in_data_user" + std::to_string(k), 4, "in", "data_user" + std::to_string(k)));
  }
  const auto stage = lower_link_pipeline(b, clk, rst, in_valid, payload, out_ready,
                                         {nocloom::PipeSlice::Half}, true);
  b.output("nl_in_ready", stage.ready, "in", "ready");
  b.output("nl_out_valid", stage.valid, "out", "valid");
  b.output("nl_out_last", stage.data[0], "out", "last");
  b.output("nl_out_header", stage.data[1], "out", "header");
  for (unsigned k = 0; k < slices; ++k) {
    const std::size_t base = 2 + static_cast<std::size_t>(k) * 3;
    b.output("nl_out_data" + std::to_string(k), stage.data[base], "out",
             "data" + std::to_string(k));
    b.output("nl_out_be" + std::to_string(k), stage.data[base + 1], "out",
             "be" + std::to_string(k));
    b.output("nl_out_data_user" + std::to_string(k), stage.data[base + 2], "out",
             "data_user" + std::to_string(k));
  }
  std::map<std::string, ValueId> bindings;
  bindings["pipe.full"] = stage.control.at(0);
  if (!finish_hw(b.ir, bindings))
    return 1;
  std::filesystem::create_directories(out);
  std::ofstream(out / "module.v") << emit_verilog(b.ir);
  nlohmann::json meta = dump_meta(b.ir, bindings);
  meta["word_bytes"] = word_bytes;
  std::ofstream(out / "bindings.json") << meta.dump(2) << '\n';
  return 0;
}

int emit_switch_output(unsigned word_bytes, unsigned inputs, const std::filesystem::path &out) {
  if (inputs < 2 || inputs > 8)
    return 2;
  const unsigned slices_count = word_bytes / 4;
  Builder b;
  b.ir.name = "nocloom_wide_switch_out_" + std::to_string(word_bytes);
  const auto clk = b.input("nl_clk", 1, "domain:main", "clock");
  const auto rst = b.input("nl_reset_n", 1, "domain:main", "reset_n");
  auto drive = [&](ValueId to, ValueId from) {
    b.ir.values.at(to.index) = {1, Op::BitOr, {from, b.constant(1, 0), {}}};
  };
  const std::size_t fields_count = 1 + static_cast<std::size_t>(slices_count) * 2;
  std::vector<PipeStage> slices;
  std::vector<ValueId> taken;
  std::vector<ValueId> granted;
  std::vector<treadle::Candidate> candidates;
  for (unsigned i = 0; i < inputs; ++i) {
    const std::string tag = std::to_string(i);
    const auto valid = b.input("nl_in" + tag + "_valid", 1, "in" + tag, "valid");
    std::vector<ValueId> payload;
    payload.reserve(fields_count);
    payload.push_back(b.input("nl_in" + tag + "_last", 1, "in" + tag, "last"));
    for (unsigned k = 0; k < slices_count; ++k) {
      payload.push_back(b.input("nl_in" + tag + "_data" + std::to_string(k), 32, "in" + tag,
                                "data" + std::to_string(k)));
      payload.push_back(b.input("nl_in" + tag + "_be" + std::to_string(k), 4, "in" + tag,
                                "be" + std::to_string(k)));
    }
    taken.push_back(b.constant(1, 0));
    granted.push_back(b.constant(1, 0));
    slices.push_back(lower_link_pipeline(b, clk, rst, valid, payload, taken.back(),
                                         {nocloom::PipeSlice::Full}, true));
    b.output("nl_in" + tag + "_ready", slices.back().ready, "in" + tag, "ready");
    candidates.push_back({slices.back().valid, slices.back().data[0]});
  }
  const auto sink_ready = b.constant(1, 0);
  ValueId sink_valid{};
  std::vector<ValueId> muxed;
  muxed.reserve(fields_count);
  muxed.push_back(b.constant(1, 0));
  for (unsigned k = 0; k < slices_count; ++k) {
    muxed.push_back(b.constant(32, 0));
    muxed.push_back(b.constant(4, 0));
  }
  treadle::Datapath path{[] {},
                         [&](unsigned i, ValueId selected) {
                           drive(granted[i], selected);
                           drive(taken[i], b.binary(Op::BitAnd, selected, sink_ready));
                           for (std::size_t f = 0; f < muxed.size(); ++f)
                             muxed[f] = b.select(selected, slices[i].data[f], muxed[f]);
                         },
                         [&](ValueId valid) {
                           sink_valid = valid;
                           return std::pair{valid, sink_ready};
                         }};
  const auto arbiters =
      treadle::lower_output(b, clk, rst, {treadle::Policy::RoundRobin, {}}, candidates, path);
  const auto out_stage = lower_link_pipeline(b, clk, rst, sink_valid, muxed,
                                             b.input("nl_out_ready", 1, "out", "ready"),
                                             {nocloom::PipeSlice::Forward}, true);
  drive(sink_ready, out_stage.ready);
  b.output("nl_out_valid", out_stage.valid, "out", "valid");
  b.output("nl_out_last", out_stage.data[0], "out", "last");
  for (unsigned k = 0; k < slices_count; ++k) {
    const std::size_t base = 1 + static_cast<std::size_t>(k) * 2;
    b.output("nl_out_data" + std::to_string(k), out_stage.data[base], "out",
             "data" + std::to_string(k));
    b.output("nl_out_be" + std::to_string(k), out_stage.data[base + 1], "out",
             "be" + std::to_string(k));
  }
  std::map<std::string, ValueId> bindings;
  bindings["out.full"] = out_stage.control.at(0);
  bindings["arb.held"] = arbiters.at(0).held;
  bindings["sink.valid"] = sink_valid;
  bindings["sink.ready"] = sink_ready;
  for (unsigned i = 0; i < inputs; ++i) {
    bindings["arb.grant" + std::to_string(i)] = granted[i];
    for (std::size_t c = 0; c < slices[i].control.size(); ++c)
      bindings["in" + std::to_string(i) + ".ctrl" + std::to_string(c)] = slices[i].control[c];
    for (unsigned k = 0; k < slices_count; ++k) {
      const std::size_t base = 1 + static_cast<std::size_t>(k) * 2;
      bindings["in" + std::to_string(i) + ".sdata" + std::to_string(k)] = slices[i].data[base];
      bindings["in" + std::to_string(i) + ".sbe" + std::to_string(k)] = slices[i].data[base + 1];
    }
  }
  if (!finish_hw(b.ir, bindings))
    return 1;
  std::filesystem::create_directories(out);
  std::ofstream(out / "module.v") << emit_verilog(b.ir);
  nlohmann::json meta = dump_meta(b.ir, bindings);
  meta["word_bytes"] = word_bytes;
  meta["inputs"] = inputs;
  std::ofstream(out / "bindings.json") << meta.dump(2) << '\n';
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 4)
    return 2;
  const std::string mode = argv[1];
  try {
    if (mode == "adapter" && (argc == 5 || argc == 6)) {
      const unsigned wide = static_cast<unsigned>(std::stoul(argv[2]));
      const unsigned narrow = static_cast<unsigned>(std::stoul(argv[3]));
      const std::filesystem::path out = argv[4];
      const std::string fault = argc == 6 ? argv[5] : "";
      return emit_req_adapter(wide, narrow, out, fault);
    }
    if (mode == "response_adapter" && (argc == 5 || argc == 6)) {
      const unsigned wide = static_cast<unsigned>(std::stoul(argv[2]));
      const unsigned narrow = static_cast<unsigned>(std::stoul(argv[3]));
      const std::filesystem::path out = argv[4];
      const std::string fault = argc == 6 ? argv[5] : "";
      return emit_rsp_adapter(wide, narrow, out, fault);
    }
    if (mode == "half_pipe" && argc == 4) {
      return emit_half_pipe(static_cast<unsigned>(std::stoul(argv[2])), argv[3]);
    }
    if (mode == "switch_output" && (argc == 4 || argc == 5)) {
      const unsigned word = static_cast<unsigned>(std::stoul(argv[2]));
      const unsigned inputs = argc == 5 ? static_cast<unsigned>(std::stoul(argv[4])) : 4U;
      return emit_switch_output(word, inputs, argv[3]);
    }
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  return 2;
}
