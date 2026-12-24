#include "core/axi4_initiator.hpp"
#include "core/axi4_outlet.hpp"
#include "core/axi4_packetizer.hpp"
#include "core/axi4_width_clamp.hpp"
#include "core/cone_walk.hpp"
#include "core/error_logger.hpp"
#include "core/exchange_composition.hpp"
#include "core/ir_cone.hpp"
#include "core/network_plan.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <regex>
#include <set>
#include <sstream>
#include <string>

namespace {
// Two initiators of different widths and two targets of different protocols. The same text with
// axi4 in place of axi5 gives the expected hardware.
const char *const yaml = R"(schema_version: 10
name: axi5_ports
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu, clock_domain: main, protocol: PORT, data_width: 64, id_width: 3, len_width: 8,
     max_outstanding: 4, user_width: 2, user_flags: {owner: 'user[1]'}, response_user_width: 3}
  - {name: dma, clock_domain: main, protocol: PORT, data_width: 32, user_flags: {owner: 1}}
targets:
  - {name: ram, clock_domain: main, protocol: PORT, data_width: 32, len_width: 8,
     attributes: amba, user: [owner], response_user_width: 3,
     mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: uart, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x10000', size: '0x1000'}]}
transport: {data_width: 32, user_flags: [owner], response_user_bits: 3}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
std::string with(const std::string &protocol) {
  return std::regex_replace(yaml, std::regex("PORT"), protocol);
}
nocloom::Definition parsed(const std::string &text) {
  const auto result = nocloom::config::parse(text, "axi5_ports.yaml");
  REQUIRE(result);
  return result.value().definition;
}
const std::string &artifact(const nocloom::ArtifactSet &set, const std::string &suffix) {
  const auto at =
      std::ranges::find_if(set, [&](const auto &a) { return a.path.ends_with(suffix); });
  REQUIRE(at != set.end());
  return at->text;
}
// The diagnostics of a refused definition.
std::vector<nocloom::Diagnostic> refused(const nocloom::Definition &d) {
  const auto r = nocloom::generate(d);
  REQUIRE_FALSE(r);
  return r.diagnostics();
}
bool has(const std::vector<nocloom::Diagnostic> &list, const std::string &code,
         const std::string &field, const std::string &text = "") {
  return std::ranges::any_of(list, [&](const nocloom::Diagnostic &x) {
    return x.code == code && x.field == field && x.message.find(text) != std::string::npos;
  });
}
} // namespace

TEST_CASE("AXI5 endpoints without properties generate the AXI4 hardware", "[axi5]") {
  using namespace nocloom;
  const auto axi5 = parsed(with("axi5")), axi4 = parsed(with("axi4"));
  CHECK(axi5.initiators[0].protocol == Protocol::Axi5);
  CHECK_FALSE(axi5.initiators[0].axi5);
  GenerationOptions options;
  options.ipxact = true;
  const auto a = generate(axi5, options), b = generate(axi4, options);
  REQUIRE(a);
  REQUIRE(b);
  CHECK(artifact(a.value(), ".v") == artifact(b.value(), ".v"));
  // An explicit object of defaults is the same definition hardware.
  auto explicit_defaults = axi5;
  for (auto &i : explicit_defaults.initiators)
    if (i.protocol == Protocol::Axi5)
      i.axi5 = Axi5Properties{};
  explicit_defaults.targets[0].axi5 = Axi5Properties{};
  const auto c = generate(explicit_defaults, options);
  REQUIRE(c);
  CHECK(artifact(c.value(), ".v") == artifact(a.value(), ".v"));
  const auto &map = artifact(a.value(), ".map.json");
  for (const auto *name : {R"("cpu": "axi5")", R"("dma": "axi5")", R"("ram": "axi5")"})
    CHECK(map.find(name) != std::string::npos);
  CHECK(artifact(b.value(), ".map.json").find(R"(": "axi5")") == std::string::npos);
  const auto &xml = artifact(a.value(), ".xml");
  CHECK(xml.find(R"(spirit:library="AMBA5" spirit:name="AXI5" spirit:version="r0p0_0")") !=
        std::string::npos);
  CHECK(xml.find(R"(spirit:library="AMBA4" spirit:name="AXI4")") == std::string::npos);
}

TEST_CASE("AXI5 interface check mode and access are local to each port", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("ace5_lite"));
  d.initiators[0].access = Access::ReadOnly;
  d.initiators[0].axi5 = Axi5Properties{.interface_check = Axi5InterfaceCheck::All};
  d.targets[0].axi5 = Axi5Properties{.interface_check = Axi5InterfaceCheck::Data};
  const auto generated = generate(d);
  REQUIRE(generated);
  const auto &rtl = artifact(generated.value(), ".v");
  for (const auto *port : {"nl_i_cpu_arctlchk2", "nl_i_cpu_rdatachk", "nl_i_cpu_check_error",
                           "nl_t_ram_wdatachk", "nl_t_ram_rdatachk", "nl_t_ram_check_error"})
    CHECK(rtl.find(port) != std::string::npos);
  for (const auto *port : {"nl_i_cpu_awvalidchk", "nl_i_cpu_wdatachk", "nl_i_dma_check_error",
                           "nl_t_ram_brespchk", "nl_t_uart_check_error"})
    CHECK(rtl.find(port) == std::string::npos);
}

TEST_CASE("AXI5 properties outside the supported set are refused", "[axi5]") {
  using namespace nocloom;
  const auto base = parsed(with("axi5"));
  const auto source = [&](const std::function<void(Axi5Properties &)> &edit) {
    auto d = base;
    d.initiators[0].axi5 = Axi5Properties{};
    edit(*d.initiators[0].axi5);
    return refused(d);
  };
  const auto target = [&](const std::function<void(Axi5Properties &)> &edit) {
    auto d = base;
    d.targets[0].axi5 = Axi5Properties{};
    edit(*d.targets[0].axi5);
    return refused(d);
  };
  // The object needs an axi5 endpoint.
  {
    auto d = parsed(with("axi4"));
    d.targets[0].axi5 = Axi5Properties{};
    CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "targets[0].axi5", "protocol: axi5"));
  }
  CHECK(has(source([](auto &p) { p.mec = true; }), "NCL_AXI5_UNSUPPORTED", "initiators[0].axi5.mec",
            "MEC_Support"));
  CHECK(has(source([](auto &p) { p.interface_check = static_cast<Axi5InterfaceCheck>(99); }),
            "NCL_AXI5_PROPERTIES", "initiators[0].axi5.interface_check"));
  CHECK(has(target([](auto &p) { p.dvm = Axi5Dvm::Receiver; }), "NCL_AXI5_UNSUPPORTED",
            "targets[0].axi5.dvm", "DVM_v9.2"));
  CHECK(has(source([](auto &p) { p.flow_control = Axi5FlowControl::Credited; }),
            "NCL_AXI5_UNSUPPORTED", "initiators[0].axi5.flow_control", "Shared_Credits_W"));
  CHECK(has(source([](auto &p) { p.cache_line_bytes = 128; }), "NCL_AXI5_UNSUPPORTED",
            "initiators[0].axi5.cache_line_bytes", "Cache_Line_Size"));
  CHECK(has(source([](auto &p) { p.cache_line_bytes = 96; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.cache_line_bytes"));
  CHECK(has(source([](auto &p) { p.subsystem_id_width = 9; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.subsystem_id_width"));
  CHECK(has(source([](auto &p) { p.max_transaction_bytes = 32; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.max_transaction_bytes"));
  CHECK(has(source([](auto &p) { p.write_loop_width = 9; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.write_loop_width"));
  CHECK(has(source([](auto &p) { p.pas_width = 4; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.pas_width"));
  CHECK(has(source([](auto &p) { p.read_snoop_width = 5; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.read_snoop_width"));
  // IHI 0022 Issue L A4.5.1: AxPROT or the AxPRIV, AxINST and AxPAS signals.
  CHECK(has(source([](auto &p) { p.priv_inst = true; }), "NCL_AXI5_PROPERTIES",
            "initiators[0].axi5.prot"));
  // A target issues bursts of every shape.
  for (const auto &[key, member] : {std::pair{"regular_only", &Axi5Properties::regular_only},
                                    std::pair{"wrap_line_only", &Axi5Properties::wrap_line_only},
                                    std::pair{"no_fixed_bursts", &Axi5Properties::no_fixed_bursts}})
    CHECK(has(target([member](Axi5Properties &p) { p.*member = true; }), "NCL_AXI5_UNSUPPORTED",
              std::string("targets[0].axi5.") + key));
  // An initiator only declares them.
  {
    auto d = base;
    d.initiators[0].axi5 = Axi5Properties{};
    auto &p = *d.initiators[0].axi5;
    p.regular_only = p.wrap_line_only = p.no_fixed_bursts = p.device_normal_independence = true;
    p.max_transaction_bytes = 64;
    CHECK(generate(d));
  }
}

TEST_CASE("A target ID port has at most 31 bits and its diagnostic names the protocol", "[axi5]") {
  using namespace nocloom;
  for (const auto &[protocol, name] : std::map<Protocol, std::string>{
           {Protocol::Axi5, "AXI5"}, {Protocol::Axi4, "AXI4"}, {Protocol::Axi3, "AXI3"}}) {
    auto d = parsed(with("axi4"));
    d.targets[0].protocol = protocol;
    // An AXI3 length port has four bits.
    d.targets[0].len_width.reset();
    d.targets[0].id_width = 31;
    CHECK(generate(d));
    d.targets[0].id_width = 32;
    const auto list = refused(d);
    CHECK(has(list, "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[0].id_width",
              name + " target ID ports have 0 to 31 bits"));
    CHECK_FALSE(has(list, "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[0].id_width", "Only"));
  }
  auto d = parsed(with("axi5"));
  d.targets[0].len_width = 9;
  CHECK(has(refused(d), "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[0].len_width",
            "AXI5 target length ports have 4 to 8 bits"));
  d = parsed(with("axi5"));
  d.targets[1].id_width = 4;
  CHECK(has(refused(d), "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[1].id_width",
            "Only full AXI targets have ID ports"));
}

TEST_CASE("Exclusive diagnostics name AXI5 among the protocols with AxLOCK", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  d.targets[0].exclusive = ExclusiveAccess::Target;
  d.targets[0].exclusive_owner_flags = {"owner"};
  CHECK(generate(d));
  d.targets[1].exclusive = ExclusiveAccess::Target;
  CHECK(has(refused(d), "NCL_TARGET_EXCLUSIVE", "targets[1].exclusive",
            "Only AXI5, ACE5-Lite, AXI4, AXI3 and AHB5 targets have exclusive ports"));
  d = parsed(with("axi5"));
  d.targets[0].exclusive = ExclusiveAccess::Network;
  for (auto &i : d.initiators)
    i.access = Access::ReadOnly;
  CHECK(has(refused(d), "NCL_TARGET_EXCLUSIVE", "targets[0].exclusive",
            "No read-write AXI5, ACE5-Lite, AXI4 or AXI3 initiator"));
}

// text with its first from replaced by to.
std::string swapped(std::string text, const std::string &from, const std::string &to) {
  const auto at = text.find(from);
  REQUIRE(at != std::string::npos);
  return text.replace(at, from.size(), to);
}
// A diagnostic of the plan of text, located in the source map of the parsed text.
std::optional<nocloom::Diagnostic> located(const std::string &text, const std::string &code) {
  const auto parsed = nocloom::config::parse(text, "located.yaml");
  REQUIRE(parsed);
  const auto plan = nocloom::make_plan(parsed.value().definition, &parsed.value().sources);
  REQUIRE_FALSE(plan);
  const auto &list = plan.diagnostics();
  const auto at = std::ranges::find(list, code, &nocloom::Diagnostic::code);
  return at == list.end() ? std::nullopt : std::optional{*at};
}

TEST_CASE("User width and scheduling diagnostics name AXI5 and ACE5-Lite at the field", "[axi5]") {
  using namespace nocloom;
  for (const std::string protocol : {"axi5", "ace5_lite"}) {
    INFO(protocol);
    auto d =
        located(swapped(with(protocol), "user_width: 2,", "user_width: 257,"), "NCL_USER_FLAGS");
    REQUIRE(d);
    CHECK(d->field == "initiators[0].user_width");
    CHECK(d->message.starts_with(
        "AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite initiator user widths are 1 to 256 bits"));
    REQUIRE(d->location);
    CHECK(d->location->line == 9);
    d = located(swapped(with(protocol), "response_user_width: 3,\n", "response_user_width: 257,\n"),
                "NCL_USER_FLAGS");
    REQUIRE(d);
    CHECK(d->field == "targets[0].response_user_width");
    CHECK(d->message == "AXI target BUSER and RUSER ports have 1 to 256 bits");
    REQUIRE(d->location);
    CHECK(d->location->line == 13);
    d = located(swapped(with(protocol), "protocol: apb4, data_width: 32, attributes: amba,",
                        "protocol: apb4, data_width: 32, attributes: amba, user: [owner],"),
                "NCL_USER_FLAGS");
    REQUIRE(d);
    CHECK(d->field == "targets[1].user");
    CHECK(d->message == "Only AXI5, ACE5-Lite, AXI4, AXI3, AXI4-Lite, APB5 and AHB5 targets have "
                        "user ports");
    REQUIRE(d->location);
    CHECK(d->location->line == 15);
    // Levels with a target narrower than the transport: the target's data_width, not the exchange.
    const std::string levels = R"(schema_version: 10
name: levels
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
transport: {data_width: 64}
initiators:
  - {name: s0, clock_domain: main, protocol: PORT, data_width: 64, qos: {levels: {read: 1}}}
targets:
  - {name: t0, clock_domain: main, protocol: PORT, data_width: 32, attributes: amba,
     mappings: [{base: '0x0', size: '0x10000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto narrow = std::regex_replace(levels, std::regex("PORT"), protocol);
    d = located(narrow, "NCL_QOS_PROFILE");
    REQUIRE(d);
    CHECK(d->field == "targets[0].data_width");
    CHECK(d->message.starts_with("Scheduling levels require AXI5, ACE5-Lite, AXI4, AXI3, AHB-Lite "
                                 "or AHB5 sources to AXI5, ACE5-Lite, AXI4 or AXI3 targets"));
    REQUIRE(d->location);
    CHECK(d->location->line == 11);
    const auto key = narrow.find("32, attributes");
    CHECK(d->location->column == key - narrow.rfind('\n', key));
    // A target wider than the transport and one-direction endpoints carry levels. An exclusive
    // target names its own key.
    CHECK(generate(
        parsed(swapped(narrow, "data_width: 32, attributes", "data_width: 128, attributes"))));
    const auto same = swapped(narrow, "data_width: 32, attributes", "data_width: 64, attributes");
    auto plain = parsed(same);
    CHECK(generate(plain));
    for (const auto access : {Access::ReadOnly, Access::WriteOnly}) {
      plain = parsed(same);
      plain.initiators[0].access = access;
      CHECK(generate(plain));
      plain.targets[0].access = access;
      CHECK(generate(plain));
    }
    plain = parsed(same);
    plain.targets[0].exclusive = ExclusiveAccess::Network;
    CHECK(has(refused(plain), "NCL_QOS_PROFILE", "targets[0].exclusive", "AXI5, ACE5-Lite"));
  }
}

TEST_CASE("AXI5 constraint properties hold for every connected pair", "[axi5]") {
  using namespace nocloom;
  const auto base = parsed(with("axi5"));
  auto d = base;
  d.initiators[0].axi5 = Axi5Properties{};
  d.initiators[0].axi5->consistent_decerr = true;
  // The AXI target can return DECERR on part of a cache line. The APB target cannot.
  const auto list = refused(d);
  CHECK(has(list, "NCL_AXI5_PROPERTIES", "initiators[0].axi5.consistent_decerr", "Target ram"));
  CHECK_FALSE(
      has(list, "NCL_AXI5_PROPERTIES", "initiators[0].axi5.consistent_decerr", "Target uart"));
  d.targets[0].axi5 = Axi5Properties{};
  d.targets[0].axi5->consistent_decerr = true;
  CHECK(generate(d));
  // A mapping below one cache line leaves a decode miss inside a line.
  auto small = d;
  small.targets[1].mappings[0].size = 0x20;
  CHECK(has(refused(small), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.consistent_decerr",
            "Target uart"));
  // SLVERR for every failure also meets the property.
  auto slverr = base;
  slverr.initiators[0].axi5 = Axi5Properties{};
  slverr.initiators[0].axi5->consistent_decerr = true;
  slverr.initiators[0].slverr_only = true;
  CHECK(generate(slverr));
  // Device_Normal_Independence at a target needs it at each reaching initiator.
  auto order = base;
  order.targets[0].axi5 = Axi5Properties{};
  order.targets[0].axi5->device_normal_independence = true;
  order.initiators[0].axi5 = order.targets[0].axi5;
  CHECK(has(refused(order), "NCL_AXI5_PROPERTIES", "targets[0].axi5.device_normal_independence",
            "Initiator dma"));
  order.initiators[1].axi5 = order.targets[0].axi5;
  CHECK(generate(order));
}

TEST_CASE("The axi5 object reads every field and refuses other interface classes", "[axi5]") {
  using namespace nocloom;
  const auto read = [](const std::string &object) {
    return config::parse(
        std::regex_replace(with("axi5"), std::regex("protocol: axi5, data_width: 32, user"),
                           "protocol: axi5, data_width: 32, axi5: " + object + ", user"),
        "axi5_ports.yaml");
  };
  const auto all = read("{mpam: partid_12, subsystem_id_width: 8, nsaid: true, pbha: true, "
                        "trace: true, poison: true, unique_id: true, write_loop_width: 3, "
                        "read_loop_width: 4, prot: false, priv_inst: true, pas_width: 1, "
                        "cache: false, max_transaction_bytes: 256, mte: standard, "
                        "untranslated: v4, sid_width: 16, ssid_width: 10, mmu_flow: true, "
                        "unstash_translation: true, cache_stash: full, interface_check: all, dvm: "
                        "receiver, flow_control: credited, shareable: true, write_snoop_width: "
                        "5, read_snoop_width: 4, cache_line_bytes: 128}");
  REQUIRE(all);
  const auto &p = *all.value().definition.initiators[1].axi5;
  CHECK(p.mpam == Axi5Mpam::PartId12);
  CHECK(p.subsystem_id_width == 8);
  CHECK((p.nsaid && p.pbha && p.trace && p.poison && p.unique_id && !p.prot && p.priv_inst &&
         !p.cache));
  CHECK(p.write_loop_width == 3);
  CHECK(p.read_loop_width == 4);
  CHECK(p.pas_width == 1);
  CHECK(p.max_transaction_bytes == 256);
  CHECK(p.mte == Axi5Tagging::Standard);
  CHECK(p.untranslated == Axi5Untranslated::V4);
  CHECK(p.sid_width == 16);
  CHECK(p.ssid_width == 10);
  CHECK(p.mmu_flow);
  CHECK(p.unstash_translation);
  CHECK(p.cache_stash == Axi5CacheStash::Full);
  CHECK(p.interface_check == Axi5InterfaceCheck::All);
  CHECK(p.dvm == Axi5Dvm::Receiver);
  CHECK(p.flow_control == Axi5FlowControl::Credited);
  CHECK(p.shareable == true);
  CHECK(p.write_snoop_width == 5U);
  CHECK(p.read_snoop_width == 4U);
  CHECK(p.cache_line_bytes == 128);
  const auto code = [&](const std::string &object) {
    const auto r = read(object);
    REQUIRE_FALSE(r);
    return r.diagnostics().front().code;
  };
  CHECK(code("{mpam: partid_10}") == "NCL_AXI5_PROPERTIES");
  CHECK(code("{region: 1}") == "NCL_SCHEMA_UNKNOWN_FIELD");
  CHECK(code("{trace: 1}") == "NCL_SCHEMA_TYPE");
  for (const auto *name : {"axi5_lite", "ace5_lite_dvm", "ace5_lite_acp"}) {
    const auto r = config::parse(std::regex_replace(with("axi5"), std::regex("protocol: apb4"),
                                                    std::string("protocol: ") + name),
                                 "axi5_ports.yaml");
    REQUIRE_FALSE(r);
    CHECK(r.diagnostics().front().code == "NCL_UNSUPPORTED_PROTOCOL");
    CHECK(r.diagnostics().front().message.find("interface class") != std::string::npos);
  }
}

// Each rejected property of the manual's property table names a field whose value the validator
// refuses with a diagnostic that names the property.
TEST_CASE("Each rejected property of the manual has a diagnostic", "[axi5]") {
  using namespace nocloom;
  const auto read = [](const char *page) {
    std::ifstream in(std::string(NOCLOOM_SOURCE_DIR) + "/docs/" + page);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
  };
  const auto manual = read("axi5.md"), properties = read("axi5-properties.md");
  // The field table: the field and the properties each one declares.
  std::map<std::string, std::string> declared;
  const std::regex field_row(R"(\n\| `([a-z_0-9]+)` \| ([^|]+) \|)");
  const auto fields = manual.substr(0, manual.find("## Constraints"));
  for (std::sregex_iterator it(fields.begin(), fields.end(), field_row), end; it != end; ++it)
    declared[(*it)[1]] = (*it)[2];
  const auto start = properties.find("## Rejected properties");
  REQUIRE(start != std::string::npos);
  const auto rejected = properties.substr(start, properties.find("## Interface classes") - start);
  const std::regex rejected_row(R"(\n\| ([A-Za-z_0-9.]+) \| )");
  unsigned rows = 0;
  for (std::sregex_iterator it(rejected.begin(), rejected.end(), rejected_row), end; it != end;
       ++it) {
    const std::string property = (*it)[1];
    if (property == "Property")
      continue;
    ++rows;
    // The field that declares the property and a value that enables it.
    const auto field = std::ranges::find_if(declared, [&](const auto &row) {
      return std::regex_search(
          row.second,
          std::regex("(^|[ ,])" + std::regex_replace(property, std::regex(R"(\.)"), R"(\.)") +
                     "($|[ ,])"));
    });
    if (property == "USER_DATA_WIDTH" || property == "REGION_Present") {
      CHECK(field == declared.end());
      continue;
    }
    INFO(property);
    REQUIRE(field != declared.end());
    static const std::map<std::string, std::string> values{
        {"mpam", "partid_9"},      {"subsystem_id_width", "1"},  {"write_loop_width", "1"},
        {"read_loop_width", "1"},  {"pas_width", "2"},           {"cache_stash", "basic"},
        {"dvm", "receiver"},       {"flow_control", "credited"}, {"write_snoop_width", "4"},
        {"read_snoop_width", "4"}, {"cache_line_bytes", "128"},  {"prot", "false"},
        {"cache", "false"}};
    auto key = field->first;
    // PAS_WIDTH of one bit needs prot: false.
    std::string object = "{" + key + ": " +
                         (values.contains(key) ? values.at(key) : std::string("true")) +
                         (key == "pas_width" || key == "priv_inst" ? ", prot: false" : "") + "}";
    if (property == "PAS_WIDTH")
      object = "{pas_width: 1, prot: false}";
    const auto r = config::parse(
        std::regex_replace(with("axi5"), std::regex("protocol: axi5, data_width: 32, user"),
                           "protocol: axi5, data_width: 32, axi5: " + object + ", user"),
        "axi5_ports.yaml");
    REQUIRE(r);
    const auto generated = generate(r.value().definition);
    REQUIRE_FALSE(generated);
    CHECK(std::ranges::any_of(generated.diagnostics(), [&](const Diagnostic &x) {
      return x.code == "NCL_AXI5_UNSUPPORTED" &&
             (x.message.find(property) != std::string::npos ||
              x.message.find(field->second.substr(0, field->second.find(','))) !=
                  std::string::npos);
    }));
  }
  CHECK(rows == 27);
  // The property table lists each of the 97 properties of the specification once.
  const auto &table = properties;
  const std::regex any_row(R"(\n\| ([A-Z][A-Za-z_0-9.]+) \| )");
  std::set<std::string> names;
  unsigned count = 0;
  for (std::sregex_iterator it(table.begin(), table.end(), any_row), end; it != end; ++it)
    if (const std::string name = (*it)[1]; name != "Property" && name != "Class" &&
                                           name != "Pass" && name != "Interpreted" &&
                                           name != "Rejected") {
      names.insert(name);
      ++count;
    }
  CHECK(count == 97);
  CHECK(names.size() == 97);
}

TEST_CASE("AXI5 request attribute ports follow the declared properties", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  auto &cpu = d.initiators[0].axi5.emplace();
  cpu.mpam = Axi5Mpam::PartId12;
  cpu.subsystem_id_width = 3;
  cpu.nsaid = cpu.pbha = true;
  cpu.prot = cpu.cache = false;
  cpu.priv_inst = true;
  cpu.pas_width = 1;
  d.initiators[1].axi5.emplace().subsystem_id = 9;
  auto &ram = d.targets[0].axi5.emplace();
  ram.mpam = Axi5Mpam::PartId12;
  ram.subsystem_id_width = 4;
  ram.nsaid = true;
  ram.prot = false;
  ram.pas_width = 1;
  const auto r = generate(d);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  for (const auto *port :
       {"[13:0] nl_i_cpu_awmpam,", "[2:0] nl_i_cpu_arsubsysid,", "[3:0] nl_i_cpu_awnsaid,",
        "[3:0] nl_i_cpu_arpbha,", " nl_i_cpu_awpriv,", " nl_i_cpu_arinst,", " nl_i_cpu_awpas,",
        "[13:0] nl_t_ram_armpam,", "[3:0] nl_t_ram_awsubsysid,", "[3:0] nl_t_ram_arnsaid,",
        " nl_t_ram_awpas,", "[3:0] nl_t_ram_arcache,"})
    CHECK(rtl.find(port) != std::string::npos);
  for (const auto *absent : {"nl_i_cpu_awprot", "nl_i_cpu_awcache", "nl_t_ram_awprot",
                             "nl_t_ram_awpriv", "nl_t_ram_awpbha", "nl_i_dma_awmpam"})
    CHECK(rtl.find(absent) == std::string::npos);
  // A target port holds the attributes of each initiator that reaches it.
  auto narrow = d;
  narrow.targets[0].axi5->subsystem_id_width = 2;
  CHECK(has(refused(narrow), "NCL_AXI5_PROPERTIES", "targets[0].axi5.subsystem_id_width",
            "initiator cpu"));
  narrow.targets[0].axi5->subsystem_id_width = 3;
  CHECK(has(refused(narrow), "NCL_AXI5_PROPERTIES", "targets[0].axi5.subsystem_id_width",
            "initiator dma"));
  auto partid = d;
  partid.targets[0].axi5->mpam = Axi5Mpam::PartId9;
  CHECK(has(refused(partid), "NCL_AXI5_PROPERTIES", "targets[0].axi5.mpam", "initiator cpu"));
  // The constant subsystem ID belongs to an initiator without the port.
  auto constant = d;
  constant.initiators[0].axi5->subsystem_id = 1;
  CHECK(has(refused(constant), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.subsystem_id"));
  constant = d;
  constant.targets[0].axi5->subsystem_id = 1;
  CHECK(has(refused(constant), "NCL_AXI5_PROPERTIES", "targets[0].axi5.subsystem_id"));
  // A mapping for a signal the target omits would be ignored.
  auto mapping = d;
  mapping.targets[0].axi5->cache = false;
  mapping.targets[0].attributes->read_cache[0] = {AttributeSource::One};
  CHECK(has(refused(mapping), "NCL_TARGET_ATTRIBUTES", "targets[0].attributes"));
  mapping = d;
  mapping.targets[0].axi5->pas_width = 0;
  mapping.targets[0].attributes->prot[0] = {AttributeSource::One};
  CHECK(has(refused(mapping), "NCL_TARGET_ATTRIBUTES", "targets[0].attributes"));
  mapping.targets[0].attributes = TargetAttributes::zero();
  CHECK(generate(mapping));
}

TEST_CASE("Targets drive AxREGION from the address map and AxQOS from the level", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi4"));
  d.targets[0].region_port = true;
  d.targets[0].mappings[0].region = 7;
  d.targets[0].axqos_levels = {0, 1, 2, 3, 4, 5, 6, 7};
  const auto r = generate(d);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  for (const auto *port : {"[3:0] nl_t_ram_awregion,", "[3:0] nl_t_ram_arregion,",
                           "[3:0] nl_t_ram_awqos,", "[3:0] nl_t_ram_arqos,"})
    CHECK(rtl.find(port) != std::string::npos);
  CHECK(rtl.find("nl_i_cpu_awregion") == std::string::npos);
  for (const auto *suffix : {".map.json", ".bundle.json"}) {
    const auto doc = nlohmann::json::parse(artifact(r.value(), suffix));
    const auto &contract = doc.at("definition").at("contract");
    const auto &present = contract.at("omitted_attributes");
    for (const auto &[field, ports] : present.items()) {
      const std::string signal = field == "AxQOS_present_on" ? "qos" : "region";
      CHECK(ports.size() == 2);
      for (const auto *channel : {"aw", "ar"}) {
        const auto port = std::string("nl_t_ram_") + channel + signal;
        CHECK(std::find(ports.begin(), ports.end(), port) != ports.end());
      }
    }
    CHECK(present.contains("AxREGION_present_on"));
    CHECK(contract.at("arbitration").at("qos").at("physical_AxQOS") ==
          present.at("AxQOS_present_on"));
  }
  auto compact = d;
  compact.targets[0].name = "ram_DECERR";
  for (auto &source : compact.initiators)
    source.slverr_only = true;
  compact.transport->compact_failure_responses = true;
  const auto compact_result = generate(compact);
  REQUIRE(compact_result);
  const auto compact_map = nlohmann::json::parse(artifact(compact_result.value(), ".map.json"));
  const auto &ports = compact_map.at("definition").at("contract").at("omitted_attributes");
  CHECK(ports.at("AxQOS_present_on").size() == 2);
  for (const auto &port : ports.at("AxQOS_present_on"))
    CHECK(port.get<std::string>().starts_with("nl_t_ram_DECERR_"));
  const auto refused_at = [&](auto edit, const std::string &code, const std::string &field) {
    auto bad = d;
    edit(bad);
    CHECK(has(refused(bad), code, field));
  };
  refused_at([](Definition &x) { x.targets[0].mappings[0].region = 16; }, "NCL_TARGET_REGION",
             "targets[0].mappings[0].region");
  refused_at([](Definition &x) { x.targets[0].region_port = false; }, "NCL_TARGET_REGION",
             "targets[0].mappings[0].region");
  refused_at([](Definition &x) { x.targets[1].region_port = true; }, "NCL_TARGET_REGION",
             "targets[1].region_port");
  refused_at([](Definition &x) { x.targets[0].axqos_levels.pop_back(); }, "NCL_QOS_MAP",
             "targets[0].axqos_levels");
  refused_at([](Definition &x) { x.targets[0].axqos_levels[3] = 16; }, "NCL_QOS_MAP",
             "targets[0].axqos_levels");
  refused_at([](Definition &x) { x.targets[0].axqos_levels[3] = 0; }, "NCL_QOS_MAP",
             "targets[0].axqos_levels");
  refused_at([](Definition &x) { x.targets[1].axqos_levels.assign(8, 1); }, "NCL_QOS_MAP",
             "targets[1].axqos_levels");
  // An initiator has no AxREGION port (IHI 0022 Issue L, A4.7.1).
  const auto parsed_region = config::parse(
      std::regex_replace(with("axi5"), std::regex("protocol: axi5, data_width: 32, user"),
                         "protocol: axi5, data_width: 32, region_port: true, user"),
      "axi5_ports.yaml");
  REQUIRE_FALSE(parsed_region);
  CHECK(parsed_region.diagnostics().front().code == "NCL_TARGET_REGION");
  // A wider initiator with an AxQOS map keeps its level through the width clamp. Levels need a
  // network of AXI targets alone.
  auto wide = d;
  wide.targets.pop_back();
  wide.initiators[0].qos.axqos_map = {0, 1, 2, 3};
  wide.initiators[0].max_outstanding.reset();
  wide.initiators[1].qos.levels = {1, 1};
  CHECK(generate(wide));
}

TEST_CASE("AXI5 data user ports carry one group per data byte", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  d.transport->data_user_bits_per_byte = 2;
  d.initiators[0].data_user_width = 16; // 64 bits
  d.targets[0].data_user_width = 8;     // 32 bits
  const auto r = generate(d);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  // RUSER holds the response user bits low and the data user bits above them (A12.5.3).
  for (const auto *port : {"[15:0] nl_i_cpu_wuser,", "[18:0] nl_i_cpu_ruser,",
                           "[7:0] nl_t_ram_wuser,", "[10:0] nl_t_ram_ruser,"})
    CHECK(rtl.find(port) != std::string::npos);
  CHECK(rtl.find("nl_i_dma_wuser") == std::string::npos);
  const auto refused_at = [&](auto edit, const std::string &code, const std::string &field) {
    auto bad = d;
    edit(bad);
    CHECK(has(refused(bad), code, field));
  };
  // The data side opens for the widths its tests cover.
  refused_at(
      [](Definition &x) {
        x.initiators[0].data_width = 256;
        x.initiators[0].data_user_width = 64;
        x.initiators[0].max_outstanding.reset();
      },
      "NCL_AXI5_DATA_WIDTH", "initiators[0].data_width");
  refused_at([](Definition &x) { x.initiators[0].data_user_width = 15; }, "NCL_DATA_USER_WIDTH",
             "initiators[0].data_user_width");
  refused_at([](Definition &x) { x.transport->data_user_bits_per_byte = 0; }, "NCL_DATA_USER_WIDTH",
             "targets[0].data_user_width");
  refused_at(
      [](Definition &x) {
        x.targets[0].protocol = Protocol::Axi4;
        x.targets[0].axi5.reset();
      },
      "NCL_APB5_DATA_USER_WIDTH", "targets[0].data_user_width");
}

TEST_CASE("AXI5 poison ports have one bit for each eight bytes", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  d.initiators[0].axi5.emplace().poison = true; // 64 bits
  d.targets[0].axi5.emplace().poison = true;    // 32 bits
  d.initiators[0].data_width = 128;
  d.initiators[0].max_outstanding.reset();
  const auto r = generate(d);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  for (const auto *port : {"[1:0] nl_i_cpu_wpoison,", "[1:0] nl_i_cpu_rpoison,",
                           " nl_t_ram_wpoison,", " nl_t_ram_rpoison,"})
    CHECK(rtl.find(port) != std::string::npos);
  CHECK(rtl.find("nl_i_dma_wpoison") == std::string::npos);
  auto wide = d;
  wide.targets[0].data_width = 256;
  CHECK(has(refused(wide), "NCL_AXI5_DATA_WIDTH", "targets[0].data_width"));
  wide.targets[0].protocol = Protocol::Ace5Lite;
  CHECK(has(refused(wide), "NCL_AXI5_DATA_WIDTH", "targets[0].data_width"));
}

TEST_CASE("AXI5 unique ID and loopback ports return the request values", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  auto &cpu = d.initiators[0].axi5.emplace();
  cpu.unique_id = true;
  cpu.write_loop_width = 3;
  cpu.read_loop_width = 8;
  auto &ram = d.targets[0].axi5.emplace();
  ram.unique_id = true;
  ram.write_loop_width = 2;
  const auto r = generate(d);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  for (const auto *port : {" nl_i_cpu_awidunq,", " nl_i_cpu_bidunq,", " nl_i_cpu_aridunq,",
                           " nl_i_cpu_ridunq,", "[2:0] nl_i_cpu_awloop,", "[2:0] nl_i_cpu_bloop,",
                           "[7:0] nl_i_cpu_arloop,", "[7:0] nl_i_cpu_rloop,", " nl_t_ram_awidunq,",
                           " nl_t_ram_bidunq,", "[1:0] nl_t_ram_awloop,", "[1:0] nl_t_ram_bloop,"})
    CHECK(rtl.find(port) != std::string::npos);
  for (const auto *absent : {"nl_i_dma_awidunq", "nl_t_ram_arloop", "nl_t_ram_rloop"})
    CHECK(rtl.find(absent) == std::string::npos);
  auto wide = d;
  wide.initiators[0].axi5->read_loop_width = 9;
  CHECK(has(refused(wide), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.read_loop_width"));
}

TEST_CASE("AXI5 trace ports carry the request bit and follow the data", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  d.initiators[0].axi5.emplace().trace = true;
  d.targets[0].axi5.emplace().trace = true;
  const auto r = generate(d);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  for (const auto *port :
       {" nl_i_cpu_awtrace,", " nl_i_cpu_artrace,", " nl_i_cpu_wtrace,", " nl_i_cpu_btrace,",
        " nl_i_cpu_rtrace,", " nl_t_ram_awtrace,", " nl_t_ram_artrace,", " nl_t_ram_wtrace,",
        " nl_t_ram_btrace,", " nl_t_ram_rtrace,"})
    CHECK(rtl.find(port) != std::string::npos);
  CHECK(rtl.find("nl_i_dma_awtrace") == std::string::npos);
  auto wide = d;
  wide.initiators[0].data_width = 512;
  wide.initiators[0].max_outstanding.reset();
  CHECK(has(refused(wide), "NCL_AXI5_DATA_WIDTH", "initiators[0].data_width"));
  wide.initiators[0].protocol = Protocol::Ace5Lite;
  CHECK(has(refused(wide), "NCL_AXI5_DATA_WIDTH", "initiators[0].data_width"));
}

namespace {
// The expression that drives a net, through plain assignments of one net to another.
std::string driver(const std::string &rtl, std::string net) {
  for (int hop = 0; hop < 64; ++hop) {
    std::smatch m;
    if (!std::regex_search(rtl, m, std::regex("assign " + net + " = ([^;]+);")))
      return {};
    const std::string value = m[1];
    if (!std::regex_match(value, std::regex("[A-Za-z_][A-Za-z0-9_]*")))
      return value;
    net = value;
  }
  return {};
}
} // namespace

TEST_CASE("Targets drive NSAID zero outside the Non-secure address space", "[axi5]") {
  using namespace nocloom;
  // IHI 0022 Issue L, A10.1.1: a request outside the Non-secure address space has NSAID zero.
  // tests/axi5_request_bench.py checks the values in simulation. This test checks which targets
  // can see a Non-secure request at all.
  auto d = parsed(with("axi5"));
  d.initiators[0].axi5.emplace().nsaid = true;
  auto &ram = d.targets[0].axi5.emplace();
  ram.nsaid = true;
  ram.prot = false;
  ram.priv_inst = true;
  const auto zero = [](const Definition &x) {
    const auto r = generate(x);
    REQUIRE(r);
    const auto &rtl = artifact(r.value(), ".v");
    const auto aw = driver(rtl, "nl_t_ram_awnsaid"), ar = driver(rtl, "nl_t_ram_arnsaid");
    REQUIRE_FALSE(aw.empty());
    REQUIRE_FALSE(ar.empty());
    return aw == "4'd0" && ar == "4'd0";
  };
  // Without AxPROT and AxPAS the target sees no Non-secure request.
  CHECK(zero(d));
  // AxPAS or AxPROT shows a Non-secure request, and NSAID passes on it.
  auto pas = d;
  pas.targets[0].axi5->pas_width = 1;
  CHECK_FALSE(zero(pas));
  auto prot = d;
  prot.targets[0].axi5->prot = true;
  prot.targets[0].axi5->priv_inst = false;
  CHECK_FALSE(zero(prot));
}

TEST_CASE("A target's Max_Transaction_Bytes holds every burst that reaches it", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  d.initiators[0].max_outstanding.reset();
  d.targets[0].axi5.emplace().max_transaction_bytes = 64; // a 32-bit target
  // The 64-bit initiator can send a FIXED burst of 128 bytes.
  CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "targets[0].axi5.max_transaction_bytes",
            "Initiator cpu can send a FIXED burst of 128 bytes"));
  auto declared = d;
  declared.initiators[0].axi5.emplace().max_transaction_bytes = 64;
  CHECK(generate(declared));
  auto shorter = d;
  shorter.initiators[0].len_width = 3; // eight transfers of 8 bytes
  CHECK(generate(shorter));
  auto wide = declared;
  wide.initiators[0].data_width = 1024;
  CHECK(has(refused(wide), "NCL_AXI5_PROPERTIES", "targets[0].axi5.max_transaction_bytes",
            "one data word"));
  // A value outside the range gives that diagnostic alone.
  for (const unsigned bytes : {32U, 48U}) {
    auto illegal = d;
    illegal.targets[0].axi5->max_transaction_bytes = bytes;
    const auto list = refused(illegal);
    REQUIRE(list.size() == 1);
    CHECK(has(list, "NCL_AXI5_PROPERTIES", "targets[0].axi5.max_transaction_bytes",
              "power of two from 64 to 4096"));
  }
}

TEST_CASE("ACE5-Lite uses the same target transaction byte limit as AXI5", "[axi5]") {
  using namespace nocloom;
  for (auto source : {Protocol::Axi5, Protocol::Ace5Lite}) {
    for (auto target : {Protocol::Axi5, Protocol::Ace5Lite}) {
      auto d = parsed(with("axi5"));
      d.initiators[0].protocol = source;
      d.initiators[0].max_outstanding.reset();
      d.targets[0].protocol = target;
      d.targets[0].axi5.emplace().max_transaction_bytes = 64;
      const std::string field = "targets[0].axi5.max_transaction_bytes";
      CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", field, "FIXED burst of 128 bytes"));
      d.initiators[0].axi5.emplace().max_transaction_bytes = 64;
      CHECK(generate(d));
      d.initiators[0].data_width = 1024;
      CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", field, "one data word"));
    }
  }
}

TEST_CASE("AXI5 MMU request ports and attributes follow each untranslated version", "[axi5]") {
  using namespace nocloom;
  using namespace nocloom::detail;
  const auto has_port = [](const HardwareIR &ir, std::string_view name, unsigned width) {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    return it != ir.ports.end() && it->width == width;
  };
  const auto absent_port = [](const HardwareIR &ir, std::string_view name) {
    return std::ranges::find(ir.ports, name, &Port::name) == ir.ports.end();
  };

  // Version signal sets from axi5_request_ports.
  {
    Axi5Properties v1;
    v1.untranslated = Axi5Untranslated::V1;
    v1.sid_width = 16;
    v1.ssid_width = 8;
    v1.mmu_flow = true;
    const auto p1 = axi5_request_ports(v1);
    CHECK_FALSE(p1.mmu_valid);
    CHECK(p1.mmu_secsid);
    CHECK(p1.mmu_sid == 16);
    CHECK(p1.mmu_ssid == 8);
    CHECK(p1.mmu_atst);
    CHECK_FALSE(p1.mmu_flow);
    CHECK(p1.mmu_always_valid);

    Axi5Properties v2 = v1;
    v2.untranslated = Axi5Untranslated::V2;
    const auto p2 = axi5_request_ports(v2);
    CHECK_FALSE(p2.mmu_valid);
    CHECK(p2.mmu_secsid);
    CHECK_FALSE(p2.mmu_atst);
    CHECK(p2.mmu_flow);
    CHECK(p2.mmu_always_valid);

    Axi5Properties v3 = v1;
    v3.untranslated = Axi5Untranslated::V3;
    const auto p3 = axi5_request_ports(v3);
    CHECK(p3.mmu_valid);
    CHECK(p3.mmu_secsid);
    CHECK_FALSE(p3.mmu_atst);
    CHECK(p3.mmu_flow);
    CHECK_FALSE(p3.mmu_always_valid);

    Axi5Properties v4 = v1;
    v4.untranslated = Axi5Untranslated::V4;
    CHECK(axi5_request_ports(v4) == p3);
  }

  // Initiator lowers v1 ATST and v3 FLOW+VALID ports and packs MMU attributes below domain.
  {
    Axi5Attributes attr;
    attr.mmu_valid = 1;
    attr.mmu_secsid = 1;
    attr.mmu_sid = 16;
    attr.mmu_ssid = 9; // SSIDV + 8-bit SSID
    attr.mmu_flow = 2;
    attr.domain = 2;
    CHECK(attr.bits() == 31);

    Axi4InitiatorProfile v1_init{"s_v1", 64, 32, 4, 8, true, true, 0};
    v1_init.user_bits = attr.bits();
    v1_init.axi5_attributes = attr;
    Axi5Properties v1;
    v1.untranslated = Axi5Untranslated::V1;
    v1.sid_width = 12;
    v1.ssid_width = 6;
    v1.mmu_flow = true;
    v1_init.axi5_ports = axi5_request_ports(v1);
    const auto hw1 = lower_axi4_initiator(v1_init);
    REQUIRE(hw1);
    const auto &ir1 = hw1.value().ir;
    CHECK(has_port(ir1, "nl_axi_awmmusecsid", 1));
    CHECK(has_port(ir1, "nl_axi_armmusecsid", 1));
    CHECK(has_port(ir1, "nl_axi_awmmusid", 12));
    CHECK(has_port(ir1, "nl_axi_armmusid", 12));
    CHECK(has_port(ir1, "nl_axi_awmmussidv", 1));
    CHECK(has_port(ir1, "nl_axi_awmmussid", 6));
    CHECK(has_port(ir1, "nl_axi_awmmuatst", 1));
    CHECK(absent_port(ir1, "nl_axi_awmmuflow"));
    CHECK(absent_port(ir1, "nl_axi_awmmuvalid"));
    CHECK(has_port(ir1, "nl_wreq_user", attr.bits()));

    Axi4InitiatorProfile v3_init = v1_init;
    v3_init.name = "s_v3";
    Axi5Properties v3 = v1;
    v3.untranslated = Axi5Untranslated::V3;
    v3.sid_width = 16;
    v3.ssid_width = 8;
    v3_init.axi5_ports = axi5_request_ports(v3);
    const auto hw3 = lower_axi4_initiator(v3_init);
    REQUIRE(hw3);
    const auto &ir3 = hw3.value().ir;
    CHECK(has_port(ir3, "nl_axi_awmmuvalid", 1));
    CHECK(has_port(ir3, "nl_axi_armmuvalid", 1));
    CHECK(has_port(ir3, "nl_axi_awmmuflow", 2));
    CHECK(has_port(ir3, "nl_axi_armmuflow", 2));
    CHECK(absent_port(ir3, "nl_axi_awmmuatst"));

    // Invalid MMU widths are rejected at the initiator profile boundary.
    auto bad = v3_init;
    bad.axi5_ports.mmu_sid = 33;
    CHECK_FALSE(lower_axi4_initiator(bad));
    bad = v3_init;
    bad.axi5_ports.mmu_ssid = 21;
    CHECK_FALSE(lower_axi4_initiator(bad));
  }

  // Outlet lowers v1 ATST and v3/v4 MMUVALID+MMUFLOW ports and resizes SID/SSID cleanly.
  {
    Axi5Attributes attr;
    attr.mmu_valid = 1;
    attr.mmu_secsid = 1;
    attr.mmu_sid = 12;
    attr.mmu_ssid = 7; // SSIDV + 6-bit SSID
    attr.mmu_flow = 2;

    Axi4OutletProfile out{"t_v3", 64, 4, 8, 2, true};
    out.user_bits = attr.bits();
    out.axi5_attributes = attr;
    Axi5Properties t3;
    t3.untranslated = Axi5Untranslated::V3;
    t3.sid_width = 16;
    t3.ssid_width = 10;
    t3.mmu_flow = true;
    out.axi5_ports = axi5_request_ports(t3);
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);
    const auto &ir = hw.value().ir;
    CHECK(has_port(ir, "nl_axi_awmmuvalid", 1));
    CHECK(has_port(ir, "nl_axi_armmuvalid", 1));
    CHECK(has_port(ir, "nl_axi_awmmusecsid", 1));
    CHECK(has_port(ir, "nl_axi_awmmusid", 16));
    CHECK(has_port(ir, "nl_axi_awmmussidv", 1));
    CHECK(has_port(ir, "nl_axi_awmmussid", 10));
    CHECK(has_port(ir, "nl_axi_awmmuflow", 2));
    CHECK(absent_port(ir, "nl_axi_awmmuatst"));

    // v1 outlet exposes AxMMUATST and omits AxMMUVALID and AxMMUFLOW.
    Axi4OutletProfile out1 = out;
    out1.name = "t_v1";
    Axi5Properties t1 = t3;
    t1.untranslated = Axi5Untranslated::V1;
    out1.axi5_ports = axi5_request_ports(t1);
    const auto hw1 = lower_axi4_outlet(out1);
    REQUIRE(hw1);
    CHECK(has_port(hw1.value().ir, "nl_axi_awmmuatst", 1));
    CHECK(absent_port(hw1.value().ir, "nl_axi_awmmuflow"));
    CHECK(absent_port(hw1.value().ir, "nl_axi_awmmuvalid"));
  }
}

TEST_CASE("Translation target routing profiles widen address carriage and lower cleanly",
          "[axi5]") {
  using namespace nocloom;
  using namespace nocloom::detail;
  const auto has_port = [](const HardwareIR &ir, std::string_view name, unsigned width) {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    return it != ir.ports.end() && it->width == width;
  };

  Axi5Attributes attr;
  attr.mmu_valid = 1;
  attr.mmu_secsid = 1;
  attr.mmu_sid = 16;
  attr.mmu_flow = 2;

  // v3 initiator with translation_target (40-bit address, multi-outstanding destination).
  Axi4InitiatorProfile init{"s_v3", 64, 40, 4, 8, true, true, 0};
  init.transport_address_bits = 40;
  init.user_bits = attr.bits();
  init.axi5_attributes = attr;
  Axi5Properties v3;
  v3.untranslated = Axi5Untranslated::V3;
  v3.sid_width = 16;
  v3.mmu_flow = true;
  init.axi5_ports = axi5_request_ports(v3);
  init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}};
  init.max_outstanding = 4;
  init.destinations = {{0x0, 0x10000}, {0x10000, 0x10000}};
  init.translation_by_valid = true;
  init.translation_destination = 1;
  init.translation_exclusive = ExclusiveWindow{{}, 128, 0, false};
  const auto init_hw = lower_axi4_initiator(init);
  REQUIRE(init_hw);
  CHECK(has_port(init_hw.value().ir, "nl_wreq_address", 40));
  CHECK(has_port(init_hw.value().ir, "nl_rreq_address", 40));

  // Reject contradictory translation flags on initiator profile.
  auto bad_init = init;
  bad_init.translation_always = true;
  CHECK_FALSE(lower_axi4_initiator(bad_init));

  // Translation target outlet preserves full 40-bit address space alongside physical mappings.
  Axi4OutletProfile out{
      "t_mmu", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x10000, 0x10000, 0, {}, 0, 0}}};
  out.address_bits = 40;
  out.transport_address_bits = 40;
  out.user_bits = attr.bits();
  out.axi5_attributes = attr;
  out.axi5_ports = axi5_request_ports(v3);
  out.translation_target = true;
  const auto out_hw = lower_axi4_outlet(out);
  REQUIRE(out_hw);
  CHECK(has_port(out_hw.value().ir, "nl_axi_awaddr", 40));
  CHECK(has_port(out_hw.value().ir, "nl_axi_araddr", 40));

  // Packetizer and width clamp accept translation overrides for virtual addresses outside windows.
  Axi4PacketizerProfile pkt;
  pkt.name = "p_mmu";
  pkt.data_bits = 64;
  pkt.address_bits = 40;
  pkt.user_bits = attr.bits();
  pkt.windows = {{{0x0, 0x10000}, 64, 4096, 8, 64, 8, 0, std::nullopt}};
  pkt.translation_window = Axi4PacketWindow{{}, 16, 4096, 8, 16, 4, 1, std::nullopt};
  pkt.translation_valid_bit = attr.mmu_valid_offset();
  REQUIRE(lower_axi4_packetizer(pkt));

  Axi4WidthClampProfile clamp;
  clamp.name = "c_mmu";
  clamp.data_bits = 64;
  clamp.address_bits = 40;
  clamp.user_bits = attr.bits();
  clamp.windows = {{{0x0, 0x10000}, 3}};
  clamp.translation =
      Axi4WidthCutProfile::TranslationOverride{2, std::nullopt, true, attr.mmu_valid_offset()};
  REQUIRE(lower_axi4_width_clamp(clamp));
}

TEST_CASE("AXI5 3-bit responses map TRANSFAULT, read consistency and error log class", "[axi5]") {
  using namespace nocloom;
  using namespace nocloom::detail;
  const auto has_port = [](const HardwareIR &ir, std::string_view name, unsigned width) {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    return it != ir.ports.end() && it->width == width;
  };

  Axi5Attributes attr;
  attr.mmu_valid = 1;
  attr.mmu_secsid = 1;
  attr.mmu_sid = 16;
  attr.mmu_flow = 2;

  Axi5Properties v3;
  v3.untranslated = Axi5Untranslated::V3;
  v3.sid_width = 16;
  v3.mmu_flow = true;

  // Single-burst 3-bit initiator gets 3-bit BRESP/RRESP and 1 read TRANSFAULT flop.
  Axi4InitiatorProfile init{"s_tf", 64, 32, 4, 8, true, true, 0};
  init.result_bits = 3;
  init.bresp_bits = 3;
  init.rresp_bits = 3;
  init.transfault = true;
  init.user_bits = attr.bits();
  init.axi5_attributes = attr;
  init.axi5_ports = axi5_request_ports(v3);
  const auto single_hw = lower_axi4_initiator(init);
  REQUIRE(single_hw);
  CHECK(has_port(single_hw.value().ir, "nl_axi_bresp", 3));
  CHECK(has_port(single_hw.value().ir, "nl_axi_rresp", 3));
  CHECK(single_hw.value().bindings.contains("rr.tf_first"));

  // slverr_only keeps 3-bit ports without read TRANSFAULT flops.
  auto folded = init;
  folded.slverr_only = true;
  const auto folded_hw = lower_axi4_initiator(folded);
  REQUIRE(folded_hw);
  CHECK(has_port(folded_hw.value().ir, "nl_axi_bresp", 3));
  CHECK(has_port(folded_hw.value().ir, "nl_axi_rresp", 3));
  CHECK_FALSE(folded_hw.value().bindings.contains("rr.tf_first"));

  // Multi-outstanding 3-bit initiator allocates 1 TRANSFAULT flop per read slot.
  auto multi = init;
  multi.max_outstanding = 4;
  multi.destinations = {{0x0, 0x10000}};
  multi.miss_destination = 0;
  const auto multi_hw = lower_axi4_initiator(multi);
  REQUIRE(multi_hw);
  CHECK(multi_hw.value().bindings.contains("rr.s0.tf"));
  CHECK(multi_hw.value().bindings.contains("rr.s3.tf"));
  CHECK_FALSE(multi_hw.value().bindings.contains("rr.tf_first"));

  // 3-bit external response with 2-bit internal result keeps 3-bit ports without TRANSFAULT flops.
  auto narrow_init = init;
  narrow_init.result_bits = 2;
  const auto narrow_init_hw = lower_axi4_initiator(narrow_init);
  REQUIRE(narrow_init_hw);
  CHECK(has_port(narrow_init_hw.value().ir, "nl_axi_bresp", 3));
  CHECK(has_port(narrow_init_hw.value().ir, "nl_axi_rresp", 3));
  CHECK_FALSE(narrow_init_hw.value().bindings.contains("rr.tf_first"));
  auto bad_init = init;
  bad_init.lite = true;
  CHECK_FALSE(lower_axi4_initiator(bad_init));

  // 3-bit outlet with MMUFLOW tracks PRI in write slots and exposes 3-bit BRESP/RRESP.
  Axi4OutletProfile out{
      "t_tf", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
  out.result_bits = 3;
  out.bresp_bits = 3;
  out.rresp_bits = 3;
  out.max_outstanding = 4;
  out.id_sources = {0};
  out.user_bits = attr.bits();
  out.axi5_attributes = attr;
  out.axi5_ports = axi5_request_ports(v3);
  out.translation_target = true;
  const auto out_hw = lower_axi4_outlet(out);
  REQUIRE(out_hw);
  CHECK(has_port(out_hw.value().ir, "nl_axi_bresp", 3));
  CHECK(has_port(out_hw.value().ir, "nl_axi_rresp", 3));
  CHECK(out_hw.value().bindings.contains("w.slot0.pri"));
  CHECK(out_hw.value().bindings.contains("w.slot3.pri"));
  auto no_flow = out;
  no_flow.axi5_ports.mmu_flow = false;
  CHECK(axi4_outlet_outstanding_bits(out).first ==
        axi4_outlet_outstanding_bits(no_flow).first + 4 + 2);
  auto narrow_out = out;
  narrow_out.result_bits = 2;
  const auto narrow_out_hw = lower_axi4_outlet(narrow_out);
  REQUIRE(narrow_out_hw);
  CHECK(has_port(narrow_out_hw.value().ir, "nl_axi_bresp", 3));
  CHECK(has_port(narrow_out_hw.value().ir, "nl_axi_rresp", 3));
  CHECK_FALSE(narrow_out_hw.value().bindings.contains("w.slot0.pri"));

  // Error logger accepts 4-bit error class including ClassTranslationFault (8).
  ErrorLoggerPlan logger;
  logger.name = "tf_log";
  logger.shape = {4, 32, 0, 0, 4, extended_error_class_bits, 1, 1, 1, 1, 0, 0};
  logger.serial_words = error_record_layout(logger).words(32);
  logger.excluded_classes = {ClassTranslationFault};
  const auto log_hw = lower_error_logger(logger);
  REQUIRE(log_hw);
  CHECK(has_port(log_hw.value().ir, "nl_event0_class", 4));
  CHECK(has_port(log_hw.value().ir, "nl_field_record_class", 4));
}

TEST_CASE("AXI5 untranslated validation rules and end-to-end generation", "[axi5]") {
  using namespace nocloom;
  const auto has_code = [](const auto &result, std::string_view code) {
    return !result && std::ranges::any_of(result.diagnostics(),
                                          [&](const Diagnostic &d) { return d.code == code; });
  };
  const auto parse_yaml = [](const std::string &text) {
    const auto parsed = config::parse(text, "axi5_mmu.yaml");
    REQUIRE(parsed);
    return parsed.value().definition;
  };

  // v3 initiator with translation_target, 40-bit virtual address, and two memory targets.
  const std::string v3_yaml = R"(schema_version: 10
name: axi5_v3_mmu
address_width: 40
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
clock_gating: false
initiators:
  - name: dma
    clock_domain: main
    protocol: axi5
    data_width: 64
    address_width: 40
    id_width: 4
    len_width: 8
    max_outstanding: 4
    translation_target: smmu
    axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true}
targets:
  - name: smmu
    clock_domain: main
    protocol: axi5
    data_width: 64
    address_width: 40
    id_width: 6
    len_width: 8
    max_outstanding: 4
    attributes: amba
    mappings: [{base: '0x0', size: '0x10000'}]
    axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true}
  - name: mem
    clock_domain: main
    protocol: axi5
    data_width: 32
    address_width: 32
    id_width: 6
    len_width: 8
    max_outstanding: 4
    attributes: amba
    mappings: [{base: '0x10000', size: '0x10000'}]
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto base_v3 = parse_yaml(v3_yaml);
  REQUIRE(validate(base_v3));
  const auto gen_v3 = generate(base_v3);
  REQUIRE(gen_v3);
  const auto find_rtl = [](const std::vector<Artifact> &artifacts, std::string_view name) {
    const auto it = std::ranges::find(artifacts, name, &Artifact::path);
    REQUIRE(it != artifacts.end());
    return it->text;
  };
  const auto v3_rtl = find_rtl(gen_v3.value(), "nocloom_axi5_v3_mmu.v");
  CHECK(v3_rtl.find("nl_i_dma_awmmuvalid") != std::string::npos);
  CHECK(v3_rtl.find("nl_i_dma_awmmusecsid") != std::string::npos);
  CHECK(v3_rtl.find("nl_i_dma_awmmusid") != std::string::npos);
  CHECK(v3_rtl.find("nl_i_dma_awmmussidv") != std::string::npos);
  CHECK(v3_rtl.find("nl_i_dma_awmmussid") != std::string::npos);
  CHECK(v3_rtl.find("nl_i_dma_awmmuflow") != std::string::npos);
  CHECK(v3_rtl.find("output wire [2:0] nl_i_dma_bresp") != std::string::npos);
  CHECK(v3_rtl.find("output wire [2:0] nl_i_dma_rresp") != std::string::npos);
  CHECK(v3_rtl.find("input wire [2:0] nl_t_smmu_bresp") != std::string::npos);
  CHECK(v3_rtl.find("input wire [2:0] nl_t_smmu_rresp") != std::string::npos);
  CHECK(v3_rtl.find("input wire [1:0] nl_t_mem_bresp") != std::string::npos);

  // Range and missing-untranslated diagnostics.
  {
    auto d = base_v3;
    d.initiators[0].axi5->sid_width = 33;
    CHECK(has_code(validate(d), "NCL_AXI5_PROPERTIES"));
  }
  {
    auto d = base_v3;
    d.initiators[0].axi5->ssid_width = 21;
    CHECK(has_code(validate(d), "NCL_AXI5_PROPERTIES"));
  }
  {
    auto d = base_v3;
    d.targets[1].axi5 = Axi5Properties{};
    d.targets[1].axi5->sid_width = 4;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
    d.targets[1].axi5->sid_width = 0;
    d.targets[1].axi5->ssid_width = 4;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
    d.targets[1].axi5->ssid_width = 0;
    d.targets[1].axi5->mmu_flow = true;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  // RME and GDI stay refused with NCL_AXI5_UNSUPPORTED.
  for (const auto mut : std::array<std::function<void(Axi5Properties &)>, 2>{
           [](Axi5Properties &p) { p.rme = true; }, [](Axi5Properties &p) { p.gdi = true; }}) {
    auto d = base_v3;
    mut(*d.initiators[0].axi5);
    CHECK(has_code(validate(d), "NCL_AXI5_UNSUPPORTED"));
  }
  // v3/v4 without translation_target, unknown/unconnected/non-MMU/narrow translation_target.
  {
    auto d = base_v3;
    d.initiators[0].translation_target.reset();
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V4;
    d.initiators[0].translation_target.reset();
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.initiators[0].translation_target = "absent";
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.initiators[0].translation_target = "mem";
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.targets[0].address_width = 32;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.initiators[0].axi5 = Axi5Properties{};
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  // Target sid_width / ssid_width below reaching initiator width.
  {
    auto d = base_v3;
    d.targets[0].axi5->sid_width = 8;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.targets[0].axi5->ssid_width = 4;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  // Translation target forbids exclusive: network and folded IDs (explicit or automatic).
  {
    auto d = base_v3;
    d.targets[0].exclusive = ExclusiveAccess::Network;
    CHECK(has_code(validate(d), "NCL_TARGET_EXCLUSIVE"));
  }
  {
    auto d = base_v3;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    CHECK(has_code(validate(d), "NCL_TARGET_ID_POLICY"));
  }
  {
    auto d = base_v3;
    d.targets[0].id_policy = TargetIdPolicy::Automatic;
    d.targets[0].id_width = 2; // narrower than initiator's 4-bit AxID -> automatic resolves folded
    CHECK(has_code(validate(d), "NCL_TARGET_ID_POLICY"));
  }
  {
    auto d = base_v3;
    d.targets[0].id_policy = TargetIdPolicy::Pooled;
    d.targets[0].id_width = 2;
    REQUIRE(validate(d));
    REQUIRE(generate(d));
  }
  // Version pair matrix: v3->v1/v2 rejected, physical->v1/v2 rejected, v2(mmu_flow)->v1 rejected.
  {
    auto d = base_v3;
    d.targets[0].axi5->untranslated = Axi5Untranslated::V2;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
    d.targets[0].axi5->untranslated = Axi5Untranslated::V1;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  {
    auto d = base_v3;
    d.initiators[0].translation_target.reset();
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V2;
    d.targets[0].axi5->untranslated = Axi5Untranslated::V1;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
    // Without mmu_flow, v2 -> v1 is accepted, and v1/v2 address-map rule with non-MMU mem works.
    d.initiators[0].axi5->mmu_flow = false;
    d.targets[0].axi5->mmu_flow = false;
    REQUIRE(validate(d));
    REQUIRE(generate(d));
  }
  {
    auto d = base_v3;
    d.initiators[0].translation_target.reset();
    d.initiators[0].axi5 = Axi5Properties{};
    d.targets[0].axi5->untranslated = Axi5Untranslated::V2;
    CHECK(has_code(validate(d), "NCL_AXI5_UNTRANSLATED"));
  }
  // A v1 or v2 initiator with several bursts in flight and no translation_target needs a
  // connected target with untranslated. One burst in flight needs none.
  {
    auto d = base_v3;
    d.initiators[0].translation_target.reset();
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V2;
    d.targets[0].axi5 = Axi5Properties{};
    const auto refused_v2 = validate(d);
    REQUIRE_FALSE(refused_v2);
    CHECK(std::ranges::any_of(refused_v2.diagnostics(), [](const Diagnostic &x) {
      return x.code == "NCL_AXI5_TRANSLATION_TARGET" &&
             x.field == "initiators[0].translation_target";
    }));
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V1;
    d.initiators[0].axi5->mmu_flow = false;
    CHECK(has_code(validate(d), "NCL_AXI5_TRANSLATION_TARGET"));
    d.initiators[0].max_outstanding = 1;
    const auto single = validate(d);
    CHECK_FALSE(std::ranges::any_of(single.diagnostics(), [](const Diagnostic &x) {
      return x.code == "NCL_AXI5_TRANSLATION_TARGET";
    }));
  }
  // Map and bundle expose translation_targets and routing rules when configured.
  for (const auto *artifact_name :
       {"nocloom_axi5_v3_mmu.map.json", "nocloom_axi5_v3_mmu.bundle.json"}) {
    const auto doc = nlohmann::json::parse(find_rtl(gen_v3.value(), artifact_name));
    const auto &def = doc.at("definition");
    CHECK(def.at("translation_targets") == nlohmann::json{{"dma", "smmu"}});
    CHECK(def.at("contract").at("connectivity").contains("translation_target"));
    CHECK_FALSE(def.at("contract").at("connectivity").contains("untranslated_address_map"));
  }
  {
    const auto plan_v3 = detail::build_network_plan(base_v3);
    REQUIRE(plan_v3);
    CHECK(plan_v3.value().extended_result);
    CHECK(plan_v3.value().result_bits() == 3);
  }
  // Narrowed 3-bit widening: without a connected v2+ mmu_flow pair, internal results stay 2 bits
  // while v2+ endpoints still expose 3-bit BRESP/RRESP ports.
  {
    for (const auto &[src_flow, dst_flow] :
         std::array<std::pair<bool, bool>, 3>{{{false, false}, {true, false}, {false, true}}}) {
      auto d = base_v3;
      d.initiators[0].axi5->mmu_flow = src_flow;
      d.targets[0].axi5->mmu_flow = dst_flow;
      REQUIRE(validate(d));
      const auto plan = detail::build_network_plan(d);
      REQUIRE(plan);
      CHECK_FALSE(plan.value().extended_result);
      CHECK(plan.value().result_bits() == 2);
      const auto g = generate(d);
      REQUIRE(g);
      const auto rtl = find_rtl(g.value(), "nocloom_axi5_v3_mmu.v");
      CHECK(rtl.find("output wire [2:0] nl_i_dma_bresp") != std::string::npos);
      CHECK(rtl.find("input wire [2:0] nl_t_smmu_bresp") != std::string::npos);
    }
  }
  // Disconnected v3 mmu_flow source and v3 mmu_flow target stay 2-bit internally.
  {
    const std::string disc_yaml = R"(schema_version: 10
name: axi5_v3_disc
address_width: 32
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
clock_gating: false
initiators:
  - name: s_flow
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 4
    len_width: 8
    translation_target: t_plain
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: true}
  - name: s_plain
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 4
    len_width: 8
    translation_target: t_flow
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: false}
targets:
  - name: t_plain
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 6
    len_width: 8
    attributes: amba
    mappings: [{base: '0x0', size: '0x10000'}]
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: false}
  - name: t_flow
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 6
    len_width: 8
    attributes: amba
    mappings: [{base: '0x10000', size: '0x10000'}]
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: true}
connectivity:
  s_flow: [t_plain]
  s_plain: [t_flow]
output: {backend: verilog, language: verilog_2001}
)";
    const auto disc = parse_yaml(disc_yaml);
    REQUIRE(validate(disc));
    const auto plan = detail::build_network_plan(disc);
    REQUIRE(plan);
    CHECK_FALSE(plan.value().extended_result);
    CHECK(plan.value().result_bits() == 2);
    REQUIRE(generate(disc));
  }
  // v1 -> v3 conversion (ATST -> FLOW) keeps 2-bit internal results and converts ATST to FLOW.
  {
    auto d = base_v3;
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V1;
    d.targets[0].axi5->untranslated = Axi5Untranslated::V4;
    REQUIRE(validate(d));
    const auto plan = detail::build_network_plan(d);
    REQUIRE(plan);
    CHECK_FALSE(plan.value().extended_result);
    CHECK(plan.value().result_bits() == 2);
    const auto g = generate(d);
    REQUIRE(g);
    const auto rtl = find_rtl(g.value(), "nocloom_axi5_v3_mmu.v");
    CHECK(rtl.find("nl_i_dma_awmmuatst") != std::string::npos);
    CHECK(rtl.find("nl_t_smmu_awmmuflow") != std::string::npos);
    CHECK(rtl.find("nl_t_smmu_awmmuvalid") != std::string::npos);
  }
  // v2 without translation_target records untranslated_address_map in map and bundle.
  {
    auto d = base_v3;
    d.initiators[0].translation_target.reset();
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V2;
    d.targets[0].axi5->untranslated = Axi5Untranslated::V2;
    REQUIRE(validate(d));
    const auto g = generate(d);
    REQUIRE(g);
    for (const auto *artifact_name :
         {"nocloom_axi5_v3_mmu.map.json", "nocloom_axi5_v3_mmu.bundle.json"}) {
      const auto doc = nlohmann::json::parse(find_rtl(g.value(), artifact_name));
      const auto &def = doc.at("definition");
      CHECK_FALSE(def.contains("translation_targets"));
      CHECK_FALSE(def.at("contract").at("connectivity").contains("translation_target"));
      CHECK(def.at("contract").at("connectivity").contains("untranslated_address_map"));
    }
  }
  // Separate read and write paths + slverr_only + error logging with translation_fault class.
  {
    auto d = base_v3;
    d.initiators[0].slverr_only = true;
    d.targets[0].axi5->untranslated = Axi5Untranslated::V4;
    d.initiators[0].axi5->untranslated = Axi5Untranslated::V4;
    REQUIRE(validate(d));
    REQUIRE(generate(d));
  }
  // Error logging filter subsets with translation_fault (both including and excluding it).
  for (const std::string classes : {"[decode]", "[target]", "[translation_fault]",
                                    "[target, decode]", "[translation_fault, decode]"}) {
    const std::string log_yaml = R"(schema_version: 10
name: axi5_v3_log
address_width: 32
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
clock_gating: false
initiators:
  - name: dma
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 4
    len_width: 8
    translation_target: smmu
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: true}
  - name: cfg
    clock_domain: main
    protocol: apb4
    data_width: 32
targets:
  - name: smmu
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 6
    len_width: 8
    attributes: amba
    mappings: [{base: '0x0', size: '0x10000'}]
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: true}
error_logging:
  registers: {name: csr, base: '0x20000', size: '0x1000', clock_domain: main}
  capture_class: true
  logs:
    - name: mmu_log
      watch: [smmu]
      loggers:
        - {accept: {classes: )" + classes +
                                 R"(}}
        - {}
connectivity:
  dma: [smmu]
  cfg: [csr]
output: {backend: verilog, language: verilog_2001}
)";
    const auto def = parse_yaml(log_yaml);
    INFO(classes);
    REQUIRE(validate(def));
    REQUIRE(generate(def));
  }
  // Without a PRI path, error logging rejects translation_fault in accept.classes.
  {
    const std::string no_pri_log = R"(schema_version: 10
name: axi5_v3_log_nopri
address_width: 32
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
clock_gating: false
initiators:
  - name: dma
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 4
    len_width: 8
    translation_target: smmu
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: false}
  - name: cfg
    clock_domain: main
    protocol: apb4
    data_width: 32
targets:
  - name: smmu
    clock_domain: main
    protocol: axi5
    data_width: 32
    id_width: 6
    len_width: 8
    attributes: amba
    mappings: [{base: '0x0', size: '0x10000'}]
    axi5: {untranslated: v3, sid_width: 8, mmu_flow: false}
error_logging:
  registers: {name: csr, base: '0x20000', size: '0x1000', clock_domain: main}
  capture_class: true
  logs:
    - name: mmu_log
      watch: [smmu]
      loggers:
        - {accept: {classes: [translation_fault]}}
connectivity:
  dma: [smmu]
  cfg: [csr]
output: {backend: verilog, language: verilog_2001}
)";
    const auto def = parse_yaml(no_pri_log);
    CHECK(has_code(validate(def), "NCL_UNSUPPORTED_TOPOLOGY"));
  }
}

namespace {
struct Axi5Stepper {
  const nocloom::detail::HardwareIR &ir;
  std::map<std::size_t, std::uint64_t> state, in;
  explicit Axi5Stepper(const nocloom::detail::HardwareIR &h) : ir(h) {
    for (std::size_t s = 0; s < ir.states.size(); ++s)
      state[s] = ir.states[s].reset ? ir.states[s].reset->value : 0;
    for (std::size_t p = 0; p < ir.ports.size(); ++p)
      in[p] = 0;
    set("nl_reset_n", 1);
  }
  std::size_t index(const std::string &name) const {
    const auto it = std::ranges::find(ir.ports, name, &nocloom::detail::Port::name);
    REQUIRE(it != ir.ports.end());
    return static_cast<std::size_t>(it - ir.ports.begin());
  }
  void set(const std::string &name, std::uint64_t value) { in[index(name)] = value; }
  std::uint64_t out(const std::string &name) {
    const auto at = index(name);
    const auto d = std::ranges::find_if(
        ir.drivers, [&](const nocloom::detail::Driver &x) { return x.port.index == at; });
    REQUIRE(d != ir.drivers.end());
    const auto v = nocloom::detail::evaluate_cone(ir, d->value.index, state, in);
    REQUIRE(v);
    return *v;
  }
  void tick() {
    std::map<std::size_t, std::uint64_t> next;
    for (std::size_t s = 0; s < ir.states.size(); ++s) {
      const auto w = ir.values[ir.states[s].output.index].width;
      if (w > 64)
        continue;
      const auto v = nocloom::detail::evaluate_cone(ir, ir.states[s].next.index, state, in);
      REQUIRE(v);
      next[s] = w >= 64 ? *v : *v & ((std::uint64_t{1} << w) - 1);
    }
    state = std::move(next);
  }
};
} // namespace

TEST_CASE("AXI5 MTE initiator and target ports, local rules and AxIDUNQ", "[axi5]") {
  using namespace nocloom;
  using namespace nocloom::detail;
  const auto has_port = [](const HardwareIR &ir, std::string_view name, unsigned width) {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    return it != ir.ports.end() && it->width == width;
  };

  SECTION("Initiator port widths follow MTE level and word width") {
    for (const auto &[bits, g] : {std::pair{64U, 1U}, std::pair{128U, 1U}, std::pair{256U, 2U}}) {
      for (const auto level :
           {Axi5Tagging::Basic, Axi5Tagging::Simplified, Axi5Tagging::Standard}) {
        Axi4InitiatorProfile init{"s0", bits, 32, 4, 8, true, true, 0};
        init.memory_tags = true;
        init.tag_match = level == Axi5Tagging::Standard;
        init.mte = level;
        const auto hw = lower_axi4_initiator(init);
        REQUIRE(hw);
        const auto &ir = hw.value().ir;
        CHECK(has_port(ir, "nl_axi_awtagop", 2));
        CHECK(has_port(ir, "nl_axi_artagop", 2));
        CHECK(has_port(ir, "nl_axi_wtag", g * 4));
        CHECK(has_port(ir, "nl_axi_wtagupdate", g));
        CHECK(has_port(ir, "nl_axi_rtag", g * 4));
        CHECK(has_port(ir, "nl_axi_bcomp", 1) == (level == Axi5Tagging::Standard));
        CHECK(has_port(ir, "nl_axi_btagmatch", 2) == (level == Axi5Tagging::Standard));
      }
    }
  }

  SECTION("Initiator enforces local SLVERR rules and combined BTAGMATCH") {
    Axi4InitiatorProfile init{"s0", 64, 32, 4, 8, true, true, 0};
    init.memory_tags = true;
    init.tag_match = true;
    init.mte = Axi5Tagging::Standard;
    Axi5Properties v3;
    v3.untranslated = Axi5Untranslated::V3;
    v3.sid_width = 8;
    init.axi5_ports = axi5_request_ports(v3);
    init.axi5_attributes.mmu_valid = 1;
    init.axi5_attributes.mmu_secsid = 1;
    init.axi5_attributes.mmu_sid = 8;
    init.user_bits = init.axi5_attributes.bits();
    init.translation_by_valid = true;
    const auto hw = lower_axi4_initiator(init);
    REQUIRE(hw);

    // 1. Exclusive Match write (AWLOCK=1, AWTAGOP=3) completes locally with SLVERR + Fail.
    {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", 0x100);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awlock", 1);
      s.set("nl_axi_awtagop", 3);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", 1);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_wvalid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      CHECK(s.out("nl_axi_bcomp") == 1);
      CHECK(s.out("nl_axi_btagmatch") == 2);
    }

    // 2. Tagged write with AWMMUVALID=1 completes locally with SLVERR + Fail.
    {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", 0x100);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awmmuvalid", 1);
      s.set("nl_axi_awtagop", 3);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", 1);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_wvalid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      CHECK(s.out("nl_axi_btagmatch") == 2);
    }

    // 3. Reserved ARTAGOP=2 completes locally with SLVERR and RTAG=0.
    {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_rreq_ready", 1);
      s.set("nl_axi_rready", 1);
      s.set("nl_axi_arvalid", 1);
      s.set("nl_axi_araddr", 0x100);
      s.set("nl_axi_arsize", 3);
      s.set("nl_axi_arburst", 1);
      s.set("nl_axi_arcache", 0xf);
      s.set("nl_axi_artagop", 2);
      CHECK(s.out("nl_rreq_valid") == 0);
      s.tick();
      s.set("nl_axi_arvalid", 0);
      s.tick();
      CHECK(s.out("nl_axi_rvalid") == 1);
      CHECK(s.out("nl_axi_rresp") == 2);
      CHECK(s.out("nl_axi_rtag") == 0);
    }

    // 4. Legal Match write carries WTAG/WTAGUPDATE with WSTRB=0 and answers Pass on tag_match_pass,
    //    even on an error response, and Fail on tag_match_none (non-MTE target).
    for (const auto &[weft_result, axi_resp, weft_tm, axi_tm] :
         {std::tuple{result_target_error, 2U, tag_match_pass, 3U},
          std::tuple{result_ok, 0U, tag_match_none, 2U}}) {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", 0x100);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awtagop", 3);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wstrb", 0);
      s.set("nl_axi_wlast", 1);
      s.set("nl_axi_wtag", 0xa);
      s.set("nl_axi_wtagupdate", 1);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(s.out("nl_wreq_tag_op") == tag_op_match);
      CHECK(s.out("nl_wreq_granules") == 0x1a);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_wvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_first", 1);
      s.set("nl_wrsp_last", 1);
      s.set("nl_wrsp_result", weft_result);
      s.set("nl_wrsp_tag_match", weft_tm);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == axi_resp);
      CHECK(s.out("nl_axi_bcomp") == 1);
      CHECK(s.out("nl_axi_btagmatch") == axi_tm);
    }

    // 5. A12.2.4 Normal Write-Back AxCACHE check (AxCACHE[3:2] != 0 and AxCACHE[1:0] == 3).
    for (const unsigned cache : {0x0U, 0x1U, 0x2U, 0x3U, 0x6U, 0xaU, 0xeU}) {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", 0x100);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", cache);
      s.set("nl_axi_awtagop", 3);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", 1);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_wvalid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      CHECK(s.out("nl_axi_btagmatch") == 2);
    }
    for (const unsigned cache : {0x7U, 0xbU, 0xfU}) {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", 0x100);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", cache);
      s.set("nl_axi_awtagop", 2);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", 1);
      CHECK(s.out("nl_wreq_valid") == 1);
    }

    // 6. A12.2.4 cache-line size and non-crossing rules (INCR and WRAP).
    for (const auto &[addr, len, burst, tag_op, ok] : {
             std::tuple{0x100U, 7U, 1U, 2U, true},   // exact 64B INCR
             std::tuple{0x100U, 8U, 1U, 2U, false},  // 72B INCR > 64B
             std::tuple{0x138U, 1U, 1U, 3U, false},  // 16B INCR crossing 0x140
             std::tuple{0x138U, 7U, 2U, 3U, true},   // 64B WRAP starting at +0x38
             std::tuple{0x100U, 15U, 2U, 2U, false}, // 128B WRAP > 64B
             std::tuple{0x100U, 8U, 1U, 0U, true},   // untagged 72B INCR allowed
         }) {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", addr);
      s.set("nl_axi_awlen", len);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", burst);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awtagop", tag_op);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", len == 0 ? 1 : 0);
      CHECK(s.out("nl_wreq_valid") == (ok ? 1U : 0U));
    }

    // 7. Table A12.13: basic and simplified reject write Transfer (partial and full line) on
    //    WriteNoSnoop, while accepting Update.
    for (const auto level : {Axi5Tagging::Basic, Axi5Tagging::Simplified}) {
      Axi4InitiatorProfile lim{"s_lim", 64, 32, 4, 8, true, true, 0};
      lim.memory_tags = true;
      lim.mte = level;
      const auto lhw = lower_axi4_initiator(lim);
      REQUIRE(lhw);
      for (const auto &[len, tag_op, ok] : {std::tuple{0U, 1U, false}, std::tuple{7U, 1U, false},
                                            std::tuple{0U, 2U, true}, std::tuple{0U, 3U, false}}) {
        Axi5Stepper s(lhw.value().ir);
        s.set("nl_wreq_ready", 1);
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awaddr", 0x100);
        s.set("nl_axi_awlen", len);
        s.set("nl_axi_awsize", 3);
        s.set("nl_axi_awburst", 1);
        s.set("nl_axi_awcache", 0xf);
        s.set("nl_axi_awtagop", tag_op);
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wlast", len == 0 ? 1 : 0);
        CHECK(s.out("nl_wreq_valid") == (ok ? 1U : 0U));
      }
    }

    // 8. Tables A12.10, A12.11, A12.13 on a shareable initiator: ReadOnce + Fetch rejected,
    //    sub-line ReadNoSnoop + Fetch rejected, WriteUnique* + Transfer/Match rejected,
    //    while ReadOnce + Transfer, 64B ReadNoSnoop + Fetch, and WriteUnique* + Update pass.
    {
      Axi4InitiatorProfile ace{"s_ace", 64, 32, 4, 8, true, true, 0};
      ace.memory_tags = true;
      ace.tag_match = true;
      ace.mte = Axi5Tagging::Standard;
      Axi5Properties ap;
      ap.shareable = true;
      ap.write_snoop_width = 4;
      ap.read_snoop_width = 4;
      ace.axi5_ports = axi5_request_ports(ap);
      ace.axi5_attributes.domain = 2;
      ace.axi5_attributes.snoop = 1;
      ace.user_bits = ace.axi5_attributes.bits();
      const auto ahw = lower_axi4_initiator(ace);
      REQUIRE(ahw);

      for (const auto &[domain, len, tag_op, ok] : {
               std::tuple{1U, 7U, 3U, false}, // ReadOnce (SH) + 64B Fetch -> SLVERR
               std::tuple{0U, 0U, 3U, false}, // ReadNoSnoop (NSH) + 8B Fetch -> SLVERR
               std::tuple{0U, 7U, 3U, true},  // ReadNoSnoop (NSH) + 64B Fetch -> OK
               std::tuple{1U, 0U, 1U, true},  // ReadOnce (SH) + Transfer -> OK
           }) {
        Axi5Stepper s(ahw.value().ir);
        s.set("nl_rreq_ready", 1);
        s.set("nl_axi_arvalid", 1);
        s.set("nl_axi_araddr", 0x100);
        s.set("nl_axi_arlen", len);
        s.set("nl_axi_arsize", 3);
        s.set("nl_axi_arburst", 1);
        s.set("nl_axi_arcache", 0xf);
        s.set("nl_axi_ardomain", domain);
        s.set("nl_axi_arsnoop", 0);
        s.set("nl_axi_artagop", tag_op);
        CHECK(s.out("nl_rreq_valid") == (ok ? 1U : 0U));
      }
      for (const auto &[domain, snoop, len, tag_op, ok] : {
               std::tuple{1U, 0U, 0U, 1U, false}, // WriteUniquePtl + Transfer -> SLVERR
               std::tuple{1U, 0U, 0U, 3U, false}, // WriteUniquePtl + Match -> SLVERR
               std::tuple{1U, 1U, 7U, 1U, false}, // WriteUniqueFull + Transfer -> SLVERR
               std::tuple{1U, 1U, 7U, 3U, false}, // WriteUniqueFull + Match -> SLVERR
               std::tuple{1U, 0U, 0U, 2U, true},  // WriteUniquePtl + Update -> OK
               std::tuple{1U, 1U, 7U, 2U, true},  // WriteUniqueFull + Update -> OK
               std::tuple{0U, 0U, 0U, 1U, true},  // WriteNoSnoop + Transfer -> OK
               std::tuple{0U, 0U, 0U, 3U, true},  // WriteNoSnoop + Match -> OK
           }) {
        Axi5Stepper s(ahw.value().ir);
        s.set("nl_wreq_ready", 1);
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awaddr", 0x100);
        s.set("nl_axi_awlen", len);
        s.set("nl_axi_awsize", 3);
        s.set("nl_axi_awburst", 1);
        s.set("nl_axi_awcache", 0xf);
        s.set("nl_axi_awdomain", domain);
        s.set("nl_axi_awsnoop", snoop);
        s.set("nl_axi_awtagop", tag_op);
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wlast", len == 0 ? 1 : 0);
        CHECK(s.out("nl_wreq_valid") == (ok ? 1U : 0U));
      }
    }
  }

  SECTION("Target drives AWIDUNQ/ARIDUNQ for tagged operations and unpacks WTAG/WTAGUPDATE/RTAG") {
    Axi4OutletProfile out{"t0", 256, 4, 8, 2, true};
    out.memory_tags = true;
    out.tag_match = true;
    out.mte = Axi5Tagging::Standard;
    out.two_part_b = true;
    out.echo.unique = true;
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);
    const auto &ir = hw.value().ir;
    CHECK(has_port(ir, "nl_axi_awtagop", 2));
    CHECK(has_port(ir, "nl_axi_artagop", 2));
    CHECK(has_port(ir, "nl_axi_wtag", 8));
    CHECK(has_port(ir, "nl_axi_wtagupdate", 2));
    CHECK(has_port(ir, "nl_axi_rtag", 8));
    CHECK(has_port(ir, "nl_axi_bcomp", 1));
    CHECK(has_port(ir, "nl_axi_btagmatch", 2));

    Axi5Stepper s(ir);
    s.set("nl_axi_awready", 1);
    s.set("nl_axi_wready", 1);
    s.set("nl_axi_arready", 1);
    s.set("nl_wrsp_ready", 1);
    s.set("nl_rrsp_ready", 1);
    // Tagged write (Update): AWIDUNQ = 1, AWTAGOP = 2, WTAG = {0x9, 0x5}, WTAGUPDATE = 2'b10.
    s.set("nl_wreq_valid", 1);
    s.set("nl_wreq_address", 0x100);
    s.set("nl_wreq_start_address", 0x100);
    s.set("nl_wreq_length", 0);
    s.set("nl_wreq_size", 5);
    s.set("nl_wreq_burst", 1);
    s.set("nl_wreq_count", 32);
    s.set("nl_wreq_first", 1);
    s.set("nl_wreq_last", 1);
    s.set("nl_wreq_tag_op", tag_op_update);
    s.set("nl_wreq_granules", (0x19U << 5) | 0x05U);
    s.tick();
    s.set("nl_wreq_valid", 0);
    CHECK(s.out("nl_axi_awvalid") == 1);
    CHECK(s.out("nl_axi_awtagop") == 2);
    CHECK(s.out("nl_axi_awidunq") == 1);
    CHECK(s.out("nl_axi_wvalid") == 1);
    CHECK(s.out("nl_axi_wtag") == 0x95);
    CHECK(s.out("nl_axi_wtagupdate") == 0x2);
    s.tick();
    s.set("nl_axi_bvalid", 1);
    s.set("nl_axi_bcomp", 1);
    s.set("nl_axi_btagmatch", 0);
    s.tick();
    s.set("nl_axi_bvalid", 0);
    s.tick();

    // Untapped read (Invalid): ARIDUNQ = 0, ARTAGOP = 0; tagged read (Fetch): ARIDUNQ = 1,
    // ARTAGOP = 3, RTAG forwarded to rrsp_granules.
    for (const auto &[op, expected_ax, expected_unq] :
         {std::tuple{tag_op_none, 0U, 0U}, std::tuple{tag_op_fetch, 3U, 1U}}) {
      s.set("nl_rreq_valid", 1);
      s.set("nl_rreq_address", 0x200);
      s.set("nl_rreq_start_address", 0x200);
      s.set("nl_rreq_length", 0);
      s.set("nl_rreq_size", 5);
      s.set("nl_rreq_burst", 1);
      s.set("nl_rreq_count", 32);
      s.set("nl_rreq_first", 1);
      s.set("nl_rreq_last", 1);
      s.set("nl_rreq_tag_op", op);
      s.tick();
      s.set("nl_rreq_valid", 0);
      CHECK(s.out("nl_axi_arvalid") == 1);
      CHECK(s.out("nl_axi_artagop") == expected_ax);
      CHECK(s.out("nl_axi_aridunq") == expected_unq);
      s.tick();
      s.set("nl_axi_rvalid", 1);
      s.set("nl_axi_rlast", 1);
      s.set("nl_axi_rresp", 0);
      s.set("nl_axi_rtag", 0xc3);
      s.tick();
      s.set("nl_axi_rvalid", 0);
      CHECK(s.out("nl_rrsp_valid") == 1);
      CHECK(s.out("nl_rrsp_granules") == 0xc3);
      s.tick();
    }
  }
}

TEST_CASE("AXI5 MTE validation, level compatibility and end-to-end generation", "[axi5]") {
  using namespace nocloom;
  const auto mte_yaml = [](const std::string &src_mte, const std::string &tgt_mte,
                           unsigned src_w = 64, unsigned tgt_w = 64,
                           const std::string &extra_src = "", const std::string &extra_tgt = "") {
    return "schema_version: 10\nname: axi5_mte_test\naddress_width: 32\nclock_gating: false\n"
           "reset_ports: [{name: reset_n}]\n"
           "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]\n"
           "initiators:\n"
           "  - {name: cpu, clock_domain: main, protocol: axi5, data_width: " +
           std::to_string(src_w) + ", id_width: 4, len_width: 8, axi5: {mte: " + src_mte +
           extra_src +
           "}}\n"
           "targets:\n"
           "  - {name: ram, clock_domain: main, protocol: axi5, data_width: " +
           std::to_string(tgt_w) +
           ", id_width: 6, len_width: 8, attributes: amba, "
           "mappings: [{base: '0x0', size: '0x10000'}], axi5: {mte: " +
           tgt_mte + extra_tgt +
           "}}\n"
           "connectivity: all\n"
           "output: {backend: verilog, language: verilog_2001}\n";
  };

  SECTION("YAML enum parsing and range checks") {
    for (const auto *level : {"none", "basic", "simplified", "standard"}) {
      const auto p = config::parse(mte_yaml(level, level), "mte.yaml");
      REQUIRE(p);
      REQUIRE(validate(p.value().definition));
    }
    const auto bad_yaml = config::parse(mte_yaml("full", "standard"), "mte_bad.yaml");
    REQUIRE_FALSE(bad_yaml);
    CHECK(has(bad_yaml.diagnostics(), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.mte"));

    auto bad_enum = parsed(mte_yaml("standard", "standard"));
    bad_enum.initiators[0].axi5->mte = static_cast<Axi5Tagging>(9);
    CHECK(has(refused(bad_enum), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.mte"));
  }

  SECTION("Width, cache, untranslated and cache_line_bytes diagnostics") {
    for (const bool on_src : {true, false}) {
      const std::string path = on_src ? "initiators[0]." : "targets[0].";
      {
        auto d = parsed(mte_yaml("standard", "standard"));
        (on_src ? d.initiators[0].data_width : d.targets[0].data_width) = 32;
        CHECK(has(refused(d), "NCL_AXI5_TAGS", path + "data_width"));
      }
      for (const unsigned wide : {512U, 1024U}) {
        auto d = parsed(mte_yaml("standard", "standard"));
        (on_src ? d.initiators[0].data_width : d.targets[0].data_width) = wide;
        CHECK(has(refused(d), "NCL_AXI5_DATA_WIDTH", path + "data_width"));
      }
      {
        auto d = parsed(mte_yaml("standard", "standard"));
        (on_src ? d.initiators[0].axi5 : d.targets[0].axi5)->cache = false;
        CHECK(has(refused(d), "NCL_AXI5_TAGS", path + "axi5.cache"));
      }
      for (const auto ver : {Axi5Untranslated::V1, Axi5Untranslated::V2}) {
        auto d = parsed(mte_yaml("standard", "standard"));
        (on_src ? d.initiators[0].axi5 : d.targets[0].axi5)->untranslated = ver;
        CHECK(has(refused(d), "NCL_AXI5_TAGS", path + "axi5.mte"));
      }
      {
        auto d = parsed(mte_yaml("standard", "standard"));
        (on_src ? d.initiators[0].axi5 : d.targets[0].axi5)->cache_line_bytes = 128;
        CHECK(has(refused(d), "NCL_AXI5_UNSUPPORTED", path + "axi5.cache_line_bytes"));
      }
    }
    // Untranslated v3 and v4 are allowed with MTE.
    for (const auto ver : {Axi5Untranslated::V3, Axi5Untranslated::V4}) {
      auto d = parsed(mte_yaml("standard", "standard"));
      d.initiators[0].axi5->untranslated = ver;
      d.initiators[0].translation_target = "ram";
      d.targets[0].axi5->untranslated = ver;
      CHECK(generate(d));
    }
  }

  SECTION("Level compatibility matrix and non-MTE targets") {
    const std::array<std::pair<const char *, Axi5Tagging>, 4> levels{{
        {"none", Axi5Tagging::None},
        {"basic", Axi5Tagging::Basic},
        {"simplified", Axi5Tagging::Simplified},
        {"standard", Axi5Tagging::Standard},
    }};
    for (const auto &[sname, slvl] : levels)
      for (const auto &[tname, tlvl] : levels) {
        const auto d = parsed(mte_yaml(sname, tname));
        const bool bad = slvl != Axi5Tagging::None && tlvl != Axi5Tagging::None && slvl > tlvl;
        INFO(std::string(sname) + " -> " + tname);
        if (bad)
          CHECK(has(refused(d), "NCL_AXI5_TAGS", "targets[0].axi5.mte"));
        else
          CHECK(validate(d));
      }
    // Standard initiator reaching AXI4 and APB4 targets (with packet splitting allowed).
    auto mixed = parsed(mte_yaml("standard", "standard"));
    Target axi4;
    axi4.name = "dma";
    axi4.clock_domain = "main";
    axi4.protocol = Protocol::Axi4;
    axi4.data_width = 32;
    axi4.id_width = 6;
    axi4.len_width = 8;
    axi4.attributes = TargetAttributes::amba();
    axi4.mappings = {AddressMapping{0x10000, 0x1000, 0x0, {}, 0, 0}};
    Target apb;
    apb.name = "uart";
    apb.clock_domain = "main";
    apb.protocol = Protocol::Apb4;
    apb.data_width = 32;
    apb.attributes = TargetAttributes::amba();
    apb.mappings = {AddressMapping{0x20000, 0x1000, 0x0, {}, 0, 0}};
    mixed.targets.push_back(axi4);
    mixed.targets.push_back(apb);
    mixed.transport.emplace().packet_limits = {{"cpu", "dma", 16U, std::nullopt}};
    CHECK(generate(mixed));
  }

  SECTION("Target ID policy, packet limits, window sizes and error log") {
    // Explicit folded ID policy is rejected.
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      d.targets[0].id_policy = TargetIdPolicy::Folded;
      CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
    }
    // Automatic resolving to folded (2 initiators, narrow target id_width) is rejected.
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      auto cpu1 = d.initiators[0];
      cpu1.name = "cpu1";
      d.initiators.push_back(cpu1);
      d.targets[0].id_width = 2;
      d.targets[0].max_outstanding = 4;
      CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
      // Pooled ID policy works on the same narrow id_width.
      d.targets[0].id_policy = TargetIdPolicy::Pooled;
      const auto generated = generate(d);
      REQUIRE(generated);
      const auto map = nlohmann::json::parse(artifact(generated.value(), ".map.json"));
      const auto &contract = map.at("definition").at("contract");
      CHECK(contract.at("target_id")
                .at("pooled")
                .get<std::string>()
                .ends_with("slot_reusable_when_all_response_credits_of_the_key_retire"));
      const auto &ids =
          contract.at("target_outstanding").at("unexpected_response_id").at(d.targets[0].name);
      CHECK(ids.at("B")
                .at("completion")
                .get<std::string>()
                .find("complete_after_all_required_parts") != std::string::npos);
    }
    // Pair packet limit or boundary below 64 bytes is rejected.
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      d.transport.emplace().packet_limits = {{"cpu", "ram", 32U, std::nullopt}};
      CHECK(has(refused(d), "NCL_AXI5_TAGS", "transport.packet_limits[0]"));
    }
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      d.transport.emplace().packet_limits = {{"cpu", "ram", std::nullopt, 32U}};
      CHECK(has(refused(d), "NCL_AXI5_TAGS", "transport.packet_limits[0]"));
    }
    // Window below 64 bytes or split below 64 bytes by an overlapping target is rejected.
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      d.targets[0].mappings = {AddressMapping{0x0, 0x20, 0x0, {}, 0, 0}};
      CHECK(has(refused(d), "NCL_AXI5_TAGS", "targets[0].mappings"));
    }
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      Target hole;
      hole.name = "hole";
      hole.clock_domain = "main";
      hole.protocol = Protocol::Axi4;
      hole.data_width = 32;
      hole.id_width = 6;
      hole.len_width = 8;
      hole.attributes = TargetAttributes::amba();
      hole.mappings = {AddressMapping{0x0, 0x20, 0x0, {}, 0, 0}};
      d.targets.push_back(hole);
      CHECK(has(refused(d), "NCL_AXI5_TAGS", "targets[0].mappings"));
    }
    // 64-byte aligned window and 64-byte packet limit are accepted.
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      d.targets[0].mappings = {AddressMapping{0x40, 0x40, 0x0, {}, 0, 0}};
      d.transport.emplace().packet_limits = {{"cpu", "ram", 64U, 64U}};
      CHECK(validate(d));
    }
    // Target error logs only observe 32-bit targets; link parity logs work on 32-bit networks
    // carrying 64-bit MTE endpoints.
    {
      auto d = parsed(mte_yaml("standard", "standard"));
      Initiator cfg;
      cfg.name = "cfg";
      cfg.clock_domain = "main";
      cfg.protocol = Protocol::Apb4;
      cfg.data_width = 32;
      d.initiators.push_back(cfg);
      Target regs;
      regs.name = "err_regs";
      regs.clock_domain = "main";
      regs.protocol = Protocol::Apb4;
      regs.data_width = 32;
      regs.attributes = TargetAttributes::amba();
      regs.log_registers = true;
      regs.mappings = {AddressMapping{0x10000, 0x1000, 0x0, {}, 0, 0}};
      d.targets.push_back(regs);
      d.connectivity = Connectivity{.all = false,
                                    .pairs = {ConnectivityEntry{"cpu", "ram", {}, {}},
                                              ConnectivityEntry{"cfg", "err_regs", {}, {}}}};
      d.clock_domains[0].parity_error_port = "parity_error";
      d.transport.emplace().data_width = 32;
      d.transport->link_parity.header = true;
      ErrorLog log;
      log.name = "plog";
      log.watch_parity = true;
      d.error_logging.logs = {log};
      CHECK(generate(d));
      // Watching a 64-bit MTE target hits the general 32-bit observed-target rule, not tags.
      log.watch_parity = false;
      log.watch = {"ram"};
      d.error_logging.logs = {log};
      CHECK(has(refused(d), "NCL_UNSUPPORTED_TOPOLOGY", "error_logging.ram"));
    }
  }

  SECTION("End-to-end generation across widths, checks, unique_id and ACE5-Lite") {
    {
      auto d = parsed(mte_yaml("standard", "standard", 128, 128,
                               ", interface_check: all, unique_id: true",
                               ", interface_check: all, unique_id: true"));
      const auto r = generate(d);
      REQUIRE(r);
      const auto &rtl = artifact(r.value(), ".v");
      for (const auto *port :
           {"[1:0] nl_i_cpu_awtagop,",   "[1:0] nl_i_cpu_artagop,", "[3:0] nl_i_cpu_wtag,",
            " nl_i_cpu_wtagupdate,",     "[3:0] nl_i_cpu_rtag,",    " nl_i_cpu_bcomp,",
            "[1:0] nl_i_cpu_btagmatch,", " nl_i_cpu_awctlchk3,",    " nl_i_cpu_arctlchk3,",
            " nl_i_cpu_wtagchk,",        " nl_i_cpu_rtagchk,",      " nl_i_cpu_brespchk,",
            "[1:0] nl_t_ram_awtagop,",   "[1:0] nl_t_ram_artagop,", "[3:0] nl_t_ram_wtag,",
            " nl_t_ram_wtagupdate,",     "[3:0] nl_t_ram_rtag,",    " nl_t_ram_bcomp,",
            "[1:0] nl_t_ram_btagmatch,", " nl_t_ram_awctlchk3,",    " nl_t_ram_arctlchk3,",
            " nl_t_ram_wtagchk,",        " nl_t_ram_rtagchk,",      " nl_t_ram_brespchk,"}) {
        INFO(port);
        CHECK(rtl.find(port) != std::string::npos);
      }
    }
    for (const unsigned net_bits : {32U, 64U}) {
      for (const auto &[sw, tw] : {std::pair{256U, 64U}, std::pair{64U, 256U}}) {
        auto d = parsed(mte_yaml("standard", "standard", sw, tw));
        d.transport.emplace().data_width = net_bits;
        CHECK(generate(d));
      }
    }
    // ACE5-Lite with MTE and cmo_on_read.
    {
      auto d = parsed(mte_yaml("standard", "standard", 128, 64));
      d.initiators[0].protocol = Protocol::Ace5Lite;
      d.initiators[0].axi5->cmo_on_read = true;
      d.targets[0].protocol = Protocol::Ace5Lite;
      d.targets[0].axi5->cmo_on_read = true;
      CHECK(generate(d));
    }
  }
}

TEST_CASE("AXI5 atomic transactions validate all rules and generate native ports", "[axi5]") {
  using namespace nocloom;
  const auto base = parsed(with("axi5"));

  // YAML target.atomic parsing rejects unknown values with NCL_TARGET_ATOMIC.
  {
    const std::string bad = swapped(with("axi5"), "name: ram,", "name: ram, atomic: maybe,");
    const auto p = config::parse(bad, "bad_atomic.yaml");
    REQUIRE_FALSE(p);
    CHECK(has(p.diagnostics(), "NCL_TARGET_ATOMIC", "targets[0].atomic"));
  }

  // Initiator axi5.atomic requires read_write access.
  for (const auto acc : {Access::ReadOnly, Access::WriteOnly}) {
    auto d = base;
    d.initiators[0].access = acc;
    d.initiators[0].axi5.emplace().atomic = true;
    CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.atomic"));
  }

  // Target axi5.atomic must agree with target.atomic.
  {
    auto d = base;
    d.targets[0].axi5.emplace().atomic = true;
    CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "targets[0].axi5.atomic"));
  }
  {
    auto d = base;
    d.targets[0].atomic = AtomicAccess::Target;
    d.targets[0].axi5.emplace().atomic = false;
    CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "targets[0].axi5.atomic"));
  }

  // atomic: target requires axi5 or ace5_lite, and read_write access.
  {
    auto d = parsed(with("axi4"));
    d.targets[0].atomic = AtomicAccess::Target;
    CHECK(has(refused(d), "NCL_TARGET_ATOMIC", "targets[0].atomic"));
  }
  {
    auto d = base;
    d.targets[1].atomic = AtomicAccess::Target;
    CHECK(has(refused(d), "NCL_TARGET_ATOMIC", "targets[1].atomic"));
  }
  for (const auto acc : {Access::ReadOnly, Access::WriteOnly}) {
    auto d = base;
    d.targets[0].atomic = AtomicAccess::Target;
    d.targets[0].access = acc;
    CHECK(has(refused(d), "NCL_TARGET_ATOMIC", "targets[0].atomic"));
  }

  // atomic: network is rejected on non-full-AXI and on read-only / write-only targets.
  {
    auto d = base;
    d.targets[1].atomic = AtomicAccess::Network;
    CHECK(has(refused(d), "NCL_TARGET_ATOMIC", "targets[1].atomic"));
    for (const auto acc : {Access::ReadOnly, Access::WriteOnly}) {
      d = base;
      d.targets[0].atomic = AtomicAccess::Network;
      d.targets[0].access = acc;
      CHECK(has(refused(d), "NCL_TARGET_ATOMIC", "targets[0].atomic"));
    }
    d = base;
    d.targets[0].atomic = AtomicAccess::Network;
    d.targets[0].axi5.emplace().atomic = true;
    CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "targets[0].axi5.atomic"));
  }

  // atomic: network works on axi5, ace5_lite, axi4 and axi3, with folded/pooled IDs,
  // exclusive: network, timeout and width conversion, and never exposes AWATOP on the target.
  for (const auto proto : {Protocol::Axi5, Protocol::Ace5Lite, Protocol::Axi4, Protocol::Axi3}) {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.targets[0].protocol = proto;
    d.targets[0].atomic = AtomicAccess::Network;
    if (proto == Protocol::Axi3)
      d.targets[0].len_width = 4;
    if (proto == Protocol::Axi4 || proto == Protocol::Axi3)
      d.targets[0].axi5.reset();
    const auto out = generate(d);
    REQUIRE(out);
    const auto &rtl = artifact(out.value(), ".v");
    CHECK(rtl.find("nl_i_cpu_awatop") != std::string::npos);
    CHECK(rtl.find("nl_t_ram_awatop") == std::string::npos);
    const auto &map = artifact(out.value(), ".map.json");
    CHECK(map.find("atomic_targets") != std::string::npos);
  }
  {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.initiators[0].data_width = 32;
    d.initiators[0].max_outstanding = 4;
    d.targets[0].protocol = Protocol::Axi4;
    d.targets[0].data_width = 64;
    d.targets[0].max_outstanding = 4;
    d.targets[0].atomic = AtomicAccess::Network;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    d.targets[0].id_width = 2;
    d.targets[0].exclusive = ExclusiveAccess::Network;
    d.targets[0].timeout = TargetTimeout{32, TimeoutAction::Error};
    REQUIRE(generate(d));

    d.targets[0].id_policy = TargetIdPolicy::Pooled;
    d.targets[0].id_width = 2;
    d.targets[0].exclusive.reset();
    d.targets[0].timeout.reset();
    REQUIRE(generate(d));

    d.targets[0].id_policy = TargetIdPolicy::Automatic;
    d.targets[0].id_width = 4;
    d.targets[0].data_width = 1024;
    REQUIRE(generate(d));

    d.read_write = ReadWritePaths::Separate;
    CHECK(has(refused(d), "NCL_READ_WRITE_PATHS", "initiators[0].axi5.atomic"));
  }

  // Atomic transactions are not supported in one network with memory tagging or with
  // untranslated v2 to v4. Untranslated v1 keeps two-bit responses and is not refused.
  {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.targets[0].atomic = AtomicAccess::Target;
    d.targets[0].axi5.emplace().mte = Axi5Tagging::Standard;
    const auto tags = refused(d);
    CHECK(has(tags, "NCL_AXI5_ATOMIC_TAGS", "initiators[0].axi5.atomic", "ram"));
    CHECK(has(tags, "NCL_AXI5_ATOMIC_TAGS", "targets[0].atomic", "ram"));
  }
  for (const auto version : {Axi5Untranslated::V2, Axi5Untranslated::V3, Axi5Untranslated::V4}) {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.initiators[1].axi5.emplace().untranslated = version;
    CHECK(has(refused(d), "NCL_AXI5_ATOMIC_UNTRANSLATED", "initiators[0].axi5.atomic", "dma"));
  }
  {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.initiators[1].axi5.emplace().untranslated = Axi5Untranslated::V1;
    const auto r = generate(d);
    CHECK_FALSE(std::ranges::any_of(r.diagnostics(), [](const Diagnostic &x) {
      return x.code == "NCL_AXI5_ATOMIC_UNTRANSLATED";
    }));
  }
  // Native atomic target rejects folded, pooled, and narrowing automatic target IDs.
  {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.targets[0].atomic = AtomicAccess::Target;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
    d.targets[0].id_policy = TargetIdPolicy::Pooled;
    d.targets[0].max_outstanding = 4;
    d.targets[0].id_width = 4;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
    d.targets[0].id_policy = TargetIdPolicy::Automatic;
    d.targets[0].id_width = 2;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
  }

  // Separate read and write paths reject atomic initiators reaching an atomic target.
  {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    d.targets[0].atomic = AtomicAccess::Target;
    d.read_write = ReadWritePaths::Separate;
    CHECK(has(refused(d), "NCL_READ_WRITE_PATHS", "initiators[0].axi5.atomic"));
  }

  // Observed target of an error log rejects atomic support.
  {
    const char *yaml = R"(
schema_version: 10
name: logged_atomic
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu, clock_domain: main, protocol: axi5, data_width: 32, id_width: 4, len_width: 4,
     axi5: {atomic: true}}
  - {name: cfg, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: mem, clock_domain: main, protocol: axi5, data_width: 32, attributes: amba,
     atomic: target, mappings: [{base: "0x00000000", size: "0x1000"}]}
error_logging:
  registers: {name: log_regs, base: "0x10000000", size: "0x1000", clock_domain: main}
  logs:
    - {name: err, watch: [mem], loggers: [{}]}
connectivity:
  cpu: [mem]
  cfg: [log_regs]
output: {backend: verilog, language: verilog_2001}
)";
    const auto d = parsed(yaml);
    CHECK(has(refused(d), "NCL_UNSUPPORTED_TOPOLOGY", "error_logging.mem"));
  }

  // Target with atomic: target and no atomic initiator is allowed and exposes AWATOP.
  {
    auto d = base;
    d.targets[0].atomic = AtomicAccess::Target;
    GenerationOptions options;
    options.ipxact = true;
    const auto out = generate(d, options);
    REQUIRE(out);
    const auto &rtl = artifact(out.value(), ".v");
    CHECK(rtl.find("nl_t_ram_awatop") != std::string::npos);
    CHECK(rtl.find("nl_i_cpu_awatop") == std::string::npos);
    CHECK(artifact(out.value(), ".xml").find("AWATOP") != std::string::npos);
    const auto &map = artifact(out.value(), ".map.json");
    CHECK(map.find("atomic_targets") != std::string::npos);
  }

  // Atomic initiator with atomic: none target is allowed (local SLVERR, AWATOP only on initiator).
  {
    auto d = base;
    d.initiators[0].axi5.emplace().atomic = true;
    const auto out = generate(d);
    REQUIRE(out);
    const auto &rtl = artifact(out.value(), ".v");
    CHECK(rtl.find("nl_i_cpu_awatop") != std::string::npos);
    CHECK(rtl.find("nl_t_ram_awatop") == std::string::npos);
    const auto &map = artifact(out.value(), ".map.json");
    CHECK(map.find("atomic_initiators") != std::string::npos);
  }

  // End-to-end native AXI5 and ACE5-Lite generation with YAML atomic: target and omitted id_width.
  for (const char *proto : {"axi5", "ace5_lite"}) {
    const std::string yaml = std::string(R"(
schema_version: 10
name: native_atomic_)") + proto +
                             R"(
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: )" +
                             proto + R"(, data_width: 32, id_width: 4, len_width: 4,
     max_outstanding: 4, axi5: {atomic: true}}
  - {name: cpu1, clock_domain: main, protocol: )" +
                             proto + R"(, data_width: 64, id_width: 4, len_width: 4,
     max_outstanding: 4, axi5: {atomic: true}}
targets:
  - {name: mem, clock_domain: main, protocol: )" +
                             proto + R"(, data_width: 64, attributes: amba,
     max_outstanding: 4, atomic: target, mappings: [{base: "0x00000000", size: "0x10000"}]}
  - {name: regs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: "0x10000000", size: "0x1000"}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto d = parsed(yaml);
    const auto out = generate(d);
    REQUIRE(out);
    const auto &rtl = artifact(out.value(), std::string("native_atomic_") + proto + ".v");
    CHECK(rtl.find("nl_i_cpu0_awatop") != std::string::npos);
    CHECK(rtl.find("nl_i_cpu1_awatop") != std::string::npos);
    CHECK(rtl.find("nl_t_mem_awatop") != std::string::npos);
    const auto &map = artifact(out.value(), ".map.json");
    for (const auto suffix : {".map.json", ".bundle.json"}) {
      const auto contract =
          nlohmann::json::parse(artifact(out.value(), suffix))["definition"]["contract"];
      CHECK(contract["connectivity"]["atomic_miss"].get<std::string>().find(
                "even_with_default_target") != std::string::npos);
      CHECK(contract["ordering"]["decode_miss"].get<std::string>().find(
                "connectivity.atomic_miss") != std::string::npos);
    }
    CHECK(map.find("atomic_initiators") != std::string::npos);
    CHECK(map.find("atomic_targets") != std::string::npos);
  }
}

TEST_CASE("AXI5 interface checks cover AWATOP with AWCTLCHK3", "[axi5]") {
  using namespace nocloom;
  auto d = parsed(with("axi5"));
  d.initiators[0].axi5 = Axi5Properties{.atomic = true, .interface_check = Axi5InterfaceCheck::All};
  d.initiators[1].axi5 = Axi5Properties{.interface_check = Axi5InterfaceCheck::All};
  d.targets[0].atomic = AtomicAccess::Target;
  d.targets[0].axi5 = Axi5Properties{.atomic = true, .interface_check = Axi5InterfaceCheck::All};
  auto generated = generate(d);
  REQUIRE(generated);
  const auto &rtl = artifact(generated.value(), ".v");
  CHECK(rtl.find("input wire nl_i_cpu_awctlchk3") != std::string::npos);
  CHECK(rtl.find("output wire nl_t_ram_awctlchk3") != std::string::npos);
  CHECK(rtl.find("nl_i_cpu_arctlchk3") == std::string::npos);
  CHECK(rtl.find("nl_t_ram_arctlchk3") == std::string::npos);
  CHECK(rtl.find("nl_i_dma_awctlchk3") == std::string::npos);

  // Target with atomic: network exposes no AWATOP and omits AWCTLCHK3.
  d.targets[0].atomic = AtomicAccess::Network;
  d.targets[0].axi5 = Axi5Properties{.interface_check = Axi5InterfaceCheck::All};
  generated = generate(d);
  REQUIRE(generated);
  const auto &eng_rtl = artifact(generated.value(), ".v");
  CHECK(eng_rtl.find("input wire nl_i_cpu_awctlchk3") != std::string::npos);
  CHECK(eng_rtl.find("nl_t_ram_awctlchk3") == std::string::npos);

  // Data-only check mode omits AWCTLCHK3 even when AWATOP is present.
  d.initiators[0].axi5 =
      Axi5Properties{.atomic = true, .interface_check = Axi5InterfaceCheck::Data};
  d.targets[0].atomic = AtomicAccess::Target;
  d.targets[0].axi5 = Axi5Properties{.atomic = true, .interface_check = Axi5InterfaceCheck::Data};
  generated = generate(d);
  REQUIRE(generated);
  const auto &data_rtl = artifact(generated.value(), ".v");
  CHECK(data_rtl.find("awctlchk3") == std::string::npos);
}

TEST_CASE(
    "ACE5-Lite extension opcode encodings, attribute offsets, and independent response widths",
    "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Internal read and write opcode mappings match IHI 0022 Tables A7.3 and A7.4") {
    CHECK(read_op_to_arsnoop(read_op_data) == 0);
    CHECK(read_op_to_arsnoop(read_op_clean_shared) == 8);
    CHECK(read_op_to_arsnoop(read_op_clean_invalid) == 9);
    CHECK(read_op_to_arsnoop(read_op_make_invalid) == 13);
    CHECK(read_op_to_arsnoop(read_op_clean_shared_persist) == 10);
    CHECK(read_op_to_arsnoop(read_op_once_clean_invalid) == 4);
    CHECK(read_op_to_arsnoop(read_op_once_make_invalid) == 5);
    CHECK(read_op_to_arsnoop(read_op_read_shared) == 1);
    CHECK(read_op_to_arsnoop(read_op_read_clean) == 2);

    CHECK(write_op_to_awsnoop(write_op_plain) == 0);
    CHECK(write_op_to_awsnoop(write_op_unique_full) == 1);
    CHECK(write_op_to_awsnoop(write_op_cmo) == 6);
    CHECK(write_op_to_awsnoop(write_op_write_ptl_cmo) == 10);
    CHECK(write_op_to_awsnoop(write_op_write_full_cmo) == 11);
    CHECK(write_op_to_awsnoop(write_op_unique_ptl_stash) == 8);
    CHECK(write_op_to_awsnoop(write_op_unique_full_stash) == 9);
    CHECK(write_op_to_awsnoop(write_op_stash_once_shared) == 12);
    CHECK(write_op_to_awsnoop(write_op_stash_once_unique) == 13);
    CHECK(write_op_to_awsnoop(write_op_prefetch) == 15);
    CHECK(write_op_to_awsnoop(write_op_write_zero) == 7);
    CHECK(write_op_to_awsnoop(write_op_invalidate_hint) == 18);
    CHECK(write_op_to_awsnoop(write_op_no_snoop_full) == 1);
    CHECK(write_op_to_awsnoop(write_op_deferrable) == 16);
    CHECK(write_op_to_awsnoop(write_op_stash_translation) == 14);
    CHECK(write_op_to_awsnoop(write_op_unstash_translation) == 17);
    CHECK(write_op_to_awsnoop(write_op_write_back_full) == 3);
    CHECK(write_op_to_awsnoop(write_op_write_evict_full) == 5);

    CHECK(is_dataless_write_op(write_op_cmo));
    CHECK(is_dataless_write_op(write_op_stash_once_shared));
    CHECK(is_dataless_write_op(write_op_stash_once_unique));
    CHECK(is_dataless_write_op(write_op_prefetch));
    CHECK(is_dataless_write_op(write_op_write_zero));
    CHECK(is_dataless_write_op(write_op_invalidate_hint));
    CHECK(is_dataless_write_op(write_op_stash_translation));
    CHECK(is_dataless_write_op(write_op_unstash_translation));
    CHECK_FALSE(is_dataless_write_op(write_op_write_ptl_cmo));
    CHECK_FALSE(is_dataless_write_op(write_op_unique_full_stash));
    CHECK_FALSE(is_dataless_write_op(write_op_deferrable));
    CHECK_FALSE(is_dataless_write_op(write_op_write_back_full));
  }

  SECTION("Axi5Attributes offsets keep existing layout and pack extended fields below domain") {
    Axi5Attributes base;
    base.cmo = 2;
    base.domain = 2;
    base.snoop = 1;
    CHECK(base.bits() == 5);
    CHECK(base.cmo_offset() == 0);
    CHECK(base.domain_offset() == 2);
    CHECK(base.snoop_offset() == 4);

    Axi5Attributes ext;
    ext.cmo_type = 2;
    ext.stash_nid = 12;
    ext.stash_lpid = 6;
    ext.cmo = 4;
    ext.domain = 2;
    ext.snoop = 5;
    CHECK(ext.bits() == 31);
    CHECK(ext.cmo_type_offset() == 0);
    CHECK(ext.stash_nid_offset() == 2);
    CHECK(ext.stash_lpid_offset() == 14);
    CHECK(ext.cmo_offset() == 20);
    CHECK(ext.domain_offset() == 24);
    CHECK(ext.snoop_offset() == 26);

    Axi5RequestPorts ports;
    ports.domain = true;
    ports.write_snoop = true;
    CHECK(ports.write_op_bits() == 1);
    CHECK(ports.read_op_bits() == 0);
    ports.write_cmo = true;
    CHECK(ports.write_op_bits() == 2);
    ports.write_plus_cmo = true;
    CHECK(ports.write_op_bits() == 3);
    ports.prefetch = true;
    CHECK(ports.write_op_bits() == 4);
    ports.shareable_cache = true;
    CHECK(ports.write_op_bits() == 5);
    CHECK(ports.read_op_bits() == 4);
  }

  SECTION("Independent BRESP and RRESP widths lower cleanly at initiator and outlet") {
    const auto has_port = [](const HardwareIR &ir, std::string_view name, unsigned width) {
      return std::ranges::any_of(
          ir.ports, [&](const Port &pt) { return pt.name == name && pt.width == width; });
    };
    // Prefetch-only initiator: 2-bit BRESP, 3-bit RRESP, no TRANSFAULT flops.
    Axi4InitiatorProfile init{"s_pf", 64, 32, 4, 8, true, true, 0};
    init.result_bits = 3;
    init.bresp_bits = 2;
    init.rresp_bits = 3;
    init.extended_read_ok = true;
    init.axi5_ports.write_snoop = true;
    init.axi5_ports.prefetch = true;
    init.axi5_attributes.snoop = 4;
    init.user_bits = 4;
    const auto init_hw = lower_axi4_initiator(init);
    REQUIRE(init_hw);
    CHECK(has_port(init_hw.value().ir, "nl_axi_bresp", 2));
    CHECK(has_port(init_hw.value().ir, "nl_axi_rresp", 3));
    CHECK_FALSE(init_hw.value().bindings.contains("rr.tf_first"));

    // WriteDeferrable-only outlet: 3-bit BRESP, 2-bit RRESP, 5-bit AWSNOOP.
    Axi4OutletProfile out{
        "t_wd", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
    out.result_bits = 3;
    out.bresp_bits = 3;
    out.rresp_bits = 2;
    out.id_sources = {0};
    out.axi5_ports.domain = true;
    out.axi5_ports.write_snoop = true;
    out.axi5_ports.write_snoop_5 = true;
    out.axi5_ports.write_deferrable = true;
    out.axi5_attributes.domain = 2;
    out.axi5_attributes.snoop = 4;
    out.user_bits = out.axi5_attributes.bits();
    const auto out_hw = lower_axi4_outlet(out);
    REQUIRE(out_hw);
    CHECK(has_port(out_hw.value().ir, "nl_axi_bresp", 3));
    CHECK(has_port(out_hw.value().ir, "nl_axi_rresp", 2));
    CHECK(has_port(out_hw.value().ir, "nl_axi_awsnoop", 5));
  }

  SECTION("stash_nid and stash_lpid parse from YAML and require cache_stash: full") {
    const auto ace5_ext_yaml = [](const std::string &init_axi5) {
      return std::string(R"(schema_version: 10
name: ace5_ext_unit
address_width: 32
clock_gating: false
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n}]
initiators:
  - {name: cpu, clock_domain: main, protocol: ace5_lite, data_width: 64, axi5: {)") +
             init_axi5 + R"(}}
targets:
  - {name: ram, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 16,
     attributes: amba, mappings: [{base: '0x0', size: '0x10000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    };
    for (const auto *key : {"stash_nid", "stash_lpid"}) {
      auto d = parsed(ace5_ext_yaml(std::string(key) + ": true"));
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", std::string("initiators[0].axi5.") + key));
    }
  }
}

TEST_CASE("Dataless write shape across initiator, outlet, widths and exclusive monitor",
          "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator issues dataless writes without consuming W beats (single and multi)") {
    for (const unsigned max_out : {1U, 4U}) {
      Axi4InitiatorProfile init{"s_dl", 64, 32, 4, 8, true, true, 0};
      init.max_outstanding = max_out;
      if (max_out > 1) {
        init.tag_bits = 2;
        init.destinations = {{0x0, 0x10000}};
        init.miss_destination = 0;
      }
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.write_cmo = true;
      init.axi5_attributes.cmo_type = 2;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 3;
      init.user_bits = init.axi5_attributes.bits();
      init.write_op_windows = {
          {{0x0, 0x10000}, 0, write_cap_cmo | write_cap_shareable | write_cap_line_ok}};
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);

      // 1. Legal dataless CMO (AWSNOOP=6, 64B line, WVALID=1 held for next burst) must NOT assert
      // WREADY and must emit one zero-strobe fragment with write_op_cmo.
      s.set("nl_axi_bready", 1);
      s.set("nl_wreq_ready", 0);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 3);
      s.set("nl_axi_awaddr", 0x1000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 1);
      s.set("nl_axi_awsnoop", 6);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wdata", 0xdeadbeefULL);
      s.set("nl_axi_wstrb", 0xff);
      s.set("nl_axi_wlast", 1);
      CHECK(s.out("nl_axi_awready") == 1);
      CHECK(s.out("nl_axi_wready") == 0);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(s.out("nl_wreq_first") == 1);
      CHECK(s.out("nl_wreq_last") == 1);
      CHECK(s.out("nl_wreq_length") == 0);
      CHECK(s.out("nl_wreq_size") == 0);
      CHECK(s.out("nl_wreq_burst") == 1);
      CHECK(s.out("nl_wreq_be") == 0);
      CHECK(s.out("nl_wreq_data") == 0);
      const auto user0 = s.out("nl_wreq_user");
      CHECK(((user0 >> init.axi5_attributes.snoop_offset()) & 0x7U) == write_op_cmo);
      CHECK(((user0 >> init.axi5_attributes.domain_offset()) & 0x3U) == 1U);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      CHECK(s.out("nl_axi_wready") == 0);
      CHECK(s.out("nl_wreq_valid") == 1);
      s.set("nl_wreq_ready", 1);
      CHECK(s.out("nl_axi_wready") == 0);
      const auto tag0 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_first", 1);
      s.set("nl_wrsp_last", 1);
      s.set("nl_wrsp_result", 0);
      s.set("nl_wrsp_id", 3);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag0);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      CHECK(s.out("nl_axi_bid") == 3);
      s.tick();

      // 2. Malformed dataless CMO (AWDOMAIN=3 SYS) answers SLVERR locally with WREADY=0.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 5);
      s.set("nl_axi_awaddr", 0x2000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 3);
      s.set("nl_axi_awsnoop", 6);
      CHECK(s.out("nl_wreq_valid") == 0);
      CHECK(s.out("nl_axi_wready") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      CHECK(s.out("nl_axi_bid") == 5);
      s.tick();

      // 3. Subsequent normal write still consumes the waiting W beat properly.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 6);
      s.set("nl_axi_awaddr", 0x3000);
      s.set("nl_axi_awlen", 0);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 0);
      s.set("nl_axi_awsnoop", 0);
      CHECK(s.out("nl_axi_wready") == 1);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(s.out("nl_wreq_be") == 0xff);
      CHECK(s.out("nl_wreq_data") == 0xdeadbeefULL);
      s.tick();
    }

    // Atomic initiator with dataless writes: AWATOP != 0 with AWSNOOP == 6 is NOT treated as
    // dataless, absorbs its W beats, and completes locally with SLVERR.
    {
      Axi4InitiatorProfile init{"s_dl_at", 64, 32, 4, 8, true, true, 0};
      init.axi5_ports.atomic = true;
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.write_cmo = true;
      init.axi5_attributes.cmo_type = 2;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 3;
      init.user_bits = init.axi5_attributes.bits();
      init.write_op_windows = {
          {{0x0, 0x10000}, 0, write_cap_cmo | write_cap_shareable | write_cap_line_ok}};
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 2);
      s.set("nl_axi_awaddr", 0x1000);
      s.set("nl_axi_awlen", 0);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 0);
      s.set("nl_axi_awsnoop", 6);
      s.set("nl_axi_awatop", 0x10);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      CHECK(s.out("nl_wreq_valid") == 0);
      CHECK(s.out("nl_axi_wready") == 1);
      CHECK(s.out("nl_axi_bvalid") == 0);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", 1);
      s.tick();
      s.set("nl_axi_wvalid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
    }
  }

  SECTION("Outlet regenerates 64-byte AW envelope, never sends WVALID, and preserves exclusives") {
    for (const auto &[bits, exp_len, exp_size] :
         {std::tuple{32U, 15U, 2U}, std::tuple{64U, 7U, 3U}, std::tuple{128U, 3U, 4U},
          std::tuple{1024U, 0U, 6U}}) {
      for (const unsigned max_out : {1U, 4U}) {
        Axi4OutletProfile out{
            "t_dl", bits, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
        out.max_outstanding = max_out;
        out.id_sources = {0};
        out.source_bits = 2;
        if (max_out > 1)
          out.tag_bits = 2;
        out.axi5_ports.domain = true;
        out.axi5_ports.write_snoop = true;
        out.axi5_ports.write_cmo = true;
        out.axi5_attributes.domain = 2;
        out.axi5_attributes.snoop = 3;
        out.user_bits = out.axi5_attributes.bits();
        const auto hw = lower_axi4_outlet(out);
        REQUIRE(hw);
        Axi5Stepper s(hw.value().ir);

        const std::uint64_t cmo_user =
            (1ULL << out.axi5_attributes.domain_offset()) |
            (std::uint64_t{write_op_cmo} << out.axi5_attributes.snoop_offset());
        s.set("nl_wreq_valid", 1);
        s.set("nl_wreq_write", 1);
        s.set("nl_wreq_first", 1);
        s.set("nl_wreq_last", 1);
        s.set("nl_wreq_address", 0x1018);
        s.set("nl_wreq_start_address", 0x1018);
        s.set("nl_wreq_length", 0);
        s.set("nl_wreq_size", 0);
        s.set("nl_wreq_burst", 1);
        s.set("nl_wreq_cache", 0xf);
        s.set("nl_wreq_user", cmo_user);
        s.set("nl_wreq_id", 2);
        s.set("nl_wreq_source", 0);
        s.set("nl_axi_awready", 0);
        s.set("nl_axi_wready", 0);
        s.set("nl_wrsp_ready", 1);
        REQUIRE(s.out("nl_wreq_ready") == 1);
        s.tick();
        s.set("nl_wreq_valid", 0);
        CHECK(s.out("nl_axi_awvalid") == 1);
        CHECK(s.out("nl_axi_wvalid") == 0);
        CHECK(s.out("nl_axi_awaddr") == 0x1000);
        CHECK(s.out("nl_axi_awlen") == exp_len);
        CHECK(s.out("nl_axi_awsize") == exp_size);
        CHECK(s.out("nl_axi_awburst") == 1);
        CHECK(s.out("nl_axi_awsnoop") == 6);
        CHECK(s.out("nl_axi_awdomain") == 1);
        const auto awid = s.out("nl_axi_awid");
        s.set("nl_axi_awready", 1);
        s.tick();
        s.set("nl_axi_awready", 0);
        CHECK(s.out("nl_axi_wvalid") == 0);
        s.set("nl_axi_bvalid", 1);
        s.set("nl_axi_bid", awid);
        s.set("nl_axi_bresp", 0);
        bool got_b = false;
        for (int cyc = 0; cyc < 5; ++cyc) {
          CHECK(s.out("nl_axi_wvalid") == 0);
          if (s.out("nl_wrsp_valid") == 1) {
            CHECK(s.out("nl_wrsp_result") == 0);
            CHECK(s.out("nl_wrsp_id") == 2);
            got_b = true;
            break;
          }
          s.tick();
          if (s.out("nl_axi_bready") == 1)
            s.set("nl_axi_bvalid", 0);
        }
        CHECK(got_b);
      }
    }

    // Multi-outstanding: stalled data write followed by dataless write (head_pending path) must
    // emit WVALID only for the data write and never for the dataless write.
    {
      Axi4OutletProfile out{
          "t_dl_hp", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.max_outstanding = 4;
      out.id_sources = {0};
      out.source_bits = 2;
      out.tag_bits = 2;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.write_cmo = true;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 3;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      s.set("nl_wreq_address", 0x2000);
      s.set("nl_wreq_start_address", 0x2000);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_data", 0x11223344ULL);
      s.set("nl_wreq_be", 0xff);
      s.set("nl_wreq_id", 1);
      s.set("nl_axi_awready", 1);
      s.set("nl_axi_wready", 0);
      s.set("nl_wrsp_ready", 1);
      s.tick();
      const std::uint64_t cmo_user =
          (1ULL << out.axi5_attributes.domain_offset()) |
          (std::uint64_t{write_op_cmo} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_address", 0x3000);
      s.set("nl_wreq_start_address", 0x3000);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 0);
      s.set("nl_wreq_be", 0);
      s.set("nl_wreq_data", 0);
      s.set("nl_wreq_user", cmo_user);
      s.set("nl_wreq_id", 2);
      CHECK(s.out("nl_axi_awvalid") == 1);
      CHECK(s.out("nl_axi_wvalid") == 1);
      s.tick();
      s.set("nl_axi_wready", 1);
      int w_beats = 0;
      for (int cyc = 0; cyc < 5; ++cyc) {
        if (s.out("nl_axi_wvalid") == 1)
          ++w_beats;
        const bool took = s.out("nl_wreq_ready") == 1;
        s.tick();
        if (took)
          s.set("nl_wreq_valid", 0);
      }
      CHECK(w_beats == 1);
    }

    // Network exclusive monitor: dataless CMO does not clear an active reservation.
    {
      Axi4OutletProfile out{
          "t_dl_ex", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.max_outstanding = 4;
      out.id_sources = {0};
      out.source_bits = 2;
      out.tag_bits = 2;
      out.exclusive = true;
      out.exclusive_target.mode = ExclusiveAccess::Network;
      out.exclusive_target.monitors = 2;
      out.exclusive_target.granule = 8;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.write_cmo = true;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 3;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_arready", 1);
      s.set("nl_axi_awready", 1);
      s.set("nl_axi_wready", 1);
      s.set("nl_rrsp_ready", 1);
      s.set("nl_wrsp_ready", 1);
      s.set("nl_rreq_valid", 1);
      s.set("nl_rreq_address", 0x1000);
      s.set("nl_rreq_start_address", 0x1000);
      s.set("nl_rreq_length", 0);
      s.set("nl_rreq_size", 3);
      s.set("nl_rreq_burst", 1);
      s.set("nl_rreq_lock", 1);
      s.set("nl_rreq_id", 1);
      s.set("nl_rreq_source", 1);
      s.tick();
      s.set("nl_rreq_valid", 0);
      const auto arid = s.out("nl_axi_arid");
      s.tick();
      s.set("nl_axi_rvalid", 1);
      s.set("nl_axi_rlast", 1);
      s.set("nl_axi_rid", arid);
      s.set("nl_axi_rresp", 0);
      s.tick();
      s.set("nl_axi_rvalid", 0);
      s.tick();
      const std::uint64_t cmo_user =
          (1ULL << out.axi5_attributes.domain_offset()) |
          (std::uint64_t{write_op_cmo} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      s.set("nl_wreq_address", 0x1000);
      s.set("nl_wreq_start_address", 0x1000);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 0);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_user", cmo_user);
      s.set("nl_wreq_id", 2);
      s.set("nl_wreq_source", 0);
      s.tick();
      s.set("nl_wreq_valid", 0);
      const auto cmo_id = s.out("nl_axi_awid");
      s.tick();
      s.set("nl_axi_bvalid", 1);
      s.set("nl_axi_bid", cmo_id);
      s.set("nl_axi_bresp", 0);
      s.tick();
      s.set("nl_axi_bvalid", 0);
      s.tick();
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      s.set("nl_wreq_address", 0x1000);
      s.set("nl_wreq_start_address", 0x1000);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_lock", 1);
      s.set("nl_wreq_user", 0);
      s.set("nl_wreq_be", 0xff);
      s.set("nl_wreq_data", 0x55aaULL);
      s.set("nl_wreq_id", 1);
      s.set("nl_wreq_source", 0);
      s.tick();
      s.set("nl_wreq_valid", 0);
      const auto ex_id = s.out("nl_axi_awid");
      s.tick();
      s.set("nl_axi_bvalid", 1);
      s.set("nl_axi_bid", ex_id);
      s.set("nl_axi_bresp", 0);
      bool saw_exok = false;
      for (int cyc = 0; cyc < 5; ++cyc) {
        if (s.out("nl_wrsp_valid") == 1) {
          CHECK(s.out("nl_wrsp_result") == 0);
          CHECK(s.out("nl_wrsp_exclusive_okay") == 1);
          saw_exok = true;
          break;
        }
        s.tick();
        if (s.out("nl_axi_bready") == 1)
          s.set("nl_axi_bvalid", 0);
      }
      CHECK(saw_exok);
    }
  }
}

TEST_CASE("Write cache maintenance and Write*CMO decode, routing, cut and MTE rules",
          "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator checks AWCMO, WritePtlCMO, WriteFullCMO, target caps and MTE") {
    Axi4InitiatorProfile init{"s_wcmo", 64, 32, 4, 8, true, true, 0};
    init.memory_tags = true;
    init.tag_match = true;
    init.mte = Axi5Tagging::Standard;
    init.axi5_ports.domain = true;
    init.axi5_ports.write_snoop = true;
    init.axi5_ports.write_cmo = true;
    init.axi5_ports.write_plus_cmo = true;
    init.axi5_attributes.cmo_type = 2;
    init.axi5_attributes.domain = 2;
    init.axi5_attributes.snoop = 3;
    init.user_bits = init.axi5_attributes.bits();
    init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x20000}};
    init.write_op_windows = {
        {{0x0, 0x10000},
         0,
         write_cap_cmo | write_cap_plus_cmo | write_cap_shareable | write_cap_line_ok},
        {{0x10000, 0x10000}, 0, write_cap_shareable | write_cap_line_ok}};
    const auto hw = lower_axi4_initiator(init);
    REQUIRE(hw);

    const auto run_write = [&](std::uint64_t addr, unsigned len, unsigned size, unsigned burst,
                               unsigned cache, unsigned domain, unsigned snoop, unsigned awcmo,
                               unsigned tagop, bool dataless) {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_bready", 1);
      s.set("nl_wreq_ready", 1);
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awaddr", addr);
      s.set("nl_axi_awlen", len);
      s.set("nl_axi_awsize", size);
      s.set("nl_axi_awburst", burst);
      s.set("nl_axi_awcache", cache);
      s.set("nl_axi_awdomain", domain);
      s.set("nl_axi_awsnoop", snoop);
      s.set("nl_axi_awcmo", awcmo);
      s.set("nl_axi_awtagop", tagop);
      if (!dataless) {
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wstrb", 0xff);
        s.set("nl_axi_wlast", len == 0 ? 1 : 0);
      }
      const bool sent = s.out("nl_wreq_valid") == 1;
      const auto user = s.out("nl_wreq_user");
      s.tick();
      s.set("nl_axi_awvalid", 0);
      if (!dataless) {
        for (unsigned beat = 1; beat <= len; ++beat) {
          s.set("nl_axi_wlast", beat == len ? 1 : 0);
          s.tick();
        }
        s.set("nl_axi_wvalid", 0);
      }
      const bool local_b = s.out("nl_axi_bvalid") == 1;
      const auto bresp = s.out("nl_axi_bresp");
      return std::tuple{sent, user, local_b, bresp};
    };

    // 1. CMO CleanShared (AWCMO=1) to supporting target passes with cmo_type=1, write_op_cmo.
    {
      const auto [sent, user, local_b, bresp] = run_write(0x1000, 7, 3, 1, 0xf, 1, 6, 1, 0, true);
      CHECK(sent);
      CHECK_FALSE(local_b);
      CHECK(((user >> init.axi5_attributes.cmo_type_offset()) & 0x3U) == 1U);
      CHECK(((user >> init.axi5_attributes.snoop_offset()) & 0x7U) == write_op_cmo);
      (void)bresp;
    }
    // 2. CMO with persist AWCMO=2 without persist_cmo -> local SLVERR.
    {
      const auto [sent, user, local_b, bresp] = run_write(0x1000, 7, 3, 1, 0xf, 1, 6, 2, 0, true);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    // 3. CMO to non-supporting target (0x10000) -> local SLVERR.
    {
      const auto [sent, user, local_b, bresp] = run_write(0x11000, 7, 3, 1, 0xf, 1, 6, 0, 0, true);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    // 4. WritePtlCMO inside one line (2x8B at 0x1010) passes with Update tag (AWTAGOP=2).
    {
      const auto [sent, user, local_b, bresp] = run_write(0x1010, 1, 3, 1, 0xf, 0, 10, 1, 2, false);
      CHECK(sent);
      CHECK_FALSE(local_b);
      CHECK(((user >> init.axi5_attributes.cmo_type_offset()) & 0x3U) == 1U);
      CHECK(((user >> init.axi5_attributes.snoop_offset()) & 0x7U) == write_op_write_ptl_cmo);
      (void)bresp;
    }
    // 5. WritePtlCMO crossing a 64B boundary (2x8B at 0x1038) -> local SLVERR.
    {
      const auto [sent, user, local_b, bresp] = run_write(0x1038, 1, 3, 1, 0xf, 0, 10, 0, 0, false);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    // 6. WritePtlCMO with Match tag (AWTAGOP=3) -> local SLVERR (Table A12.13).
    {
      const auto [sent, user, local_b, bresp] = run_write(0x1000, 0, 3, 1, 0xf, 0, 10, 0, 3, false);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    // 7. WriteFullCMO (Regular 64B line) passes; unaligned INCR fails; non-supporting fails.
    {
      const auto [sent, user, local_b, bresp] = run_write(0x2000, 7, 3, 1, 0xf, 1, 11, 1, 0, false);
      CHECK(sent);
      CHECK_FALSE(local_b);
      CHECK(((user >> init.axi5_attributes.snoop_offset()) & 0x7U) == write_op_write_full_cmo);
      (void)bresp;
    }
    {
      const auto [sent, user, local_b, bresp] = run_write(0x2008, 7, 3, 1, 0xf, 1, 11, 1, 0, false);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    {
      const auto [sent, user, local_b, bresp] =
          run_write(0x12000, 7, 3, 1, 0xf, 1, 11, 0, 0, false);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    // 8. Dataless CMO with tagged AWTAGOP=2 -> local SLVERR.
    {
      const auto [sent, user, local_b, bresp] = run_write(0x1000, 7, 3, 1, 0xf, 0, 6, 0, 2, true);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
    // 9. Non-CMO write opcode (WriteNoSnoop / WriteUniqueFull) with nonzero AWCMO -> local SLVERR.
    for (const auto &[dom, snp, len] : {std::tuple{0U, 0U, 0U}, std::tuple{1U, 1U, 7U}}) {
      const auto [sent, user, local_b, bresp] =
          run_write(0x1000, len, 3, 1, 0xf, dom, snp, 1, 0, false);
      CHECK_FALSE(sent);
      CHECK(local_b);
      CHECK(bresp == 2);
      (void)user;
    }
  }

  SECTION("Outlet drives AWCMO and converts cut WriteFullCMO into WritePtlCMO") {
    Axi4OutletProfile out{
        "t_wcmo", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
    out.id_sources = {0};
    out.source_bits = 2;
    out.axi5_ports.domain = true;
    out.axi5_ports.write_snoop = true;
    out.axi5_ports.write_cmo = true;
    out.axi5_ports.write_plus_cmo = true;
    out.axi5_attributes.cmo_type = 2;
    out.axi5_attributes.domain = 2;
    out.axi5_attributes.snoop = 3;
    out.user_bits = out.axi5_attributes.bits();
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);

    // Whole 64B line WriteFullCMO (len=7, size=3) stays AWSNOOP=11, AWCMO=1.
    {
      Axi5Stepper s(hw.value().ir);
      const std::uint64_t u =
          (1ULL << out.axi5_attributes.cmo_type_offset()) |
          (1ULL << out.axi5_attributes.domain_offset()) |
          (std::uint64_t{write_op_write_full_cmo} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 0);
      s.set("nl_wreq_address", 0x1000);
      s.set("nl_wreq_start_address", 0x1000);
      s.set("nl_wreq_length", 7);
      s.set("nl_wreq_size", 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_be", 0xff);
      s.set("nl_wreq_user", u);
      s.tick();
      CHECK(s.out("nl_axi_awvalid") == 1);
      CHECK(s.out("nl_axi_awsnoop") == 11);
      CHECK(s.out("nl_axi_awcmo") == 1);
    }
    // Cut 32B piece of WriteFullCMO (len=3, size=3) downgrades to WritePtlCMO (AWSNOOP=10,
    // AWCMO=1).
    {
      Axi5Stepper s(hw.value().ir);
      const std::uint64_t u =
          (1ULL << out.axi5_attributes.cmo_type_offset()) |
          (1ULL << out.axi5_attributes.domain_offset()) |
          (std::uint64_t{write_op_write_full_cmo} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 0);
      s.set("nl_wreq_address", 0x1000);
      s.set("nl_wreq_start_address", 0x1000);
      s.set("nl_wreq_length", 3);
      s.set("nl_wreq_size", 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_be", 0xff);
      s.set("nl_wreq_user", u);
      s.tick();
      CHECK(s.out("nl_axi_awvalid") == 1);
      CHECK(s.out("nl_axi_awsnoop") == 10);
      CHECK(s.out("nl_axi_awcmo") == 1);
    }
  }
}

TEST_CASE("Persistent cache maintenance BCOMP/BPERSIST merge, pooled IDs and read CSP",
          "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator tracks BPERSIST per write slot and checks read CSP target support") {
    for (const unsigned max_out : {1U, 4U}) {
      Axi4InitiatorProfile init{"s_per", 64, 32, 4, 8, true, true, 0};
      init.max_outstanding = max_out;
      if (max_out > 1) {
        init.tag_bits = 2;
        init.destinations = {{0x0, 0x10000}, {0x10000, 0x10000}};
      }
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.read_snoop = true;
      init.axi5_ports.read_cmo = true;
      init.axi5_ports.write_cmo = true;
      init.axi5_ports.write_plus_cmo = true;
      init.axi5_ports.persist_cmo = true;
      init.axi5_attributes.cmo_type = 2;
      init.axi5_attributes.cmo = 3;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 3;
      init.user_bits = init.axi5_attributes.bits();
      init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x20000}};
      init.cmo_windows = {{{0x0, 0x10000}, 0, true, true}, {{0x10000, 0x10000}, 0, true, false}};
      init.write_op_windows = {
          {{0x0, 0x10000},
           0,
           write_cap_cmo | write_cap_plus_cmo | write_cap_persist | write_cap_shareable |
               write_cap_line_ok},
          {{0x10000, 0x10000},
           0,
           write_cap_cmo | write_cap_plus_cmo | write_cap_shareable | write_cap_line_ok}};
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_rready", 1);
      s.set("nl_wreq_ready", 1);
      s.set("nl_rreq_ready", 1);

      // 1. Write CMO CSP (AWCMO=2) to supporting target emits BCOMP=1, BPERSIST=1 on completion.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 2);
      s.set("nl_axi_awaddr", 0x1000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 1);
      s.set("nl_axi_awsnoop", 6);
      s.set("nl_axi_awcmo", 2);
      CHECK(s.out("nl_wreq_valid") == 1);
      const auto tag0 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_first", 1);
      s.set("nl_wrsp_last", 1);
      s.set("nl_wrsp_result", 0);
      s.set("nl_wrsp_id", 2);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag0);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      CHECK(s.out("nl_axi_bcomp") == 1);
      CHECK(s.out("nl_axi_bpersist") == 1);
      s.tick();

      // 2. Write CMO CSDP (AWCMO=3) to target without persist_cmo (0x10000) -> local SLVERR +
      // BPERSIST=1.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 3);
      s.set("nl_axi_awaddr", 0x11000);
      s.set("nl_axi_awcmo", 3);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      CHECK(s.out("nl_axi_bcomp") == 1);
      CHECK(s.out("nl_axi_bpersist") == 1);
      s.tick();

      // 3. Read CleanSharedPersist (ARSNOOP=10): passes to 0x1000, SLVERR to 0x11000.
      s.set("nl_axi_arvalid", 1);
      s.set("nl_axi_arid", 1);
      s.set("nl_axi_araddr", 0x2000);
      s.set("nl_axi_arlen", 7);
      s.set("nl_axi_arsize", 3);
      s.set("nl_axi_arburst", 1);
      s.set("nl_axi_arcache", 0xf);
      s.set("nl_axi_ardomain", 1);
      s.set("nl_axi_arsnoop", 10);
      CHECK(s.out("nl_rreq_valid") == 1);
      const auto ruser = s.out("nl_rreq_user");
      CHECK(((ruser >> init.axi5_attributes.cmo_offset()) & 0x7U) == read_op_clean_shared_persist);
      const auto rtag = max_out > 1 ? s.out("nl_rreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_arvalid", 0);
      s.set("nl_rrsp_valid", 1);
      s.set("nl_rrsp_first", 1);
      s.set("nl_rrsp_last", 1);
      s.set("nl_rrsp_result", 0);
      s.set("nl_rrsp_id", 1);
      if (max_out > 1)
        s.set("nl_rrsp_tag", rtag);
      s.tick();
      s.set("nl_rrsp_valid", 0);
      CHECK(s.out("nl_axi_rvalid") == 1);
      CHECK(s.out("nl_axi_rlast") == 1);
      CHECK(s.out("nl_axi_rresp") == 0);
      s.tick();

      s.set("nl_axi_arvalid", 1);
      s.set("nl_axi_araddr", 0x12000);
      CHECK(s.out("nl_rreq_valid") == 0);
      s.tick();
      s.set("nl_axi_arvalid", 0);
      bool got_slverr = false;
      for (int cyc = 0; cyc < 4; ++cyc) {
        if (s.out("nl_axi_rvalid") == 1) {
          CHECK(s.out("nl_axi_rlast") == 1);
          CHECK(s.out("nl_axi_rresp") == 2);
          got_slverr = true;
          break;
        }
        s.tick();
      }
      CHECK(got_slverr);
    }
  }

  SECTION("Outlet merges two-part Persist B in either order (single, multi and pooled IDs)") {
    for (const auto &[max_out, pooled_bits] :
         {std::pair{1U, 0U}, std::pair{4U, 0U}, std::pair{4U, 1U}}) {
      Axi4OutletProfile out{
          "t_per", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.max_outstanding = max_out;
      out.id_sources = {0};
      out.source_bits = 2;
      if (max_out > 1)
        out.tag_bits = 2;
      out.pooled_id_bits = pooled_bits;
      out.response_user_bits = 4;
      out.response_user_port_bits = 4;
      out.two_part_b = true;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.read_snoop = true;
      out.axi5_ports.read_cmo = true;
      out.axi5_ports.write_cmo = true;
      out.axi5_ports.persist_cmo = true;
      out.axi5_attributes.cmo_type = 2;
      out.axi5_attributes.cmo = 3;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 3;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);

      const auto drive_two_part = [&](bool persist_first, unsigned comp_resp, unsigned per_resp,
                                      unsigned expect_result) {
        Axi5Stepper s(hw.value().ir);
        const std::uint64_t u = (2ULL << out.axi5_attributes.cmo_type_offset()) |
                                (1ULL << out.axi5_attributes.domain_offset()) |
                                (std::uint64_t{write_op_cmo} << out.axi5_attributes.snoop_offset());
        s.set("nl_wreq_valid", 1);
        s.set("nl_wreq_write", 1);
        s.set("nl_wreq_first", 1);
        s.set("nl_wreq_last", 1);
        s.set("nl_wreq_address", 0x1000);
        s.set("nl_wreq_start_address", 0x1000);
        s.set("nl_wreq_length", 0);
        s.set("nl_wreq_size", 0);
        s.set("nl_wreq_burst", 1);
        s.set("nl_wreq_cache", 0xf);
        s.set("nl_wreq_user", u);
        s.set("nl_wreq_id", 3);
        s.set("nl_axi_awready", 1);
        s.set("nl_axi_wready", 1);
        s.set("nl_wrsp_ready", 1);
        s.tick();
        s.set("nl_wreq_valid", 0);
        REQUIRE(s.out("nl_axi_awvalid") == 1);
        CHECK(s.out("nl_axi_awsnoop") == 6);
        CHECK(s.out("nl_axi_awcmo") == 2);
        const auto awid = s.out("nl_axi_awid");
        s.tick();
        // First part must NOT emit wrsp_valid!
        s.set("nl_axi_bvalid", 1);
        s.set("nl_axi_bid", awid);
        s.set("nl_axi_bcomp", persist_first ? 0 : 1);
        s.set("nl_axi_bpersist", persist_first ? 1 : 0);
        s.set("nl_axi_bresp", persist_first ? per_resp : comp_resp);
        s.set("nl_axi_buser", persist_first ? 0x5 : 0xa);
        for (int cyc = 0; cyc < 4; ++cyc) {
          CHECK(s.out("nl_wrsp_valid") == 0);
          const bool took = s.out("nl_axi_bready") == 1;
          s.tick();
          if (took)
            break;
        }
        s.set("nl_axi_bvalid", 0);
        s.tick();
        CHECK(s.out("nl_wrsp_valid") == 0);
        // Second part completes and preserves Completion BUSER=0xa and merged result!
        s.set("nl_axi_bvalid", 1);
        s.set("nl_axi_bid", awid);
        s.set("nl_axi_bcomp", persist_first ? 1 : 0);
        s.set("nl_axi_bpersist", persist_first ? 0 : 1);
        s.set("nl_axi_bresp", persist_first ? comp_resp : per_resp);
        s.set("nl_axi_buser", persist_first ? 0xa : 0x5);
        bool done = false;
        for (int cyc = 0; cyc < 6; ++cyc) {
          if (s.out("nl_wrsp_valid") == 1) {
            CHECK(s.out("nl_wrsp_result") == expect_result);
            CHECK(s.out("nl_wrsp_user") == 0xa);
            CHECK(s.out("nl_wrsp_id") == 3);
            done = true;
            break;
          }
          const bool took = s.out("nl_axi_bready") == 1;
          s.tick();
          if (took)
            s.set("nl_axi_bvalid", 0);
        }
        CHECK(done);
      };

      drive_two_part(false, 0, 0, 0); // Comp first OKAY + Persist OKAY -> OKAY
      drive_two_part(true, 0, 0, 0);  // Persist first OKAY + Comp OKAY -> OKAY
      drive_two_part(true, 0, 2, 2);  // Persist first SLVERR + Comp OKAY -> SLVERR
      drive_two_part(false, 2, 0, 2); // Comp first SLVERR + Persist OKAY -> SLVERR
    }
  }

  SECTION("Outlet completes same-ID Persist sequences without deadlock (fields and pooled)") {
    for (const unsigned pooled_bits : {0U, 2U}) {
      Axi4OutletProfile out{"t_per_same",
                            64,
                            4,
                            8,
                            2,
                            true,
                            std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.max_outstanding = 4;
      out.id_sources = {0};
      out.source_bits = 2;
      out.tag_bits = 2;
      out.pooled_id_bits = pooled_bits;
      out.response_user_bits = 4;
      out.response_user_port_bits = 4;
      out.two_part_b = true;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.write_cmo = true;
      out.axi5_ports.persist_cmo = true;
      out.axi5_attributes.cmo_type = 2;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 3;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);

      struct Beat {
        unsigned comp, persist, resp, user;
      };
      struct Expected {
        unsigned tag, result, user;
      };
      // A later Persist CMO of the same target ID waits for the Persist of the earlier one before
      // its AW goes out (a separate Persist keeps no order). aw_after lists the AWs out after each
      // beat.
      const auto run_seq = [&](bool second_persist, const std::vector<Beat> &beats,
                               const std::vector<Expected> &expect,
                               const std::vector<std::size_t> &aw_after = {}) {
        Axi5Stepper s(hw.value().ir);
        std::vector<unsigned> awids;
        const auto step = [&] {
          if (s.out("nl_axi_awvalid") == 1)
            awids.push_back(static_cast<unsigned>(s.out("nl_axi_awid")));
          s.tick();
        };
        s.set("nl_axi_awready", 1);
        s.set("nl_axi_wready", 1);
        s.set("nl_wrsp_ready", 1);
        const std::uint64_t u_per =
            (2ULL << out.axi5_attributes.cmo_type_offset()) |
            (1ULL << out.axi5_attributes.domain_offset()) |
            (std::uint64_t{write_op_cmo} << out.axi5_attributes.snoop_offset());
        auto send_req = [&](unsigned tag, bool persist, std::uint64_t addr) {
          s.set("nl_wreq_valid", 1);
          s.set("nl_wreq_write", 1);
          s.set("nl_wreq_first", 1);
          s.set("nl_wreq_last", 1);
          s.set("nl_wreq_address", addr);
          s.set("nl_wreq_start_address", addr);
          s.set("nl_wreq_length", 0);
          s.set("nl_wreq_size", persist ? 0 : 3);
          s.set("nl_wreq_burst", 1);
          s.set("nl_wreq_cache", 0xf);
          s.set("nl_wreq_be", persist ? 0 : 0xff);
          s.set("nl_wreq_user", persist ? u_per : 0ULL);
          s.set("nl_wreq_id", 5);
          s.set("nl_wreq_tag", tag);
          bool took = false;
          for (int cyc = 0; cyc < 8 && !took; ++cyc) {
            took = s.out("nl_wreq_ready") == 1;
            step();
          }
          REQUIRE(took);
          s.set("nl_wreq_valid", 0);
          for (int cyc = 0; cyc < 8; ++cyc)
            step();
        };
        send_req(0, true, 0x1000);
        send_req(1, second_persist, 0x1040);
        REQUIRE_FALSE(awids.empty());
        const auto awid0 = awids.front();
        std::vector<Expected> got;
        auto sample = [&]() {
          if (s.out("nl_wrsp_valid") == 1)
            got.push_back({static_cast<unsigned>(s.out("nl_wrsp_tag")),
                           static_cast<unsigned>(s.out("nl_wrsp_result")),
                           static_cast<unsigned>(s.out("nl_wrsp_user"))});
        };
        for (const auto &b : beats) {
          s.set("nl_axi_bvalid", 1);
          s.set("nl_axi_bid", awid0);
          s.set("nl_axi_bcomp", b.comp);
          s.set("nl_axi_bpersist", b.persist);
          s.set("nl_axi_bresp", b.resp);
          s.set("nl_axi_buser", b.user);
          bool took = false;
          for (int cyc = 0; cyc < 10; ++cyc) {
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
          if (&b - beats.data() < static_cast<std::ptrdiff_t>(aw_after.size()))
            CHECK(awids.size() == aw_after[static_cast<std::size_t>(&b - beats.data())]);
        }
        for (int cyc = 0; cyc < 12 && got.size() < expect.size(); ++cyc) {
          sample();
          step();
        }
        REQUIRE(awids.size() == 2);
        REQUIRE(awids[0] == awids[1]);
        REQUIRE(got.size() == expect.size());
        for (std::size_t i = 0; i < expect.size(); ++i) {
          CHECK(got[i].tag == expect[i].tag);
          CHECK(got[i].result == expect[i].result);
          CHECK(got[i].user == expect[i].user);
        }
      };

      // Comp0(0xa) leaves the second Persist CMO waiting. Persist0 lets its AW out, then
      // Comp1(0xb, SLVERR) and Persist1.
      run_seq(true, {{1, 0, 0, 0xa}, {0, 1, 0, 1}, {1, 0, 2, 0xb}, {0, 1, 0, 2}},
              {{0, 0, 0xa}, {1, 2, 0xb}}, {1, 2, 2, 2});
      // pp_cc: Persist0(SLVERR), Persist1, Comp0(0xa), Comp1(0xb).
      run_seq(true, {{0, 1, 2, 1}, {0, 1, 0, 2}, {1, 0, 0, 0xa}, {1, 0, 0, 0xb}},
              {{0, 2, 0xa}, {1, 0, 0xb}}, {2, 2, 2, 2});
      // pc_pc: Persist0, Comp0(0xa), Persist1, Comp1(0xb).
      run_seq(true, {{0, 1, 0, 1}, {1, 0, 0, 0xa}, {0, 1, 0, 2}, {1, 0, 0, 0xb}},
              {{0, 0, 0xa}, {1, 0, 0xb}});
      // cn_p: Comp0(0xa), Normal1(0xc, SLVERR) completes behind slot 0 -> deferred until Persist0.
      run_seq(false, {{1, 0, 0, 0xa}, {1, 0, 2, 0xc}, {0, 1, 0, 1}}, {{0, 0, 0xa}, {1, 2, 0xc}});
      // pn_c: Persist0, Comp0(0xa), Normal1(0xc).
      run_seq(false, {{0, 1, 0, 1}, {1, 0, 0, 0xa}, {1, 0, 0, 0xc}}, {{0, 0, 0xa}, {1, 0, 0xc}});
    }
  }
}

TEST_CASE("Cache stash transactions across initiator, outlet and conversions",
          "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator validates stash opcodes, NID/LPID rules and local OKAY for StashOnce") {
    for (const unsigned max_out : {1U, 4U}) {
      Axi4InitiatorProfile init{"s_st", 64, 32, 4, 8, true, true, 0};
      init.max_outstanding = max_out;
      init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}, {0x10000, 0x10000}};
      if (max_out > 1) {
        init.tag_bits = 2;
        init.destinations = {{0x0, 0x10000}, {0x10000, 0x10000}};
      }
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.stash_basic = true;
      init.axi5_ports.stash_full = true;
      init.axi5_ports.stash_nid = true;
      init.axi5_ports.stash_lpid = true;
      init.axi5_attributes.stash_nid = 12;
      init.axi5_attributes.stash_lpid = 6;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 4;
      init.user_bits = init.axi5_attributes.bits();
      init.write_op_windows = {
          {{0x0, 0x10000},
           0,
           write_cap_stash_basic | write_cap_stash_full | write_cap_shareable | write_cap_line_ok},
          {{0x10000, 0x10000}, 0, write_cap_shareable | write_cap_line_ok}};
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_bready", 1);
      s.set("nl_wreq_ready", 1);

      // 1. WriteUniquePtlStash (8) in SH inside line with NID=0x2a5, LPID=0x13 forwards.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 1);
      s.set("nl_axi_awaddr", 0x1008);
      s.set("nl_axi_awlen", 1);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 1);
      s.set("nl_axi_awsnoop", 8);
      s.set("nl_axi_awstashnid", 0x2a5);
      s.set("nl_axi_awstashniden", 1);
      s.set("nl_axi_awstashlpid", 0x13);
      s.set("nl_axi_awstashlpiden", 1);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wdata", 0x1122334455667788ULL);
      s.set("nl_axi_wstrb", 0xff);
      s.set("nl_axi_wlast", 0);
      CHECK(s.out("nl_wreq_valid") == 1);
      const auto u0 = s.out("nl_wreq_user");
      CHECK(((u0 >> init.axi5_attributes.snoop_offset()) & 0xfU) == write_op_unique_ptl_stash);
      CHECK(((u0 >> init.axi5_attributes.stash_nid_offset()) & 0xfffU) == (0x800U | 0x2a5U));
      CHECK(((u0 >> init.axi5_attributes.stash_lpid_offset()) & 0x3fU) == (0x20U | 0x13U));
      const auto tag0 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_wlast", 1);
      s.tick();
      s.set("nl_axi_wvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_first", 1);
      s.set("nl_wrsp_last", 1);
      s.set("nl_wrsp_result", 0);
      s.set("nl_wrsp_id", 1);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag0);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // 2. StashOnceUnique (13) at non-supporting target (0x11000) returns local OKAY, no W/wreq.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 2);
      s.set("nl_axi_awaddr", 0x11000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 0);
      s.set("nl_axi_awsnoop", 13);
      s.set("nl_axi_awstashniden", 1);
      s.set("nl_axi_awstashlpiden", 0);
      CHECK(s.out("nl_wreq_valid") == 0);
      CHECK(s.out("nl_axi_wready") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      CHECK(s.out("nl_axi_bid") == 2);
      s.tick();

      // 3. StashOnceShared (12) at supporting target (0x2000) forwards dataless with NID.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 3);
      s.set("nl_axi_awaddr", 0x2000);
      s.set("nl_axi_awsnoop", 12);
      s.set("nl_axi_awdomain", 1);
      s.set("nl_axi_awstashnid", 0x155);
      s.set("nl_axi_awstashniden", 1);
      s.set("nl_axi_awstashlpiden", 0);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(s.out("nl_wreq_length") == 0);
      CHECK(s.out("nl_wreq_be") == 0);
      const auto u1 = s.out("nl_wreq_user");
      CHECK(((u1 >> init.axi5_attributes.snoop_offset()) & 0xfU) == write_op_stash_once_shared);
      CHECK(((u1 >> init.axi5_attributes.stash_nid_offset()) & 0xfffU) == (0x800U | 0x155U));
      const auto tag1 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_id", 3);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag1);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // 4. A8.7.4 permits AWSTASHLPIDEN=1 with AWSTASHNIDEN=0 on StashOnceShared.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 4);
      s.set("nl_axi_awaddr", 0x2000);
      s.set("nl_axi_awsnoop", 12);
      s.set("nl_axi_awstashnid", 0x777);
      s.set("nl_axi_awstashniden", 0);
      s.set("nl_axi_awstashlpid", 0x0b);
      s.set("nl_axi_awstashlpiden", 1);
      CHECK(s.out("nl_wreq_valid") == 1);
      const auto u2 = s.out("nl_wreq_user");
      CHECK(((u2 >> init.axi5_attributes.stash_nid_offset()) & 0xfffU) == 0U);
      CHECK(((u2 >> init.axi5_attributes.stash_lpid_offset()) & 0x3fU) == (0x20U | 0x0bU));
      const auto tag2 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_id", 4);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag2);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // 5. A8.7.4 violation: AWSTASHNIDEN=1 or AWSTASHLPIDEN=1 on plain write -> SLVERR.
      for (const bool use_lpid : {false, true}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", use_lpid ? 7 : 5);
        s.set("nl_axi_awaddr", 0x2000);
        s.set("nl_axi_awlen", 0);
        s.set("nl_axi_awsnoop", 0);
        s.set("nl_axi_awdomain", 0);
        s.set("nl_axi_awstashniden", use_lpid ? 0 : 1);
        s.set("nl_axi_awstashlpiden", use_lpid ? 1 : 0);
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wlast", 1);
        CHECK(s.out("nl_wreq_valid") == 0);
        s.tick();
        s.set("nl_axi_awvalid", 0);
        s.set("nl_axi_wvalid", 0);
        if (max_out > 1)
          s.tick();
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 2);
        s.tick();
      }

      // 6. Malformed WriteUniquePtlStash in NSH -> SLVERR.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 6);
      s.set("nl_axi_awaddr", 0x2000);
      s.set("nl_axi_awlen", 0);
      s.set("nl_axi_awsnoop", 8);
      s.set("nl_axi_awdomain", 0);
      s.set("nl_axi_awstashniden", 0);
      s.set("nl_axi_awstashlpiden", 0);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wlast", 1);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_wvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      s.tick();
    }
  }

  SECTION("Outlet forwards stash opcodes and NID/LPID or converts for non-stash targets") {
    for (const int mode : {0, 1, 2}) { // 0=none, 1=basic, 2=full+NID+LPID
      Axi4OutletProfile out{
          "t_st", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.id_sources = {0};
      out.source_bits = 2;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.stash_basic = mode >= 1;
      out.axi5_ports.stash_full = mode == 2;
      out.axi5_ports.stash_nid = mode == 2;
      out.axi5_ports.stash_lpid = mode == 2;
      out.axi5_attributes.stash_nid = 12;
      out.axi5_attributes.stash_lpid = 6;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 4;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);

      const auto send_op = [&](unsigned op, unsigned len, unsigned size, unsigned nid_en,
                               unsigned nid, unsigned lpid_en, unsigned lpid, unsigned exp_snoop,
                               bool dataless) {
        Axi5Stepper s(hw.value().ir);
        const std::uint64_t u =
            (((std::uint64_t{nid_en} << 11) | nid) << out.axi5_attributes.stash_nid_offset()) |
            (((std::uint64_t{lpid_en} << 5) | lpid) << out.axi5_attributes.stash_lpid_offset()) |
            (1ULL << out.axi5_attributes.domain_offset()) |
            (std::uint64_t{op} << out.axi5_attributes.snoop_offset());
        s.set("nl_wreq_valid", 1);
        s.set("nl_wreq_write", 1);
        s.set("nl_wreq_first", 1);
        s.set("nl_wreq_last", len == 0 ? 1 : 0);
        s.set("nl_wreq_address", 0x1000);
        s.set("nl_wreq_start_address", 0x1000);
        s.set("nl_wreq_length", len);
        s.set("nl_wreq_size", size);
        s.set("nl_wreq_burst", 1);
        s.set("nl_wreq_cache", 0xf);
        s.set("nl_wreq_be", dataless ? 0 : 0xff);
        s.set("nl_wreq_user", u);
        s.set("nl_axi_awready", 0);
        s.set("nl_axi_wready", 1);
        s.set("nl_wrsp_ready", 1);
        s.tick();
        if (len > 0) {
          for (unsigned k = 1; k <= len; ++k) {
            s.set("nl_wreq_first", 0);
            s.set("nl_wreq_last", k == len ? 1 : 0);
            s.set("nl_wreq_address", 0x1000 + k * 8);
            s.tick();
          }
        }
        s.set("nl_wreq_valid", 0);
        REQUIRE(s.out("nl_axi_awvalid") == 1);
        CHECK(s.out("nl_axi_awsnoop") == exp_snoop);
        if (dataless) {
          CHECK(s.out("nl_axi_awlen") == 7);
          CHECK(s.out("nl_axi_awsize") == 3);
          CHECK(s.out("nl_axi_wvalid") == 0);
        }
        if (mode == 2) {
          CHECK(s.out("nl_axi_awstashniden") == nid_en);
          CHECK(s.out("nl_axi_awstashnid") == (nid_en ? nid : 0U));
          CHECK(s.out("nl_axi_awstashlpiden") == lpid_en);
          CHECK(s.out("nl_axi_awstashlpid") == (lpid_en ? lpid : 0U));
        }
      };

      // WriteUniquePtlStash -> 8 on basic/full, 0 (WriteUniquePtl) on none.
      send_op(write_op_unique_ptl_stash, 0, 3, 1, 0x321, 1, 0x15, mode >= 1 ? 8U : 0U, false);
      // WriteUniqueFullStash full line -> 9 on basic/full, 1 (WriteUniqueFull) on none.
      send_op(write_op_unique_full_stash, 7, 3, 1, 0x111, 0, 0, mode >= 1 ? 9U : 1U, false);
      // WriteUniqueFullStash cut (4 beats = 32B) -> 8 on basic/full, 0 (WriteUniquePtl) on none.
      send_op(write_op_unique_full_stash, 3, 3, 1, 0x111, 0, 0, mode >= 1 ? 8U : 0U, false);
      if (mode >= 1) {
        // StashOnceShared / StashOnceUnique -> 12 / 13 dataless on basic & full;
        // AWSTASHLPIDEN=1 with AWSTASHNIDEN=0 preserves LPID independently (A8.7.4).
        send_op(write_op_stash_once_shared, 0, 0, 1, 0x555, 1, 0x0a, 12U, true);
        send_op(write_op_stash_once_unique, 0, 0, 0, 0x777, 1, 0x0b, 13U, true);
      }
    }
  }
}

TEST_CASE("Prefetch, WriteZero and InvalidateHint across initiator and outlet",
          "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator handles Prefetch, InvalidateHint local OKAY and WriteZero expansion") {
    for (const unsigned max_out : {1U, 4U}) {
      Axi4InitiatorProfile init{"s_pwi", 64, 32, 4, 8, true, true, 0};
      init.start_address = true;
      init.max_outstanding = max_out;
      init.result_bits = 3;
      init.rresp_bits = 3;
      init.extended_read_ok = true;
      init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}, {0x10000, 0x10000}};
      if (max_out > 1) {
        init.tag_bits = 2;
        init.destinations = {{0x0, 0x10000}, {0x10000, 0x10000}};
      }
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.write_snoop_5 = true;
      init.axi5_ports.prefetch = true;
      init.axi5_ports.write_zero = true;
      init.axi5_ports.invalidate_hint = true;
      init.axi5_ports.stash_basic = true;
      init.axi5_ports.stash_full = true;
      init.axi5_ports.stash_nid = true;
      init.axi5_attributes.stash_nid = 12;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 4;
      init.user_bits = init.axi5_attributes.bits();
      init.write_op_windows = {{{0x0, 0x10000},
                                0,
                                write_cap_prefetch | write_cap_write_zero |
                                    write_cap_invalidate_hint | write_cap_shareable |
                                    write_cap_line_ok},
                               {{0x10000, 0x10000}, 0, write_cap_shareable | write_cap_line_ok}};
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_bready", 1);
      s.set("nl_axi_rready", 1);
      s.set("nl_wreq_ready", 1);
      s.set("nl_rreq_ready", 1);

      // 1. Prefetch (15) to supporting target (0x1000) forwards dataless; to 0x11000 gives OKAY.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 1);
      s.set("nl_axi_awaddr", 0x1000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", 1);
      s.set("nl_axi_awsnoop", 15);
      s.set("nl_axi_awstashniden", 0);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(s.out("nl_wreq_length") == 0);
      CHECK(s.out("nl_wreq_be") == 0);
      CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) ==
            write_op_prefetch);
      const auto tag0 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_first", 1);
      s.set("nl_wrsp_last", 1);
      s.set("nl_wrsp_result", 0);
      s.set("nl_wrsp_id", 1);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag0);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // Prefetch to non-supporting target (0x11000) -> local OKAY, no wreq.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 2);
      s.set("nl_axi_awaddr", 0x11000);
      s.set("nl_axi_awsnoop", 15);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // Prefetch with AWSTASHNIDEN=1 -> local SLVERR (A8.7.4 checked after all opcodes).
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 3);
      s.set("nl_axi_awaddr", 0x1000);
      s.set("nl_axi_awsnoop", 15);
      s.set("nl_axi_awstashniden", 1);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_awstashniden", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      s.tick();

      // 2. InvalidateHint (18): Normal Cacheable INCR passes to 0x2000; WRAP or NC -> SLVERR.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 4);
      s.set("nl_axi_awaddr", 0x2000);
      s.set("nl_axi_awsnoop", 18);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awburst", 1);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) ==
            write_op_invalidate_hint);
      const auto tag_ih = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_id", 4);
      if (max_out > 1)
        s.set("nl_wrsp_tag", tag_ih);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // InvalidateHint at non-supporting target (0x12000) -> local OKAY.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 5);
      s.set("nl_axi_awaddr", 0x12000);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();

      // InvalidateHint with Normal Non-cacheable (AWCACHE=0x2) -> local SLVERR.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 6);
      s.set("nl_axi_awaddr", 0x2000);
      s.set("nl_axi_awcache", 0x2);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
      s.set("nl_axi_awcache", 0xf);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 2);
      s.tick();

      // 3. WriteZero (7) to supporting target (0x3000), including Device + SYS (A11.1).
      for (const auto &[awcache, awdomain, awid] :
           {std::tuple{0xfU, 1U, 7U}, std::tuple{0x0U, 3U, 9U}}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", awid);
        s.set("nl_axi_awaddr", 0x3000);
        s.set("nl_axi_awsnoop", 7);
        s.set("nl_axi_awcache", awcache);
        s.set("nl_axi_awdomain", awdomain);
        CHECK(s.out("nl_wreq_valid") == 1);
        CHECK(s.out("nl_wreq_length") == 0);
        CHECK(s.out("nl_wreq_be") == 0);
        CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) ==
              write_op_write_zero);
        const auto tag_wz0 = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
        s.tick();
        s.set("nl_axi_awvalid", 0);
        s.set("nl_wrsp_valid", 1);
        s.set("nl_wrsp_id", awid);
        if (max_out > 1)
          s.set("nl_wrsp_tag", tag_wz0);
        s.tick();
        s.set("nl_wrsp_valid", 0);
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 0);
        s.tick();
      }

      // 4. WriteZero (7) at non-supporting target (0x13000): SH WRAP -> WriteUniqueFull;
      // Device + SYS INCR -> WriteNoSnoop (plain), both expanding to 8 zero INCR beats.
      for (const auto &[awcache, awdomain, awburst, awaddr, awid, exp_snoop] :
           {std::tuple{0xfU, 1U, 2U, 0x13010U, 8U, write_op_unique_full},
            std::tuple{0x0U, 3U, 1U, 0x13000U, 10U, write_op_plain}}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", awid);
        s.set("nl_axi_awaddr", awaddr);
        s.set("nl_axi_awburst", awburst);
        s.set("nl_axi_awsnoop", 7);
        s.set("nl_axi_awcache", awcache);
        s.set("nl_axi_awdomain", awdomain);
        std::uint64_t tag_wz1 = 0;
        for (unsigned beat = 0; beat < 8; ++beat) {
          REQUIRE(s.out("nl_wreq_valid") == 1);
          CHECK(s.out("nl_axi_wready") == 0);
          CHECK(s.out("nl_wreq_first") == (beat == 0 ? 1ULL : 0ULL));
          CHECK(s.out("nl_wreq_last") == (beat == 7 ? 1ULL : 0ULL));
          CHECK(s.out("nl_wreq_address") == 0x13000ULL + beat * 8ULL);
          CHECK(s.out("nl_wreq_start_address") == 0x13000ULL);
          CHECK(s.out("nl_wreq_length") == 7ULL);
          CHECK(s.out("nl_wreq_size") == 3ULL);
          CHECK(s.out("nl_wreq_burst") == 1ULL);
          CHECK(s.out("nl_wreq_data") == 0ULL);
          CHECK(s.out("nl_wreq_be") == 0xffULL);
          CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) ==
                exp_snoop);
          if (beat == 0 && max_out > 1)
            tag_wz1 = s.out("nl_wreq_tag");
          s.tick();
          s.set("nl_axi_awvalid", 0);
        }
        CHECK(s.out("nl_wreq_valid") == 0);
        s.set("nl_wrsp_valid", 1);
        s.set("nl_wrsp_id", awid);
        if (max_out > 1)
          s.set("nl_wrsp_tag", tag_wz1);
        s.tick();
        s.set("nl_wrsp_valid", 0);
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 0);
        s.tick();
      }

      // 5. RRESP PREFETCHED (result_prefetched = 5) maps to 3'b100 on prefetch initiator.
      s.set("nl_axi_arvalid", 1);
      s.set("nl_axi_arid", 2);
      s.set("nl_axi_araddr", 0x1000);
      s.set("nl_axi_arlen", 0);
      s.set("nl_axi_arsize", 3);
      s.set("nl_axi_arburst", 1);
      s.set("nl_axi_arcache", 0xf);
      s.set("nl_axi_ardomain", 1);
      const auto rtag = max_out > 1 ? s.out("nl_rreq_tag") : 0ULL;
      s.tick();
      s.set("nl_axi_arvalid", 0);
      s.set("nl_rrsp_valid", 1);
      s.set("nl_rrsp_first", 1);
      s.set("nl_rrsp_last", 1);
      s.set("nl_rrsp_result", result_prefetched);
      s.set("nl_rrsp_id", 2);
      s.set("nl_rrsp_data", 0xdeadbeefcafebabeULL);
      if (max_out > 1)
        s.set("nl_rrsp_tag", rtag);
      s.tick();
      s.set("nl_rrsp_valid", 0);
      CHECK(s.out("nl_axi_rvalid") == 1);
      CHECK(s.out("nl_axi_rresp") == 4);
      CHECK(s.out("nl_axi_rdata") == 0xdeadbeefcafebabeULL);
      s.tick();
    }
  }

  SECTION("Outlet emits Prefetch, WriteZero, InvalidateHint with AWIDUNQ=1 and PREFETCHED RRESP") {
    Axi4OutletProfile out{
        "t_pwi", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
    out.id_sources = {0};
    out.source_bits = 2;
    out.result_bits = 3;
    out.rresp_bits = 3;
    out.extended_read_ok = true;
    out.echo.unique = true;
    out.axi5_ports.domain = true;
    out.axi5_ports.write_snoop = true;
    out.axi5_ports.write_snoop_5 = true;
    out.axi5_ports.prefetch = true;
    out.axi5_ports.write_zero = true;
    out.axi5_ports.invalidate_hint = true;
    out.axi5_attributes.domain = 2;
    out.axi5_attributes.snoop = 4;
    out.user_bits = out.axi5_attributes.bits();
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);

    for (const auto &[op, exp_snoop, exp_idunq, dataless] :
         {std::tuple{write_op_plain, 0U, 0U, false}, std::tuple{write_op_prefetch, 15U, 1U, true},
          std::tuple{write_op_write_zero, 7U, 1U, true},
          std::tuple{write_op_invalidate_hint, 18U, 1U, true}}) {
      Axi5Stepper s(hw.value().ir);
      const std::uint64_t u = (1ULL << out.axi5_attributes.domain_offset()) |
                              (std::uint64_t{op} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      s.set("nl_wreq_address", 0x1020);
      s.set("nl_wreq_start_address", 0x1020);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", dataless ? 0 : 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_be", dataless ? 0 : 0xff);
      s.set("nl_wreq_user", u);
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 1);
      s.tick();
      s.set("nl_wreq_valid", 0);
      REQUIRE(s.out("nl_axi_awvalid") == 1);
      CHECK(s.out("nl_axi_awsnoop") == exp_snoop);
      CHECK(s.out("nl_axi_awidunq") == exp_idunq);
      if (dataless) {
        CHECK(s.out("nl_axi_awaddr") == 0x1000);
        CHECK(s.out("nl_axi_awlen") == 7);
        CHECK(s.out("nl_axi_awsize") == 3);
        CHECK(s.out("nl_axi_wvalid") == 0);
      }
    }
    // Target RRESP PREFETCHED (3'b100) becomes internal result_prefetched (5) with data intact.
    {
      Axi5Stepper s(hw.value().ir);
      s.set("nl_rreq_valid", 1);
      s.set("nl_rreq_first", 1);
      s.set("nl_rreq_last", 1);
      s.set("nl_rreq_address", 0x1000);
      s.set("nl_rreq_start_address", 0x1000);
      s.set("nl_rreq_length", 0);
      s.set("nl_rreq_size", 3);
      s.set("nl_rreq_burst", 1);
      s.set("nl_rreq_cache", 0xf);
      s.set("nl_axi_arready", 1);
      s.set("nl_rrsp_ready", 1);
      s.tick();
      s.set("nl_rreq_valid", 0);
      const auto arid = s.out("nl_axi_arid");
      s.tick();
      s.set("nl_axi_rvalid", 1);
      s.set("nl_axi_rid", arid);
      s.set("nl_axi_rdata", 0x0123456789abcdefULL);
      s.set("nl_axi_rresp", 4);
      s.set("nl_axi_rlast", 1);
      s.tick();
      s.set("nl_axi_rvalid", 0);
      CHECK(s.out("nl_rrsp_valid") == 1);
      CHECK(s.out("nl_rrsp_result") == result_prefetched);
      CHECK(s.out("nl_rrsp_data") == 0x0123456789abcdefULL);
    }
  }
}

TEST_CASE("WriteNoSnoopFull and deallocating reads across initiator and outlet",
          "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator validates WriteNoSnoopFull and ReadOnceCleanInvalid/MakeInvalid") {
    Axi4InitiatorProfile init{"s_wd", 64, 32, 4, 8, true, true, 0};
    init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}};
    init.axi5_ports.domain = true;
    init.axi5_ports.write_snoop = true;
    init.axi5_ports.read_snoop = true;
    init.axi5_ports.write_no_snoop_full = true;
    init.axi5_ports.deallocation = true;
    init.axi5_attributes.cmo = 3;
    init.axi5_attributes.domain = 2;
    init.axi5_attributes.snoop = 4;
    init.user_bits = init.axi5_attributes.bits();
    const auto hw = lower_axi4_initiator(init);
    REQUIRE(hw);
    Axi5Stepper s(hw.value().ir);
    s.set("nl_axi_bready", 1);
    s.set("nl_axi_rready", 1);
    s.set("nl_wreq_ready", 1);
    s.set("nl_rreq_ready", 1);

    // 1. WriteNoSnoopFull (AWSNOOP=1 in NSH=0 and SYS=3, 64B Regular) carries
    // write_op_no_snoop_full.
    for (const unsigned dom : {0U, 3U}) {
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 1);
      s.set("nl_axi_awaddr", 0x1000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0xf);
      s.set("nl_axi_awdomain", dom);
      s.set("nl_axi_awsnoop", 1);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wdata", 0x55);
      s.set("nl_axi_wstrb", 0xff);
      s.set("nl_axi_wlast", 0);
      CHECK(s.out("nl_wreq_valid") == 1);
      CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) ==
            write_op_no_snoop_full);
      for (unsigned k = 0; k < 8; ++k) {
        s.set("nl_axi_wlast", k == 7 ? 1 : 0);
        s.tick();
        s.set("nl_axi_awvalid", 0);
      }
      s.set("nl_axi_wvalid", 0);
      s.set("nl_wrsp_valid", 1);
      s.set("nl_wrsp_first", 1);
      s.set("nl_wrsp_last", 1);
      s.set("nl_wrsp_result", 0);
      s.set("nl_wrsp_id", 1);
      s.tick();
      s.set("nl_wrsp_valid", 0);
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 0);
      s.tick();
    }

    // Malformed WriteNoSnoopFull (non-line length=0 in NSH) -> SLVERR.
    s.set("nl_axi_awvalid", 1);
    s.set("nl_axi_awid", 2);
    s.set("nl_axi_awaddr", 0x1000);
    s.set("nl_axi_awlen", 0);
    s.set("nl_axi_awsize", 3);
    s.set("nl_axi_awburst", 1);
    s.set("nl_axi_awcache", 0xf);
    s.set("nl_axi_awdomain", 0);
    s.set("nl_axi_awsnoop", 1);
    s.set("nl_axi_wvalid", 1);
    s.set("nl_axi_wlast", 1);
    CHECK(s.out("nl_wreq_valid") == 0);
    s.tick();
    s.set("nl_axi_awvalid", 0);
    s.set("nl_axi_wvalid", 0);
    CHECK(s.out("nl_axi_bvalid") == 1);
    CHECK(s.out("nl_axi_bresp") == 2);
    s.tick();

    // 2. ReadOnceCleanInvalid (4) and ReadOnceMakeInvalid (5) in SH inside one line forward as
    // data reads with read_op_once_clean_invalid / read_op_once_make_invalid.
    for (const auto &[arsnoop, exp_op] :
         {std::pair{4U, read_op_once_clean_invalid}, {5U, read_op_once_make_invalid}}) {
      s.set("nl_axi_arvalid", 1);
      s.set("nl_axi_arid", 3);
      s.set("nl_axi_araddr", 0x2008);
      s.set("nl_axi_arlen", 1);
      s.set("nl_axi_arsize", 3);
      s.set("nl_axi_arburst", 1);
      s.set("nl_axi_arcache", 0xf);
      s.set("nl_axi_ardomain", 1);
      s.set("nl_axi_arsnoop", arsnoop);
      CHECK(s.out("nl_rreq_valid") == 1);
      CHECK(s.out("nl_rreq_length") == 1);
      CHECK(((s.out("nl_rreq_user") >> init.axi5_attributes.cmo_offset()) & 0x7U) == exp_op);
      s.tick();
      s.set("nl_axi_arvalid", 0);
      for (unsigned k = 0; k < 2; ++k) {
        s.set("nl_rrsp_valid", 1);
        s.set("nl_rrsp_first", k == 0 ? 1 : 0);
        s.set("nl_rrsp_last", k == 1 ? 1 : 0);
        s.set("nl_rrsp_result", 0);
        s.set("nl_rrsp_id", 3);
        s.set("nl_rrsp_data", 0x100 + k);
        s.tick();
        s.set("nl_rrsp_valid", 0);
        CHECK(s.out("nl_axi_rvalid") == 1);
        CHECK(s.out("nl_axi_rdata") == 0x100 + k);
        CHECK(s.out("nl_axi_rlast") == (k == 1 ? 1ULL : 0ULL));
        s.tick();
      }
    }

    // Malformed ReadOnceCleanInvalid (crossing 64B line) -> SLVERR with full beat count.
    s.set("nl_axi_arvalid", 1);
    s.set("nl_axi_arid", 4);
    s.set("nl_axi_araddr", 0x2038);
    s.set("nl_axi_arlen", 1);
    s.set("nl_axi_arsize", 3);
    s.set("nl_axi_arburst", 1);
    s.set("nl_axi_arcache", 0xf);
    s.set("nl_axi_ardomain", 1);
    s.set("nl_axi_arsnoop", 4);
    CHECK(s.out("nl_rreq_valid") == 0);
    s.tick();
    s.set("nl_axi_arvalid", 0);
    unsigned slverr_beats = 0;
    for (int cyc = 0; cyc < 8; ++cyc) {
      if (s.out("nl_axi_rvalid") == 1) {
        CHECK(s.out("nl_axi_rresp") == 2);
        ++slverr_beats;
        if (s.out("nl_axi_rlast") == 1)
          break;
      }
      s.tick();
    }
    CHECK(slverr_beats == 2);
  }

  SECTION("shareable_cache alone enables WriteNoSnoopFull at initiator and outlet") {
    Axi4InitiatorProfile init{"s_wnsf_sc", 64, 32, 4, 8, true, true, 0};
    init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}};
    init.axi5_ports.domain = true;
    init.axi5_ports.write_snoop = true;
    init.axi5_ports.shareable_cache = true;
    init.axi5_attributes.domain = 2;
    init.axi5_attributes.snoop = 5;
    init.user_bits = init.axi5_attributes.bits();
    const auto ihw = lower_axi4_initiator(init);
    REQUIRE(ihw);
    Axi5Stepper is(ihw.value().ir);
    is.set("nl_axi_bready", 1);
    is.set("nl_wreq_ready", 1);
    is.set("nl_axi_awvalid", 1);
    is.set("nl_axi_awid", 1);
    is.set("nl_axi_awaddr", 0x1000);
    is.set("nl_axi_awlen", 7);
    is.set("nl_axi_awsize", 3);
    is.set("nl_axi_awburst", 1);
    is.set("nl_axi_awcache", 0xf);
    is.set("nl_axi_awdomain", 0);
    is.set("nl_axi_awsnoop", 1);
    is.set("nl_axi_wvalid", 1);
    is.set("nl_axi_wdata", 0xaa);
    is.set("nl_axi_wstrb", 0xff);
    is.set("nl_axi_wlast", 0);
    CHECK(is.out("nl_wreq_valid") == 1);
    CHECK(((is.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0x1fU) ==
          write_op_no_snoop_full);

    Axi4OutletProfile out{
        "t_wnsf_sc", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
    out.id_sources = {0};
    out.source_bits = 2;
    out.axi5_ports.domain = true;
    out.axi5_ports.write_snoop = true;
    out.axi5_ports.shareable_cache = true;
    out.axi5_attributes.domain = 2;
    out.axi5_attributes.snoop = 5;
    out.user_bits = out.axi5_attributes.bits();
    const auto ohw = lower_axi4_outlet(out);
    REQUIRE(ohw);
    for (const auto &[len, exp] : {std::pair{7U, 1U}, {3U, 0U}}) {
      Axi5Stepper os(ohw.value().ir);
      const std::uint64_t u =
          (std::uint64_t{write_op_no_snoop_full} << out.axi5_attributes.snoop_offset());
      os.set("nl_wreq_valid", 1);
      os.set("nl_wreq_write", 1);
      os.set("nl_wreq_first", 1);
      os.set("nl_wreq_last", 0);
      os.set("nl_wreq_address", 0x1000);
      os.set("nl_wreq_start_address", 0x1000);
      os.set("nl_wreq_length", len);
      os.set("nl_wreq_size", 3);
      os.set("nl_wreq_burst", 1);
      os.set("nl_wreq_cache", 0xf);
      os.set("nl_wreq_be", 0xff);
      os.set("nl_wreq_user", u);
      os.set("nl_axi_awready", 0);
      os.set("nl_axi_wready", 1);
      os.tick();
      REQUIRE(os.out("nl_axi_awvalid") == 1);
      CHECK(os.out("nl_axi_awsnoop") == exp);
    }
  }

  SECTION("Outlet passes or downgrades WriteNoSnoopFull and deallocating reads") {
    for (const bool support : {true, false}) {
      Axi4OutletProfile out{
          "t_wd", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.id_sources = {0};
      out.source_bits = 2;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.read_snoop = true;
      out.axi5_ports.read_cmo = true;
      out.axi5_ports.write_no_snoop_full = support;
      out.axi5_ports.deallocation = support;
      out.axi5_attributes.cmo = 3;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 4;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);

      // WriteNoSnoopFull: full 64B line -> 1 if support else 0; cut 32B -> 0 always.
      for (const auto &[len, exp] : {std::pair{7U, support ? 1U : 0U}, {3U, 0U}}) {
        Axi5Stepper s(hw.value().ir);
        const std::uint64_t u =
            (std::uint64_t{write_op_no_snoop_full} << out.axi5_attributes.snoop_offset());
        s.set("nl_wreq_valid", 1);
        s.set("nl_wreq_write", 1);
        s.set("nl_wreq_first", 1);
        s.set("nl_wreq_last", 0);
        s.set("nl_wreq_address", 0x1000);
        s.set("nl_wreq_start_address", 0x1000);
        s.set("nl_wreq_length", len);
        s.set("nl_wreq_size", 3);
        s.set("nl_wreq_burst", 1);
        s.set("nl_wreq_cache", 0xf);
        s.set("nl_wreq_be", 0xff);
        s.set("nl_wreq_user", u);
        s.set("nl_axi_awready", 0);
        s.set("nl_axi_wready", 1);
        s.tick();
        REQUIRE(s.out("nl_axi_awvalid") == 1);
        CHECK(s.out("nl_axi_awsnoop") == exp);
      }

      // ReadOnceCleanInvalid (5) / ReadOnceMakeInvalid (6) -> 4 / 5 if support else 0 (ReadOnce),
      // keeping original burst length and returning read data intact (NOT treated as read CMO!).
      for (const auto &[op, exp] : {std::pair{read_op_once_clean_invalid, support ? 4U : 0U},
                                    {read_op_once_make_invalid, support ? 5U : 0U}}) {
        Axi5Stepper s(hw.value().ir);
        const std::uint64_t u = (std::uint64_t{op} << out.axi5_attributes.cmo_offset()) |
                                (1ULL << out.axi5_attributes.domain_offset());
        s.set("nl_rreq_valid", 1);
        s.set("nl_rreq_first", 1);
        s.set("nl_rreq_last", 1);
        s.set("nl_rreq_address", 0x2008);
        s.set("nl_rreq_start_address", 0x2008);
        s.set("nl_rreq_length", 1);
        s.set("nl_rreq_size", 3);
        s.set("nl_rreq_burst", 1);
        s.set("nl_rreq_cache", 0xf);
        s.set("nl_rreq_user", u);
        s.set("nl_axi_arready", 1);
        s.set("nl_rrsp_ready", 1);
        s.tick();
        s.set("nl_rreq_valid", 0);
        REQUIRE(s.out("nl_axi_arvalid") == 1);
        CHECK(s.out("nl_axi_arsnoop") == exp);
        CHECK(s.out("nl_axi_araddr") == 0x2008);
        CHECK(s.out("nl_axi_arlen") == 1);
        const auto arid = s.out("nl_axi_arid");
        s.tick();
        for (unsigned k = 0; k < 2; ++k) {
          s.set("nl_axi_rvalid", 1);
          s.set("nl_axi_rid", arid);
          s.set("nl_axi_rdata", 0xfeedface12345678ULL + k);
          s.set("nl_axi_rresp", 0);
          s.set("nl_axi_rlast", k == 1 ? 1 : 0);
          s.tick();
          s.set("nl_axi_rvalid", 0);
          CHECK(s.out("nl_rrsp_valid") == 1);
          CHECK(s.out("nl_rrsp_data") == 0xfeedface12345678ULL + k);
          CHECK(s.out("nl_rrsp_last") == (k == 1 ? 1ULL : 0ULL));
          s.tick();
        }
      }
    }
  }
}

TEST_CASE("WriteDeferrable legality, local UNSUPPORTED, DEFER and timeout", "[axi5][ace5-lite]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator forwards WriteDeferrable with DEFER/UNSUPPORTED or answers locally") {
    for (const unsigned max_out : {1U, 4U}) {
      Axi4InitiatorProfile init{"s_def", 64, 32, 4, 8, true, true, 0};
      init.max_outstanding = max_out;
      init.result_bits = 3;
      init.bresp_bits = 3;
      init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}, {0x10000, 0x10000}};
      if (max_out > 1) {
        init.tag_bits = 2;
        init.destinations = {{0x0, 0x10000}, {0x10000, 0x10000}};
      }
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.write_snoop_5 = true;
      init.axi5_ports.write_deferrable = true;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 4;
      init.user_bits = init.axi5_attributes.bits();
      init.write_op_windows = {
          {{0x0, 0x10000}, 0, write_cap_deferrable | write_cap_shareable | write_cap_line_ok},
          {{0x10000, 0x10000}, 0, write_cap_shareable | write_cap_line_ok}};
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_bready", 1);
      s.set("nl_wreq_ready", 1);

      // 1. Legal 8x8B (all lanes 0xff) and 16x4B (alternating active lanes 0x0f/0xf0)
      // WriteDeferrable in SYS (Device 0x0 and Normal NC 0x2) return DEFER (4) and UNSUPPORTED (7).
      for (const auto &[len, size, cache, net_res, exp_bresp] :
           {std::tuple{7U, 3U, 0x0U, result_defer, 4U},
            std::tuple{15U, 2U, 0x2U, result_unsupported, 7U}}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", 1);
        s.set("nl_axi_awaddr", 0x1000);
        s.set("nl_axi_awlen", len);
        s.set("nl_axi_awsize", size);
        s.set("nl_axi_awburst", 1);
        s.set("nl_axi_awcache", cache);
        s.set("nl_axi_awdomain", 3);
        s.set("nl_axi_awsnoop", 16);
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wdata", 0x42);
        s.set("nl_axi_wstrb", size == 2 ? 0x0f : 0xff);
        s.set("nl_axi_wlast", 0);
        CHECK(s.out("nl_wreq_valid") == 1);
        CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) ==
              write_op_deferrable);
        const auto tag = max_out > 1 ? s.out("nl_wreq_tag") : 0ULL;
        for (unsigned k = 0; k <= len; ++k) {
          s.set("nl_axi_wstrb", size == 2 ? ((k & 1U) ? 0xf0 : 0x0f) : 0xff);
          s.set("nl_axi_wlast", k == len ? 1 : 0);
          s.tick();
          s.set("nl_axi_awvalid", 0);
        }
        s.set("nl_axi_wvalid", 0);
        s.set("nl_wrsp_valid", 1);
        s.set("nl_wrsp_first", 1);
        s.set("nl_wrsp_last", 1);
        s.set("nl_wrsp_result", net_res);
        s.set("nl_wrsp_id", 1);
        if (max_out > 1)
          s.set("nl_wrsp_tag", tag);
        s.tick();
        s.set("nl_wrsp_valid", 0);
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == exp_bresp);
        s.tick();
      }

      // 2. Legal WriteDeferrable to non-supporting target (0x11000) -> local UNSUPPORTED (7), no
      // target request.
      s.set("nl_axi_awvalid", 1);
      s.set("nl_axi_awid", 2);
      s.set("nl_axi_awaddr", 0x11000);
      s.set("nl_axi_awlen", 7);
      s.set("nl_axi_awsize", 3);
      s.set("nl_axi_awburst", 1);
      s.set("nl_axi_awcache", 0x0);
      s.set("nl_axi_awdomain", 3);
      s.set("nl_axi_awsnoop", 16);
      s.set("nl_axi_wvalid", 1);
      s.set("nl_axi_wstrb", 0xff);
      for (unsigned k = 0; k < 8; ++k) {
        s.set("nl_axi_wlast", k == 7 ? 1 : 0);
        CHECK(s.out("nl_wreq_valid") == 0);
        s.tick();
        s.set("nl_axi_awvalid", 0);
      }
      s.set("nl_axi_wvalid", 0);
      if (max_out > 1)
        s.tick();
      CHECK(s.out("nl_axi_bvalid") == 1);
      CHECK(s.out("nl_axi_bresp") == 7);
      s.tick();

      // 3. Partial active WSTRB on WriteDeferrable -> SLVERR (2) both at supporting target (even
      // when target answers DEFER) and at non-supporting target (overrides UNSUPPORTED), for both
      // 8x8B and 16x4B transfers.
      for (const auto &[addr, len, size, bad_beat, bad_strb, routed] :
           {std::tuple{0x1000ULL, 7U, 3U, 3U, 0xfeU, true},
            std::tuple{0x1000ULL, 15U, 2U, 1U, 0x0fU, true},
            std::tuple{0x11000ULL, 7U, 3U, 7U, 0x7fU, false},
            std::tuple{0x11000ULL, 15U, 2U, 5U, 0xe0U, false}}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", 4);
        s.set("nl_axi_awaddr", addr);
        s.set("nl_axi_awlen", len);
        s.set("nl_axi_awsize", size);
        s.set("nl_axi_awburst", 1);
        s.set("nl_axi_awcache", 0x0);
        s.set("nl_axi_awdomain", 3);
        s.set("nl_axi_awsnoop", 16);
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wstrb", size == 2 ? 0x0f : 0xff);
        const auto tag = (routed && max_out > 1) ? s.out("nl_wreq_tag") : 0ULL;
        for (unsigned k = 0; k <= len; ++k) {
          const unsigned good = size == 2 ? ((k & 1U) ? 0xf0 : 0x0f) : 0xff;
          s.set("nl_axi_wstrb", k == bad_beat ? bad_strb : good);
          s.set("nl_axi_wlast", k == len ? 1 : 0);
          s.tick();
          s.set("nl_axi_awvalid", 0);
        }
        s.set("nl_axi_wvalid", 0);
        if (routed) {
          s.set("nl_wrsp_valid", 1);
          s.set("nl_wrsp_first", 1);
          s.set("nl_wrsp_last", 1);
          s.set("nl_wrsp_result", result_defer);
          s.set("nl_wrsp_id", 4);
          if (max_out > 1)
            s.set("nl_wrsp_tag", tag);
          s.tick();
          s.set("nl_wrsp_valid", 0);
        } else if (max_out > 1) {
          s.tick();
        }
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 2);
        s.tick();
      }

      // 4. Malformed WriteDeferrable (non-SYS, Cacheable, unaligned, WRAP, wrong size) -> SLVERR
      // (2), NOT UNSUPPORTED.
      for (const auto &[addr, len, size, burst, cache, dom] :
           {std::tuple{0x1000ULL, 7U, 3U, 1U, 0x0U, 0U},     // NSH
            std::tuple{0x1000ULL, 7U, 3U, 1U, 0xfU, 3U},     // Cacheable
            std::tuple{0x1008ULL, 7U, 3U, 1U, 0x0U, 3U},     // Unaligned
            std::tuple{0x1000ULL, 7U, 3U, 2U, 0x0U, 3U},     // WRAP
            std::tuple{0x1000ULL, 3U, 3U, 1U, 0x0U, 3U},     // 32B != 64B
            std::tuple{0x1000ULL, 31U, 1U, 1U, 0x0U, 3U}}) { // 2B beats
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", 3);
        s.set("nl_axi_awaddr", addr);
        s.set("nl_axi_awlen", len);
        s.set("nl_axi_awsize", size);
        s.set("nl_axi_awburst", burst);
        s.set("nl_axi_awcache", cache);
        s.set("nl_axi_awdomain", dom);
        s.set("nl_axi_awsnoop", 16);
        s.set("nl_axi_wvalid", 1);
        s.set("nl_axi_wstrb", 0xff);
        for (unsigned k = 0; k <= len; ++k) {
          s.set("nl_axi_wlast", k == len ? 1 : 0);
          CHECK(s.out("nl_wreq_valid") == 0);
          s.tick();
          s.set("nl_axi_awvalid", 0);
        }
        s.set("nl_axi_wvalid", 0);
        if (max_out > 1)
          s.tick();
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 2);
        s.tick();
      }
    }
  }

  SECTION(
      "Outlet emits AWSNOOP=16 with AWIDUNQ=1, maps DEFER/UNSUPPORTED, and timeout gives SLVERR") {
    for (const unsigned timeout_cycles : {0U, 16U}) {
      Axi4OutletProfile out{
          "t_def", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.id_sources = {0};
      out.source_bits = 2;
      out.result_bits = 3;
      out.bresp_bits = 3;
      out.echo.unique = true;
      out.timeout_cycles = timeout_cycles;
      out.timeout_error_on_expiry = timeout_cycles != 0;
      out.axi5_ports.domain = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.write_snoop_5 = true;
      out.axi5_ports.write_deferrable = true;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 4;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);

      const auto drive = [&](unsigned bresp_in, unsigned expect_result, bool let_timeout) {
        Axi5Stepper s(hw.value().ir);
        const std::uint64_t u =
            (3ULL << out.axi5_attributes.domain_offset()) |
            (std::uint64_t{write_op_deferrable} << out.axi5_attributes.snoop_offset());
        s.set("nl_wreq_valid", 1);
        s.set("nl_wreq_write", 1);
        s.set("nl_wreq_first", 1);
        s.set("nl_wreq_last", 0);
        s.set("nl_wreq_address", 0x1000);
        s.set("nl_wreq_start_address", 0x1000);
        s.set("nl_wreq_length", 7);
        s.set("nl_wreq_size", 3);
        s.set("nl_wreq_burst", 1);
        s.set("nl_wreq_cache", 0x0);
        s.set("nl_wreq_be", 0xff);
        s.set("nl_wreq_user", u);
        s.set("nl_axi_awready", 0);
        s.set("nl_axi_wready", 1);
        s.set("nl_wrsp_ready", 1);
        s.tick();
        REQUIRE(s.out("nl_axi_awvalid") == 1);
        CHECK(s.out("nl_axi_awsnoop") == 16);
        CHECK(s.out("nl_axi_awidunq") == 1);
        const auto awid = s.out("nl_axi_awid");
        s.set("nl_axi_awready", 1);
        for (unsigned k = 1; k < 8; ++k) {
          s.set("nl_wreq_first", 0);
          s.set("nl_wreq_last", k == 7 ? 1 : 0);
          s.set("nl_wreq_address", 0x1000 + k * 8);
          s.tick();
        }
        s.set("nl_wreq_valid", 0);
        bool done = false;
        if (let_timeout) {
          for (int cyc = 0; cyc < 32; ++cyc) {
            if (s.out("nl_wrsp_valid") == 1) {
              CHECK(s.out("nl_wrsp_result") == 2); // SLVERR, NOT DEFER!
              done = true;
              break;
            }
            s.tick();
          }
        } else {
          s.set("nl_axi_bvalid", 1);
          s.set("nl_axi_bid", awid);
          s.set("nl_axi_bresp", bresp_in);
          for (int cyc = 0; cyc < 8; ++cyc) {
            if (s.out("nl_wrsp_valid") == 1) {
              CHECK(s.out("nl_wrsp_result") == expect_result);
              done = true;
              break;
            }
            if (s.out("nl_axi_bready") == 1) {
              s.tick();
              s.set("nl_axi_bvalid", 0);
            } else {
              s.tick();
            }
          }
        }
        CHECK(done);
      };

      if (timeout_cycles == 0) {
        drive(4, result_defer, false);
        drive(7, result_unsupported, false);
      } else {
        drive(0, 2, true);
      }
    }
  }
}

TEST_CASE("StashTranslation and UnstashTranslation across initiator and outlet",
          "[axi5][ace5-lite][untranslated]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION(
      "Initiator validates v3 AWMMUVALID/stash enables and routes to translation target or OKAY") {
    for (const bool mmu_supports : {true, false}) {
      Axi4InitiatorProfile init{"s_trst", 64, 32, 4, 8, true, true, 0};
      init.start_address = true;
      init.result_bits = 3;
      init.bresp_bits = 3;
      init.rresp_bits = 3;
      init.transfault = true;
      init.translation_by_valid = true;
      init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}};
      init.axi5_ports.domain = true;
      init.axi5_ports.write_snoop = true;
      init.axi5_ports.write_snoop_5 = true;
      init.axi5_ports.stash_basic = true;
      init.axi5_ports.stash_full = true;
      init.axi5_ports.stash_nid = true;
      init.axi5_ports.unstash_translation = true;
      init.axi5_ports.mmu_valid = true;
      init.axi5_ports.mmu_secsid = true;
      init.axi5_ports.mmu_sid = 8;
      init.axi5_attributes.mmu_valid = 1;
      init.axi5_attributes.mmu_secsid = 1;
      init.axi5_attributes.mmu_sid = 8;
      init.axi5_attributes.stash_nid = 12;
      init.axi5_attributes.domain = 2;
      init.axi5_attributes.snoop = 4;
      init.user_bits = init.axi5_attributes.bits();
      init.translation_write_caps = mmu_supports
                                        ? (write_cap_stash_trans | write_cap_unstash_trans |
                                           write_cap_shareable | write_cap_line_ok)
                                        : (write_cap_shareable | write_cap_line_ok);
      const auto hw = lower_axi4_initiator(init);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      s.set("nl_axi_bready", 1);
      s.set("nl_wreq_ready", 1);

      // 1. StashTranslation (14) & UnstashTranslation (17) with AWMMUVALID=1, un-rounded VA
      // 0xdead0123: forward dataless to translation target if supported, else local OKAY.
      for (const auto &[awsnoop, exp_op] :
           {std::pair{14U, write_op_stash_translation}, {17U, write_op_unstash_translation}}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", 1);
        s.set("nl_axi_awaddr", 0xdead0123ULL);
        s.set("nl_axi_awlen", 0);
        s.set("nl_axi_awsize", 3);
        s.set("nl_axi_awburst", 1);
        s.set("nl_axi_awcache", 0xf);
        s.set("nl_axi_awdomain", 0);
        s.set("nl_axi_awsnoop", awsnoop);
        s.set("nl_axi_awmmuvalid", 1);
        s.set("nl_axi_awmmusecsid", 1);
        s.set("nl_axi_awmmusid", 0x5a);
        s.set("nl_axi_awstashniden", 0);
        CHECK(s.out("nl_axi_wready") == 0);
        if (mmu_supports) {
          CHECK(s.out("nl_wreq_valid") == 1);
          CHECK(s.out("nl_wreq_start_address") == 0xdead0123ULL);
          CHECK(s.out("nl_wreq_be") == 0);
          CHECK(((s.out("nl_wreq_user") >> init.axi5_attributes.snoop_offset()) & 0xfU) == exp_op);
          s.tick();
          s.set("nl_axi_awvalid", 0);
          s.set("nl_wrsp_valid", 1);
          s.set("nl_wrsp_first", 1);
          s.set("nl_wrsp_last", 1);
          s.set("nl_wrsp_result", 0);
          s.set("nl_wrsp_id", 1);
          s.tick();
          s.set("nl_wrsp_valid", 0);
        } else {
          CHECK(s.out("nl_wreq_valid") == 0);
          s.tick();
          s.set("nl_axi_awvalid", 0);
        }
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 0);
        s.tick();
      }

      // 2. Malformed: AWMMUVALID=0, AWSTASHNIDEN=1, FIXED burst, or AWLOCK=1 -> local SLVERR.
      for (const auto &[mmu_v, nid_en, burst, lock] :
           {std::tuple{0U, 0U, 1U, 0U}, std::tuple{1U, 1U, 1U, 0U}, std::tuple{1U, 0U, 0U, 0U},
            std::tuple{1U, 0U, 1U, 1U}}) {
        s.set("nl_axi_awvalid", 1);
        s.set("nl_axi_awid", 2);
        s.set("nl_axi_awaddr", 0x1000);
        s.set("nl_axi_awburst", burst);
        s.set("nl_axi_awlock", lock);
        s.set("nl_axi_awsnoop", 14);
        s.set("nl_axi_awmmuvalid", mmu_v);
        s.set("nl_axi_awstashniden", nid_en);
        CHECK(s.out("nl_wreq_valid") == 0);
        s.tick();
        s.set("nl_axi_awvalid", 0);
        CHECK(s.out("nl_axi_bvalid") == 1);
        CHECK(s.out("nl_axi_bresp") == 2);
        s.tick();
      }
    }
  }

  SECTION("Outlet preserves un-rounded virtual address, emits AWSNOOP 14/17 and AWIDUNQ on 17") {
    Axi4OutletProfile out{
        "t_trst", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
    out.id_sources = {0};
    out.source_bits = 2;
    out.address_bits = 32;
    out.translation_target = true;
    out.echo.unique = true;
    out.axi5_ports.domain = true;
    out.axi5_ports.write_snoop = true;
    out.axi5_ports.write_snoop_5 = true;
    out.axi5_ports.stash_basic = true;
    out.axi5_ports.stash_full = true;
    out.axi5_ports.unstash_translation = true;
    out.axi5_ports.mmu_valid = true;
    out.axi5_ports.mmu_secsid = true;
    out.axi5_ports.mmu_sid = 8;
    out.axi5_attributes.mmu_valid = 1;
    out.axi5_attributes.mmu_secsid = 1;
    out.axi5_attributes.mmu_sid = 8;
    out.axi5_attributes.domain = 2;
    out.axi5_attributes.snoop = 4;
    out.user_bits = out.axi5_attributes.bits();
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);

    for (const auto &[op, exp_snoop, exp_idunq] :
         {std::tuple{write_op_stash_translation, 14U, 0U},
          std::tuple{write_op_unstash_translation, 17U, 1U}}) {
      Axi5Stepper s(hw.value().ir);
      const std::uint64_t u = (1ULL << out.axi5_attributes.mmu_valid_offset()) |
                              (1ULL << (out.axi5_attributes.mmu_valid_offset() + 1)) |
                              (0x5aULL << (out.axi5_attributes.mmu_valid_offset() + 2)) |
                              (std::uint64_t{op} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 1);
      s.set("nl_wreq_address", 0xdead0123ULL);
      s.set("nl_wreq_start_address", 0xdead0123ULL);
      s.set("nl_wreq_length", 0);
      s.set("nl_wreq_size", 0);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_be", 0);
      s.set("nl_wreq_user", u);
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 1);
      s.tick();
      REQUIRE(s.out("nl_axi_awvalid") == 1);
      CHECK(s.out("nl_axi_awsnoop") == exp_snoop);
      CHECK(s.out("nl_axi_awidunq") == exp_idunq);
      CHECK(s.out("nl_axi_awaddr") == 0xdead0123ULL);
      CHECK(s.out("nl_axi_awmmuvalid") == 1);
      CHECK(s.out("nl_axi_awmmusid") == 0x5a);
      CHECK(s.out("nl_axi_wvalid") == 0);
    }
  }
}

TEST_CASE("Shareable_Cache_Support carries ReadShared, ReadClean, WriteBackFull, WriteEvictFull "
          "and OKAYDIRTY",
          "[axi5][ace5-lite][shareable-cache]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  SECTION("Initiator forwards ReadShared/ReadClean to supporting windows and rejects others") {
    Axi4InitiatorProfile init{"s_sc", 64, 32, 3, 8, true, true, 0};
    init.start_address = true;
    init.result_bits = 3;
    init.rresp_bits = 3;
    init.extended_read_ok = true;
    init.axi5_ports.domain = true;
    init.axi5_ports.read_snoop = true;
    init.axi5_ports.write_snoop = true;
    init.axi5_ports.shareable_cache = true;
    init.axi5_attributes.cmo = 4;
    init.axi5_attributes.domain = 2;
    init.axi5_attributes.snoop = 5;
    init.user_bits = init.axi5_attributes.bits();
    init.admitted_windows = std::vector<AddressWindow>{{0x0, 0x10000}, {0x10000, 0x10000}};
    init.cmo_windows = {CmoWindow{{0x0, 0x10000}, 0, true, false, false, true}};
    init.write_op_windows = {
        WriteOpWindow{
            {0x0, 0x10000}, 0, write_cap_shareable | write_cap_shareable_cache | write_cap_line_ok},
        WriteOpWindow{{0x10000, 0x10000}, 0, write_cap_shareable | write_cap_line_ok}};
    const auto hw = lower_axi4_initiator(init);
    REQUIRE(hw);
    Axi5Stepper s(hw.value().ir);
    s.set("nl_rreq_ready", 1);
    s.set("nl_wreq_ready", 1);
    s.set("nl_axi_rready", 1);
    s.set("nl_axi_bready", 1);

    // 1. ReadShared (1) to supporting window -> forwarded with read_op_read_shared (7), OKAYDIRTY.
    s.set("nl_axi_arvalid", 1);
    s.set("nl_axi_arid", 1);
    s.set("nl_axi_araddr", 0x0040);
    s.set("nl_axi_arlen", 7);
    s.set("nl_axi_arsize", 3);
    s.set("nl_axi_arburst", 1);
    s.set("nl_axi_arcache", 0xf);
    s.set("nl_axi_ardomain", 1);
    s.set("nl_axi_arsnoop", 1);
    CHECK(s.out("nl_rreq_valid") == 1);
    const auto cmo_off = init.user_bits - init.axi5_attributes.snoop - init.axi5_attributes.domain -
                         init.axi5_attributes.cmo;
    CHECK(((s.out("nl_rreq_user") >> cmo_off) & 0xfU) == read_op_read_shared);
    s.tick();
    s.set("nl_axi_arvalid", 0);
    for (unsigned i = 0; i < 8; ++i) {
      s.set("nl_rrsp_valid", 1);
      s.set("nl_rrsp_first", i == 0 ? 1 : 0);
      s.set("nl_rrsp_last", i == 7 ? 1 : 0);
      s.set("nl_rrsp_result", result_okaydirty);
      s.set("nl_rrsp_data", 0x12340000ULL + i);
      s.tick();
      CHECK(s.out("nl_axi_rvalid") == 1);
      CHECK(s.out("nl_axi_rresp") == 6);
      CHECK(s.out("nl_axi_rdata") == 0x12340000ULL + i);
      CHECK(s.out("nl_axi_rlast") == (i == 7 ? 1U : 0U));
    }
    s.set("nl_rrsp_valid", 0);
    s.tick();

    // 2. ReadClean (2) to non-supporting window (0x10040) -> local SLVERR with 8 beats, no rreq.
    s.set("nl_axi_arvalid", 1);
    s.set("nl_axi_araddr", 0x10040);
    s.set("nl_axi_arsnoop", 2);
    CHECK(s.out("nl_rreq_valid") == 0);
    s.tick();
    s.set("nl_axi_arvalid", 0);
    s.tick();
    for (unsigned i = 0; i < 8; ++i) {
      CHECK(s.out("nl_axi_rvalid") == 1);
      CHECK(s.out("nl_axi_rresp") == 2);
      CHECK(s.out("nl_axi_rlast") == (i == 7 ? 1U : 0U));
      s.tick();
    }

    // 3. WriteEvictFull (5) to non-supporting window (0x10040) -> drains 8 W beats, local OKAY.
    s.set("nl_axi_awvalid", 1);
    s.set("nl_axi_awid", 2);
    s.set("nl_axi_awaddr", 0x10040);
    s.set("nl_axi_awlen", 7);
    s.set("nl_axi_awsize", 3);
    s.set("nl_axi_awburst", 1);
    s.set("nl_axi_awcache", 0xf);
    s.set("nl_axi_awdomain", 1);
    s.set("nl_axi_awsnoop", 5);
    s.set("nl_axi_wvalid", 1);
    s.set("nl_axi_wstrb", 0xff);
    for (unsigned i = 0; i < 8; ++i) {
      s.set("nl_axi_wlast", i == 7 ? 1 : 0);
      CHECK(s.out("nl_wreq_valid") == 0);
      s.tick();
      s.set("nl_axi_awvalid", 0);
    }
    s.set("nl_axi_wvalid", 0);
    CHECK(s.out("nl_axi_bvalid") == 1);
    CHECK(s.out("nl_axi_bresp") == 0);
    s.tick();
  }

  SECTION("Outlet emits ReadShared/ReadClean/WriteBackFull/WriteEvictFull and downgrades WBF") {
    for (const bool sc : {true, false}) {
      Axi4OutletProfile out{
          "t_sc", 64, 4, 8, 2, true, std::vector<AddressMapping>{{0x0, 0x10000, 0, {}, 0, 0}}};
      out.id_sources = {0};
      out.source_bits = 2;
      out.address_bits = 32;
      out.result_bits = 3;
      out.rresp_bits = sc ? 3U : 2U;
      out.extended_read_ok = true;
      out.axi5_ports.domain = true;
      out.axi5_ports.read_snoop = true;
      out.axi5_ports.write_snoop = true;
      out.axi5_ports.shareable_cache = sc;
      out.axi5_attributes.cmo = 4;
      out.axi5_attributes.domain = 2;
      out.axi5_attributes.snoop = 5;
      out.user_bits = out.axi5_attributes.bits();
      const auto hw = lower_axi4_outlet(out);
      REQUIRE(hw);
      Axi5Stepper s(hw.value().ir);
      const std::uint64_t u_wbf =
          (1ULL << out.axi5_attributes.domain_offset()) |
          (std::uint64_t{write_op_write_back_full} << out.axi5_attributes.snoop_offset());
      s.set("nl_wreq_valid", 1);
      s.set("nl_wreq_write", 1);
      s.set("nl_wreq_first", 1);
      s.set("nl_wreq_last", 0);
      s.set("nl_wreq_address", 0x0040);
      s.set("nl_wreq_start_address", 0x0040);
      s.set("nl_wreq_length", 7);
      s.set("nl_wreq_size", 3);
      s.set("nl_wreq_burst", 1);
      s.set("nl_wreq_cache", 0xf);
      s.set("nl_wreq_be", 0xff);
      s.set("nl_wreq_user", u_wbf);
      s.set("nl_axi_awready", 0);
      s.set("nl_axi_wready", 0);
      s.tick();
      REQUIRE(s.out("nl_axi_awvalid") == 1);
      CHECK(s.out("nl_axi_awsnoop") == (sc ? 3U : 1U));
    }
  }
}

TEST_CASE("A port pipe carries every field of its channel", "[axi5]") {
  using namespace nocloom;
  using namespace nocloom::detail;
  auto d = parsed(R"(schema_version: 10
name: port_pipes
address_width: 32
clock_gating: false
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
initiators:
  - {name: dma, clock_domain: main, protocol: axi5, data_width: 64, id_width: 2, len_width: 8,
     translation_target: smmu, pipes: {request: {slice: full}, response: {slice: full}},
     axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true, interface_check: all}}
targets:
  - {name: smmu, clock_domain: main, protocol: axi5, data_width: 64, id_width: 6, len_width: 8,
     attributes: amba, pipes: {request: {slice: full}},
     axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true, interface_check: all},
     mappings: [{base: '0x0', size: '0x10000'}]}
transport: {data_width: 64}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)");
  for (const auto version : {Axi5Untranslated::V3, Axi5Untranslated::V4})
    for (const auto slice : {PipeSlice::Backward, PipeSlice::Forward, PipeSlice::Full}) {
      d.initiators[0].axi5->untranslated = d.targets[0].axi5->untranslated = version;
      d.initiators[0].pipes.request.slice = slice;
      CHECK(generate(d));
    }
  const auto plan = build_network_plan(d);
  REQUIRE(plan);
  {
    // Every request of a lone v2 initiator is untranslated: the target needs no slot for
    // AxMMUVALID.
    auto same = d;
    same.initiators[0].axi5->untranslated = Axi5Untranslated::V2;
    CHECK(generate(same));
    const auto one = build_network_plan(same);
    REQUIRE(one);
    const auto &fixed = one.value().targets[0].pipes, &carried = plan.value().targets[0].pipes;
    REQUIRE(fixed.size() == carried.size());
    for (std::size_t i = 0; i < fixed.size(); ++i) {
      const auto channel = fixed[i].name.substr(fixed[i].name.rfind('/') + 1);
      CHECK(fixed[i].bits + (channel == "aw" || channel == "ar" ? 1 : 0) == carried[i].bits);
    }
  }
  const auto lowered = lower_axi4_exchange_composition(plan.value());
  REQUIRE(lowered);
  const auto &good = lowered.value();
  REQUIRE(verify_axi4_exchange_composition(good));
  const auto refused_for = [](const ExchangeHardware &h, const std::string &port) {
    const auto status = verify_axi4_exchange_composition(h);
    REQUIRE_FALSE(status);
    CAPTURE(status.diagnostics().front().message);
    CHECK(status.diagnostics().front().message.find("does not carry " + port) != std::string::npos);
  };
  for (const std::string channel : {"aw", "ar"}) {
    CAPTURE(channel);
    {
      // The slot of the initiator pipe has no field for AxMMUVALID.
      const auto port = "nl_i_dma_" + channel + "mmuvalid";
      auto bad = good;
      unsigned found = 0;
      for (unsigned i = 0;; ++i) {
        const auto field =
            bad.bindings.find("source/dma/pipe/" + channel + ".input.field" + std::to_string(i));
        if (field == bad.bindings.end())
          break;
        bool from_port = false;
        walk_cone(
            good.ir, field->second, [](ValueId) {},
            [&](ValueId id) {
              from_port = good.ir.ports[good.ir.values[id.index].input_port.index].name == port;
            });
        if (from_port) {
          field->second = bad.bindings.at("source/dma/pipe/" + channel + ".input.valid");
          ++found;
        }
      }
      REQUIRE(found == 1);
      refused_for(bad, port);
    }
    {
      // The target port takes AxMMUVALID from the front of the pipe.
      const auto port = "nl_t_smmu_" + channel + "mmuvalid";
      auto bad = good;
      const auto driver = std::ranges::find_if(
          bad.ir.drivers, [&](const auto &x) { return bad.ir.ports[x.port.index].name == port; });
      REQUIRE(driver != bad.ir.drivers.end());
      const auto pipe = "target/smmu/pipe/" + channel;
      unsigned found = 0;
      for (unsigned i = 0; good.bindings.contains(pipe + ".output.field" + std::to_string(i)); ++i)
        if (good.bindings.at(pipe + ".output.field" + std::to_string(i)).index ==
            driver->value.index) {
          driver->value = good.bindings.at(pipe + ".input.field" + std::to_string(i));
          ++found;
          break;
        }
      REQUIRE(found == 1);
      refused_for(bad, port);
    }
  }
}
