#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <regex>
#include <string>

namespace {
// An ACE5-Lite initiator and target beside an AXI4 initiator and an APB4 target. PORT and OBJECT
// set the protocol and the axi5 object of the two ACE5-Lite endpoints.
const char *const yaml = R"(schema_version: 10
name: ace5_ports
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu, clock_domain: main, protocol: PORT, data_width: 64, id_width: 3, len_width: 8,
     axi5: OBJECT}
  - {name: dma, clock_domain: main, protocol: axi4, data_width: 32}
targets:
  - {name: ram, clock_domain: main, protocol: PORT, data_width: 32, len_width: 8,
     attributes: amba, axi5: OBJECT, mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: uart, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x10000', size: '0x1000'}]}
transport: {data_width: 32}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
std::string with(const std::string &protocol, const std::string &object = "{}") {
  return std::regex_replace(std::regex_replace(yaml, std::regex("PORT"), protocol),
                            std::regex("OBJECT"), object);
}
nocloom::Definition parsed(const std::string &text) {
  const auto result = nocloom::config::parse(text, "ace5_ports.yaml");
  REQUIRE(result);
  return result.value().definition;
}
const std::string &artifact(const nocloom::ArtifactSet &set, const std::string &suffix) {
  const auto at =
      std::ranges::find_if(set, [&](const auto &a) { return a.path.ends_with(suffix); });
  REQUIRE(at != set.end());
  return at->text;
}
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
bool port(const std::string &rtl, const std::string &declaration) {
  return rtl.find(declaration) != std::string::npos;
}
} // namespace

TEST_CASE("ACE5-Lite endpoints have the shareable transaction ports", "[ace5-lite]") {
  using namespace nocloom;
  const auto ace = parsed(with("ace5_lite"));
  CHECK(ace.initiators[0].protocol == Protocol::Ace5Lite);
  GenerationOptions options;
  options.ipxact = true;
  const auto r = generate(ace, options);
  REQUIRE(r);
  const auto &rtl = artifact(r.value(), ".v");
  for (const auto *declaration :
       {"input wire [1:0] nl_i_cpu_awdomain,", "input wire [3:0] nl_i_cpu_awsnoop,",
        "input wire [1:0] nl_i_cpu_ardomain,", "input wire [3:0] nl_i_cpu_arsnoop,",
        "output wire [1:0] nl_t_ram_awdomain,", "output wire [3:0] nl_t_ram_awsnoop,",
        "output wire [1:0] nl_t_ram_ardomain,", "output wire [3:0] nl_t_ram_arsnoop,",
        "nl_i_cpu_awprot,", "nl_t_ram_awprot,"})
    CHECK(port(rtl, declaration));
  // Issue L has no barriers, and the AXI4 initiator keeps its ports.
  for (const auto *absent : {"awbar", "arbar", "nl_i_dma_awdomain", "nl_i_dma_awsnoop"})
    CHECK_FALSE(port(rtl, absent));
  const auto &map = artifact(r.value(), ".map.json");
  CHECK(port(map, R"("cpu": "ace5_lite")"));
  CHECK(port(map, R"("ram": "ace5_lite")"));
  const auto &xml = artifact(r.value(), ".xml");
  CHECK(port(xml, R"(spirit:library="AMBA5" spirit:name="ACE5-Lite" spirit:version="r0p0_0")"));
  CHECK(port(xml, "<spirit:name>AWDOMAIN</spirit:name>"));
  // The same properties on axi5 endpoints give the same hardware.
  const auto axi5 =
      parsed(with("axi5", "{shareable: true, write_snoop_width: 4, read_snoop_width: 4}"));
  const auto same = generate(axi5, options);
  REQUIRE(same);
  CHECK(artifact(same.value(), ".v") == rtl);
  // A target port may omit AxSNOOP: it then sends only opcodes of zero.
  auto target_only = parsed(with("ace5_lite"));
  target_only.targets[0].axi5.emplace().write_snoop_width = 0;
  target_only.targets[0].axi5->read_snoop_width = 0;
  const auto narrow = generate(target_only);
  REQUIRE(narrow);
  const auto &narrow_rtl = artifact(narrow.value(), ".v");
  CHECK(port(narrow_rtl, "output wire [1:0] nl_t_ram_awdomain,"));
  CHECK_FALSE(port(narrow_rtl, "nl_t_ram_awsnoop"));
  CHECK_FALSE(port(narrow_rtl, "nl_t_ram_arsnoop"));
  // An axi5 endpoint with only shareable: true has the domain ports.
  const auto domain = generate(parsed(with("axi5", "{shareable: true}")));
  REQUIRE(domain);
  const auto &domain_rtl = artifact(domain.value(), ".v");
  CHECK(port(domain_rtl, "input wire [1:0] nl_i_cpu_ardomain,"));
  CHECK(port(domain_rtl, "output wire [1:0] nl_t_ram_awdomain,"));
  CHECK_FALSE(port(domain_rtl, "snoop"));
}

TEST_CASE("An ACE5-Lite target ID port has at most 31 bits", "[ace5-lite]") {
  using namespace nocloom;
  auto d = parsed(with("ace5_lite"));
  d.targets[0].id_width = 31;
  CHECK(generate(d));
  d.targets[0].id_width = 32;
  CHECK(has(refused(d), "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[0].id_width",
            "ACE5-Lite target ID ports have 0 to 31 bits"));
  d = parsed(with("ace5_lite"));
  d.targets[0].len_width = 9;
  CHECK(has(refused(d), "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[0].len_width",
            "ACE5-Lite target length ports have 4 to 8 bits"));
}

TEST_CASE("ACE5-Lite ports take part in exclusive access", "[ace5-lite]") {
  using namespace nocloom;
  // The ACE5-Lite target has AxLOCK: exclusive: target only asks for owner flags.
  auto d = parsed(with("ace5_lite"));
  d.targets[0].exclusive = ExclusiveAccess::Target;
  auto list = refused(d);
  CHECK(has(list, "NCL_TARGET_EXCLUSIVE", "targets[0].exclusive_owner_flags"));
  CHECK_FALSE(has(list, "NCL_TARGET_EXCLUSIVE", "targets[0].exclusive"));
  d = parsed(with("ace5_lite"));
  d.targets[1].exclusive = ExclusiveAccess::Target;
  CHECK(has(refused(d), "NCL_TARGET_EXCLUSIVE", "targets[1].exclusive",
            "Only AXI5, ACE5-Lite, AXI4, AXI3 and AHB5 targets have exclusive ports"));
  // The read-write ACE5-Lite initiator alone can send exclusive accesses.
  d = parsed(with("ace5_lite"));
  d.targets[0].exclusive = ExclusiveAccess::Network;
  d.initiators[1].access = Access::ReadOnly;
  CHECK(generate(d));
  d.initiators[0].access = Access::ReadOnly;
  CHECK(has(refused(d), "NCL_TARGET_EXCLUSIVE", "targets[0].exclusive",
            "No read-write AXI5, ACE5-Lite, AXI4 or AXI3 initiator"));
}

TEST_CASE("ACE5-Lite constraints and refused coherency properties", "[ace5-lite]") {
  using namespace nocloom;
  const auto base = parsed(with("ace5_lite"));
  const auto edit = [&](bool initiator, const std::function<void(Axi5Properties &)> &change) {
    auto d = base;
    auto &p = (initiator ? d.initiators[0].axi5 : d.targets[0].axi5).emplace();
    change(p);
    return refused(d);
  };
  const std::string source = "initiators[0].axi5.", target = "targets[0].axi5.";
  // IHI 0022 Issue L, B2.1.2 and table B2.4: the ACE5-Lite column.
  CHECK(has(edit(true, [](auto &p) { p.shareable = false; }), "NCL_AXI5_PROPERTIES",
            source + "shareable"));
  CHECK(has(edit(false, [](auto &p) { p.shareable = false; }), "NCL_AXI5_PROPERTIES",
            target + "shareable"));
  CHECK(has(edit(true,
                 [](auto &p) {
                   p.prot = false;
                   p.priv_inst = true;
                 }),
            "NCL_AXI5_PROPERTIES", source + "priv_inst"));
  CHECK(has(edit(false,
                 [](auto &p) {
                   p.prot = false;
                   p.pas_width = 1;
                 }),
            "NCL_AXI5_PROPERTIES", target + "pas_width"));
  // Table B2.2: AxPROT at a Manager interface, AxSNOOP at a Subordinate interface.
  CHECK(has(edit(false, [](auto &p) { p.prot = false; }), "NCL_AXI5_PROPERTIES", target + "prot"));
  CHECK(has(edit(true, [](auto &p) { p.write_snoop_width = 0; }), "NCL_AXI5_PROPERTIES",
            source + "write_snoop_width"));
  CHECK(has(edit(true, [](auto &p) { p.read_snoop_width = 0; }), "NCL_AXI5_PROPERTIES",
            source + "read_snoop_width"));
  {
    auto d = base;
    d.initiators[0].axi5.emplace().prot = false;
    CHECK(generate(d));
  }
  // DVM, write channel CMOs and the optional CMO extensions are refused.
  for (const bool ace : {true, false}) {
    auto start = ace ? base : parsed(with("axi5", "{shareable: true}"));
    const auto refuse = [&](const std::function<void(Axi5Properties &)> &change,
                            const std::string &field, const std::string &property) {
      auto d = start;
      auto &p = d.initiators[0].axi5.emplace(d.initiators[0].axi5.value_or(Axi5Properties{}));
      change(p);
      INFO(field);
      CHECK(has(refused(d), "NCL_AXI5_UNSUPPORTED", source + field, property));
    };
    refuse([](auto &p) { p.dvm = Axi5Dvm::Receiver; }, "dvm", "DVM_Message_Support");
    refuse([](auto &p) { p.coherency_connection = true; }, "coherency_connection",
           "Coherency_Connection_Signals");
    refuse([](auto &p) { p.storage_cmo = true; }, "storage_cmo", "Storage_CMO");
    refuse([](auto &p) { p.cache_line_bytes = 128; }, "cache_line_bytes", "Cache_Line_Size");
  }
  // The axi5 object names both protocols that take it.
  auto other = base;
  other.initiators[1].axi5.emplace();
  CHECK(has(refused(other), "NCL_AXI5_PROPERTIES", "initiators[1].axi5",
            "protocol: axi5 or ace5_lite"));
}

TEST_CASE("Read cache maintenance checks the endpoint configuration", "[ace5-lite][cmo]") {
  using namespace nocloom;
  for (const auto *protocol : {"ace5_lite", "axi5"}) {
    const auto base = parsed(with(protocol, "{cmo_on_read: true}"));
    REQUIRE(generate(base));
    for (const bool source : {true, false}) {
      const std::string path = source ? "initiators[0]." : "targets[0].";
      const auto check = [&](const auto &edit, const std::string &field, const char *fragment) {
        auto d = base;
        auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
        edit(d, p);
        CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", path + field, fragment));
      };
      check([](auto &, auto &p) { p.read_snoop_width = 0; }, "axi5.read_snoop_width", "four-bit");
      check([](auto &, auto &p) { p.cache = false; }, "axi5.cache", "ARCACHE");
      check(
          [source](auto &d, auto &) {
            (source ? d.initiators[0].access : d.targets[0].access) = Access::WriteOnly;
          },
          "axi5.cmo_on_read", "read channel");
      check([source](auto &d,
                     auto &) { (source ? d.initiators[0].len_width : d.targets[0].len_width) = 2; },
            "len_width", "ARLEN");
      for (const auto bytes : {16U, 32U, 128U, 256U, 512U, 1024U, 2048U}) {
        auto d = base;
        (source ? d.initiators[0].axi5 : d.targets[0].axi5)->cache_line_bytes = bytes;
        CHECK(has(refused(d), "NCL_AXI5_UNSUPPORTED", path + "axi5.cache_line_bytes",
                  "other than 64 bytes"));
      }
      {
        auto d = base;
        (source ? d.initiators[0].axi5 : d.targets[0].axi5)->storage_cmo = true;
        CHECK(has(refused(d), "NCL_AXI5_UNSUPPORTED", path + "axi5.storage_cmo"));
      }
    }
  }
  auto d = parsed(with("axi5", "{cmo_on_read: true}"));
  d.targets[0].attributes = TargetAttributes::zero();
  CHECK(has(refused(d), "NCL_TARGET_ATTRIBUTES", "targets[0].attributes", "ARCACHE"));
}

TEST_CASE("Other coherent interface classes are refused", "[ace5-lite]") {
  using namespace nocloom;
  for (const auto *name : {"ace5_lite_dvm", "ace5_lite_acp", "ace5", "ace", "ace_lite"}) {
    INFO(name);
    const auto r = config::parse(std::regex_replace(with("ace5_lite"), std::regex("protocol: apb4"),
                                                    std::string("protocol: ") + name),
                                 "ace5_ports.yaml");
    REQUIRE_FALSE(r);
    CHECK(r.diagnostics().front().code == "NCL_UNSUPPORTED_PROTOCOL");
    CHECK(r.diagnostics().front().message.find("Use ace5_lite") != std::string::npos);
  }
}

TEST_CASE("AxDOMAIN targets keep the memory type of AxCACHE", "[ace5-lite]") {
  using namespace nocloom;
  // A remapped AxCACHE could turn a Shareable request into a Device one (Issue L, table A8.7).
  auto zero = parsed(with("ace5_lite"));
  zero.targets[0].attributes = TargetAttributes::zero();
  CHECK(has(refused(zero), "NCL_TARGET_ATTRIBUTES", "targets[0].attributes", "AxDOMAIN"));
  // Without AxCACHE ports or without AxDOMAIN ports another mapping is allowed.
  auto no_cache = zero;
  no_cache.targets[0].axi5.emplace().cache = false;
  CHECK(generate(no_cache));
  auto plain = parsed(with("axi5"));
  plain.targets[0].attributes = TargetAttributes::zero();
  CHECK(generate(plain));
  // AxSNOOP ports without AxDOMAIN ports: an initiator admits only opcode zero, and a target
  // drives zero.
  const auto snoop = generate(parsed(with("axi5", "{write_snoop_width: 4, read_snoop_width: 4}")));
  REQUIRE(snoop);
  const auto &rtl = artifact(snoop.value(), ".v");
  for (const auto *declaration :
       {"input wire [3:0] nl_i_cpu_awsnoop,", "input wire [3:0] nl_i_cpu_arsnoop,",
        "output wire [3:0] nl_t_ram_awsnoop,", "output wire [3:0] nl_t_ram_arsnoop,"})
    CHECK(port(rtl, declaration));
  CHECK_FALSE(port(rtl, "domain"));
}

TEST_CASE("Initiators with AxDOMAIN or AxSNOOP ports keep several bursts in flight",
          "[ace5-lite]") {
  using namespace nocloom;
  // The destination decode of a tracked burst reads the admitted AxDOMAIN and AxSNOOP pair, and
  // the network's own decode check must see both of its values.
  for (const auto &[protocol, object] : {std::pair{"ace5_lite", "{}"},
                                         {"axi5", "{shareable: true}"},
                                         {"axi5", "{write_snoop_width: 4}"},
                                         {"axi5", "{read_snoop_width: 4}"}}) {
    INFO(protocol << " " << object);
    const auto text = std::regex_replace(with(protocol, object), std::regex("data_width: 32\\}"),
                                         "data_width: 32, max_outstanding: 4}");
    const auto d = parsed(text);
    REQUIRE(d.transport);
    CHECK(d.transport->max_outstanding == 4);
    CHECK(validate(d));
    CHECK(generate(d));
  }
}

TEST_CASE("Write cache maintenance and write-with-CMO configuration and ports",
          "[ace5-lite][cmo]") {
  using namespace nocloom;
  for (const auto &[protocol, object] :
       {std::pair{"ace5_lite", "{cmo_on_write: true, write_plus_cmo: true}"},
        {"axi5", "{write_snoop_width: 4, cmo_on_write: true, write_plus_cmo: true}"}}) {
    const auto base = parsed(with(protocol, object));
    const auto gen = generate(base);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    CHECK(port(rtl, "input wire [1:0] nl_i_cpu_awcmo,"));
    CHECK(port(rtl, "output wire [1:0] nl_t_ram_awcmo,"));
    // Parity check group AWCTLCHK3 is generated with interface_check: all.
    auto chk = base;
    chk.initiators[0].axi5->interface_check = Axi5InterfaceCheck::All;
    chk.targets[0].axi5->interface_check = Axi5InterfaceCheck::All;
    const auto chk_gen = generate(chk);
    REQUIRE(chk_gen);
    const auto &chk_rtl = artifact(chk_gen.value(), ".v");
    CHECK(port(chk_rtl, "nl_i_cpu_awctlchk3"));
    CHECK(port(chk_rtl, "nl_t_ram_awctlchk3"));

    for (const bool source : {true, false}) {
      const std::string path = source ? "initiators[0]." : "targets[0].";
      const auto check = [&](const auto &edit, const std::string &field, const char *fragment) {
        auto d = base;
        auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
        edit(d, p);
        CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + field, fragment));
      };
      check([](auto &, auto &p) { p.cmo_on_write = false; }, "axi5.write_plus_cmo", "cmo_on_write");
      check([](auto &, auto &p) { p.write_snoop_width = 0; }, "axi5.write_snoop_width", "AWSNOOP");
      check([](auto &, auto &p) { p.cache = false; }, "axi5.cache", "AWCACHE");
      check(
          [source](auto &d, auto &) {
            (source ? d.initiators[0].access : d.targets[0].access) = Access::ReadOnly;
          },
          "axi5.cmo_on_write", "write channel");
      check([source](auto &d,
                     auto &) { (source ? d.initiators[0].len_width : d.targets[0].len_width) = 2; },
            "len_width", "AWLEN");
    }
  }
  auto bad_attr = parsed(with("axi5", "{write_snoop_width: 4, cmo_on_write: true}"));
  bad_attr.targets[0].attributes = TargetAttributes::zero();
  CHECK(has(refused(bad_attr), "NCL_TARGET_ATTRIBUTES", "targets[0].attributes", "AWCACHE"));
}

TEST_CASE("Persistent cache maintenance validation, ports, pooled IDs and MTE",
          "[ace5-lite][cmo]") {
  using namespace nocloom;
  // persist_cmo without cmo_on_write or cmo_on_read gives NCL_ACE5_LITE_OPCODES.
  {
    auto d = parsed(with("ace5_lite", "{persist_cmo: true}"));
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "initiators[0].axi5.persist_cmo"));
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "targets[0].axi5.persist_cmo"));
  }
  // Write persist_cmo adds BCOMP and BPERSIST on single, multi, pooled-ID and MTE designs,
  // and rejects explicit or automatic folded target IDs.
  {
    const auto folded_auto = parsed(with("ace5_lite", "{cmo_on_write: true, write_plus_cmo: true, "
                                                      "persist_cmo: true}"));
    // Default 4-bit target ID with two initiators resolves to folded and is refused.
    CHECK(has(refused(folded_auto), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
    auto d = folded_auto;
    d.targets[0].id_width = 5;
    const auto gen = generate(d);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    CHECK(port(rtl, "output wire nl_i_cpu_bcomp,"));
    CHECK(port(rtl, "output wire nl_i_cpu_bpersist,"));
    CHECK(port(rtl, "input wire nl_t_ram_bcomp,"));
    CHECK(port(rtl, "input wire nl_t_ram_bpersist,"));
    // Explicit id_policy: folded is refused.
    {
      auto folded = d;
      folded.targets[0].id_policy = TargetIdPolicy::Folded;
      CHECK(has(refused(folded), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
    }
    // Automatic resolving to folded with multiple outstanding is also refused.
    {
      auto narrow = d;
      narrow.transport->max_outstanding = 4;
      narrow.targets[0].max_outstanding = 4;
      narrow.targets[0].id_width = 2;
      CHECK(has(refused(narrow), "NCL_TARGET_ID_POLICY", "targets[0].id_policy"));
    }
    // Multi-outstanding with pooled target IDs.
    auto pooled = d;
    pooled.transport->max_outstanding = 4;
    pooled.targets[0].max_outstanding = 4;
    pooled.targets[0].id_policy = TargetIdPolicy::Pooled;
    pooled.targets[0].id_width = 2;
    CHECK(generate(pooled));
    // Combined with MTE standard (data_width >= 64 on both endpoints).
    auto both = d;
    both.targets[0].data_width = 64;
    both.targets[0].max_outstanding = 4;
    both.initiators[0].axi5->mte = Axi5Tagging::Standard;
    both.targets[0].axi5->mte = Axi5Tagging::Standard;
    both.transport->max_outstanding = 4;
    const auto mte_gen = generate(both);
    REQUIRE(mte_gen);
    const auto &mte_rtl = artifact(mte_gen.value(), ".v");
    CHECK(port(mte_rtl, "output wire nl_i_cpu_bcomp,"));
    CHECK(port(mte_rtl, "output wire nl_i_cpu_bpersist,"));
    CHECK(port(mte_rtl, "output wire [1:0] nl_i_cpu_btagmatch,"));
  }
  // Read persist_cmo needs no BCOMP or BPERSIST ports.
  {
    auto d = parsed(with("ace5_lite", "{cmo_on_read: true, persist_cmo: true}"));
    d.targets[0].id_width = 5;
    const auto gen = generate(d);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    CHECK_FALSE(port(rtl, "bcomp"));
    CHECK_FALSE(port(rtl, "bpersist"));
  }
}

TEST_CASE("Cache stash configuration, ports, parity and target ID policy", "[ace5-lite][stash]") {
  using namespace nocloom;
  for (const auto &[protocol, object] :
       {std::pair{"ace5_lite", "{cache_stash: full, stash_nid: true, stash_lpid: true}"},
        {"axi5", "{shareable: true, write_snoop_width: 4, cache_stash: full, stash_nid: true, "
                 "stash_lpid: true}"}}) {
    auto base = parsed(with(protocol, object));
    base.targets[0].id_width = 5;
    const auto gen = generate(base);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    for (const auto *decl :
         {"input wire [10:0] nl_i_cpu_awstashnid,", "input wire nl_i_cpu_awstashniden,",
          "input wire [4:0] nl_i_cpu_awstashlpid,", "input wire nl_i_cpu_awstashlpiden,",
          "output wire [10:0] nl_t_ram_awstashnid,", "output wire nl_t_ram_awstashniden,",
          "output wire [4:0] nl_t_ram_awstashlpid,", "output wire nl_t_ram_awstashlpiden,"})
      CHECK(port(rtl, decl));
    auto chk = base;
    chk.initiators[0].axi5->interface_check = Axi5InterfaceCheck::All;
    chk.targets[0].axi5->interface_check = Axi5InterfaceCheck::All;
    const auto chk_gen = generate(chk);
    REQUIRE(chk_gen);
    const auto &chk_rtl = artifact(chk_gen.value(), ".v");
    for (const auto *decl : {"nl_i_cpu_awstashnidchk", "nl_i_cpu_awstashlpidchk",
                             "nl_t_ram_awstashnidchk", "nl_t_ram_awstashlpidchk"})
      CHECK(port(chk_rtl, decl));
  }
  // cache_stash: basic adds no stash target ID ports.
  {
    auto d = parsed(with("ace5_lite", "{cache_stash: basic}"));
    d.targets[0].id_width = 5;
    const auto gen = generate(d);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    CHECK_FALSE(port(rtl, "awstashnid"));
    CHECK_FALSE(port(rtl, "awstashlpid"));
  }
  // Validation rules (NCL_ACE5_LITE_OPCODES).
  auto full = parsed(with("axi5", "{shareable: true, write_snoop_width: 4, "
                                  "cache_stash: full, stash_nid: true, stash_lpid: true}"));
  full.targets[0].id_width = 5;
  for (const bool source : {true, false}) {
    const std::string path = source ? "initiators[0]." : "targets[0].";
    const auto check = [&](const auto &edit, const std::string &field, const char *fragment) {
      auto d = full;
      auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
      edit(d, p);
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + field, fragment));
    };
    check([](auto &, auto &p) { p.cache_stash = Axi5CacheStash::Basic; }, "axi5.stash_nid", "full");
    check(
        [](auto &, auto &p) {
          p.stash_nid = false;
          p.cache_stash = Axi5CacheStash::Basic;
        },
        "axi5.stash_lpid", "full");
    check([](auto &, auto &p) { p.shareable = false; }, "axi5.shareable", "shareable");
    check([](auto &, auto &p) { p.write_snoop_width = 0; }, "axi5.write_snoop_width", "AWSNOOP");
    check([](auto &, auto &p) { p.cache = false; }, "axi5.cache", "AWCACHE");
    check(
        [source](auto &d, auto &) {
          (source ? d.initiators[0].access : d.targets[0].access) = Access::ReadOnly;
        },
        "axi5.cache_stash", "write channel");
    check([source](auto &d,
                   auto &) { (source ? d.initiators[0].len_width : d.targets[0].len_width) = 2; },
          "len_width", "AWLEN");
  }
  // Targets with cache_stash reject folded IDs (both explicit and automatic resolving to folded).
  for (const auto mode : {Axi5CacheStash::Basic, Axi5CacheStash::Full}) {
    auto d = parsed(with("ace5_lite", mode == Axi5CacheStash::Basic ? "{cache_stash: basic}"
                                                                    : "{cache_stash: full}"));
    d.targets[0].id_width = 2;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
    d.targets[0].id_policy = TargetIdPolicy::Automatic;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
    d.targets[0].id_policy = TargetIdPolicy::Pooled;
    d.targets[0].max_outstanding = 4;
    CHECK(generate(d));
  }
}

TEST_CASE("Prefetch, WriteZero and InvalidateHint configuration, ports and ID policy",
          "[ace5-lite]") {
  using namespace nocloom;
  for (const auto &[protocol, object] :
       {std::pair{"ace5_lite", "{write_snoop_width: 5, prefetch: true, write_zero: true, "
                               "invalidate_hint: true, unique_id: true}"},
        {"axi5", "{write_snoop_width: 5, prefetch: true, write_zero: true, "
                 "invalidate_hint: true, unique_id: true}"}}) {
    auto d = parsed(with(protocol, object));
    d.targets[0].id_width = 5;
    const auto gen = generate(d);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    for (const auto *decl :
         {"input wire [4:0] nl_i_cpu_awsnoop,", "output wire [4:0] nl_t_ram_awsnoop,",
          "output wire [2:0] nl_i_cpu_rresp,", "input wire [2:0] nl_t_ram_rresp,",
          "output wire nl_t_ram_awidunq,"})
      CHECK(port(rtl, decl));
  }
  // Validation rules (NCL_ACE5_LITE_OPCODES).
  auto base = parsed(with("axi5", "{write_snoop_width: 5, prefetch: true, write_zero: true, "
                                  "invalidate_hint: true}"));
  base.targets[0].id_width = 5;
  for (const bool source : {true, false}) {
    const std::string path = source ? "initiators[0]." : "targets[0].";
    const auto check = [&](const auto &edit, const std::string &field, const char *fragment) {
      auto d = base;
      auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
      edit(d, p);
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + field, fragment));
    };
    check([](auto &, auto &p) { p.write_snoop_width = 4; }, "axi5.write_snoop_width",
          "write_snoop_width: 5");
    check(
        [](auto &, auto &p) {
          p.invalidate_hint = false;
          p.write_snoop_width = 0;
        },
        "axi5.write_snoop_width", "AWSNOOP");
    check([](auto &, auto &p) { p.cache = false; }, "axi5.cache", "AWCACHE");
    check(
        [source](auto &d, auto &) {
          (source ? d.initiators[0].access : d.targets[0].access) = Access::ReadOnly;
        },
        "axi5.prefetch", "write channel");
    check([source](auto &d,
                   auto &) { (source ? d.initiators[0].len_width : d.targets[0].len_width) = 2; },
          "len_width", "AWLEN");
  }
  // WriteZero places no AWCACHE requirement (Issue L A11.1): cache: false is accepted.
  {
    auto d = parsed(with("axi5", "{write_snoop_width: 4, write_zero: true, cache: false}"));
    d.targets[0].id_width = 5;
    d.targets[0].attributes = TargetAttributes::zero();
    CHECK(generate(d));
  }
  // Non-AMBA write_cache on a target without AxDOMAIN is refused when AWCACHE is present.
  {
    auto bad_attr = parsed(with("axi5", "{write_snoop_width: 4, write_zero: true}"));
    bad_attr.targets[0].id_width = 5;
    bad_attr.targets[0].attributes = TargetAttributes::zero();
    CHECK(has(refused(bad_attr), "NCL_TARGET_ATTRIBUTES", "targets[0].attributes", "AWCACHE"));
  }
  // Folded IDs are rejected on targets with prefetch, write_zero or invalidate_hint.
  for (const auto *obj : {"{prefetch: true}", "{write_zero: true}",
                          "{write_snoop_width: 5, invalidate_hint: true}"}) {
    auto d = parsed(with("ace5_lite", obj));
    d.targets[0].id_width = 2;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
    d.targets[0].id_policy = TargetIdPolicy::Automatic;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
  }
  // Atomic transactions combined with 3-bit ACE5-Lite responses (prefetch) give
  // NCL_AXI5_ATOMIC_RESPONSES on each atomic endpoint.
  {
    auto d = parsed(with("ace5_lite", "{prefetch: true}"));
    d.targets[0].id_width = 5;
    d.initiators[0].axi5->atomic = true;
    d.targets[0].atomic = AtomicAccess::Target;
    const auto diags = refused(d);
    CHECK(has(diags, "NCL_AXI5_ATOMIC_RESPONSES", "initiators[0].axi5.atomic", "cpu"));
    CHECK(has(diags, "NCL_AXI5_ATOMIC_RESPONSES", "targets[0].atomic", "ram"));
  }
  // WriteZero initiator reaching non-write_zero targets (ACE5-Lite, APB4, 1024-bit) generates.
  {
    auto d = parsed(with("ace5_lite", "{}"));
    d.initiators[0].axi5.emplace().write_zero = true;
    d.initiators[0].data_width = 1024;
    CHECK(generate(d));
  }
}

TEST_CASE("WriteNoSnoopFull and deallocating reads configuration and validation", "[ace5-lite]") {
  using namespace nocloom;
  for (const auto &[protocol, object] :
       {std::pair{"ace5_lite", "{write_no_snoop_full: true, deallocation: true}"},
        {"axi5", "{shareable: true, write_snoop_width: 4, read_snoop_width: 4, "
                 "write_no_snoop_full: true, deallocation: true}"}}) {
    const auto d = parsed(with(protocol, object));
    CHECK(generate(d));
  }
  auto base = parsed(with("axi5", "{shareable: true, write_snoop_width: 4, read_snoop_width: 4, "
                                  "write_no_snoop_full: true, deallocation: true}"));
  for (const bool source : {true, false}) {
    const std::string path = source ? "initiators[0]." : "targets[0].";
    const auto check = [&](const auto &edit, const std::string &field, const char *fragment) {
      auto d = base;
      auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
      edit(d, p);
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + field, fragment));
    };
    check([](auto &, auto &p) { p.shareable = false; }, "axi5.shareable", "deallocation");
    check([](auto &, auto &p) { p.read_snoop_width = 0; }, "axi5.read_snoop_width", "ARSNOOP");
    check([](auto &, auto &p) { p.write_snoop_width = 0; }, "axi5.write_snoop_width", "AWSNOOP");
    check([](auto &, auto &p) { p.cache = false; }, "axi5.cache", "ARCACHE");
    check(
        [source](auto &d, auto &) {
          (source ? d.initiators[0].access : d.targets[0].access) = Access::WriteOnly;
        },
        "axi5.deallocation", "read channel");
    check(
        [source](auto &d, auto &) {
          (source ? d.initiators[0].access : d.targets[0].access) = Access::ReadOnly;
        },
        "axi5.write_no_snoop_full", "write channel");
    check([source](auto &d,
                   auto &) { (source ? d.initiators[0].len_width : d.targets[0].len_width) = 2; },
          "len_width", "AWLEN");
  }
}

TEST_CASE("WriteDeferrable configuration, 3-bit BRESP, ID policy and pair cut", "[ace5-lite]") {
  using namespace nocloom;
  for (const auto &[protocol, object] :
       {std::pair{"ace5_lite", "{write_snoop_width: 5, write_deferrable: true, unique_id: true}"},
        {"axi5", "{write_snoop_width: 5, write_deferrable: true, unique_id: true}"}}) {
    auto d = parsed(with(protocol, object));
    d.targets[0].id_width = 5;
    d.transport->max_outstanding = 4;
    d.targets[0].max_outstanding = 4;
    const auto gen = generate(d);
    REQUIRE(gen);
    const auto &rtl = artifact(gen.value(), ".v");
    for (const auto *decl :
         {"input wire [4:0] nl_i_cpu_awsnoop,", "output wire [4:0] nl_t_ram_awsnoop,",
          "output wire [2:0] nl_i_cpu_bresp,", "input wire [2:0] nl_t_ram_bresp,",
          "output wire nl_t_ram_awidunq,"})
      CHECK(port(rtl, decl));
    // Pair packet cut below 64B stays valid (answers UNSUPPORTED locally).
    auto cut = d;
    cut.transport->packet_limits.push_back(PacketLimit{"cpu", "ram", 32, std::nullopt});
    CHECK(generate(cut));
  }
  auto base = parsed(with("axi5", "{write_snoop_width: 5, write_deferrable: true}"));
  base.targets[0].id_width = 5;
  for (const bool source : {true, false}) {
    const std::string path = source ? "initiators[0]." : "targets[0].";
    const auto check = [&](const auto &edit, const std::string &field, const char *fragment) {
      auto d = base;
      auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
      edit(d, p);
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + field, fragment));
    };
    check([](auto &, auto &p) { p.write_snoop_width = 4; }, "axi5.write_snoop_width",
          "write_snoop_width: 5");
    check(
        [source](auto &d, auto &) {
          (source ? d.initiators[0].access : d.targets[0].access) = Access::ReadOnly;
        },
        "axi5.write_deferrable", "write channel");
    check([source](auto &d,
                   auto &) { (source ? d.initiators[0].len_width : d.targets[0].len_width) = 2; },
          "len_width", "AWLEN");
  }
  // Folded IDs are rejected on targets with write_deferrable.
  {
    auto d = parsed(with("ace5_lite", "{write_snoop_width: 5, write_deferrable: true}"));
    d.targets[0].id_width = 2;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
    d.targets[0].id_policy = TargetIdPolicy::Automatic;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
  }
  // Atomic transactions combined with write_deferrable give NCL_AXI5_ATOMIC_RESPONSES.
  {
    auto d = parsed(with("ace5_lite", "{write_snoop_width: 5, write_deferrable: true}"));
    d.targets[0].id_width = 5;
    d.initiators[0].axi5->atomic = true;
    d.targets[0].atomic = AtomicAccess::Target;
    const auto diags = refused(d);
    CHECK(has(diags, "NCL_AXI5_ATOMIC_RESPONSES", "initiators[0].axi5.atomic", "cpu"));
    CHECK(has(diags, "NCL_AXI5_ATOMIC_RESPONSES", "targets[0].atomic", "ram"));
  }
}

TEST_CASE("StashTranslation and UnstashTranslation validation, routing and ID policy",
          "[ace5-lite][untranslated]") {
  using namespace nocloom;
  const std::string tr_yaml = R"(schema_version: 10
name: ace5_tr_stash
address_width: 32
clock_gating: false
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
initiators:
  - {name: cpu, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 32,
     id_width: 3, len_width: 8, translation_target: mmu,
     axi5: {write_snoop_width: 5, untranslated: v3, sid_width: 8, cache_stash: full,
            stash_nid: true, unstash_translation: true}}
targets:
  - {name: mmu, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 32,
     id_width: 5, len_width: 8, attributes: amba,
     axi5: {write_snoop_width: 5, untranslated: v3, sid_width: 8, cache_stash: full,
            unstash_translation: true, unique_id: true},
     mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: ram, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 32,
     id_width: 5, len_width: 8, attributes: amba, mappings: [{base: '0x10000', size: '0x10000'}]}
transport: {data_width: 64, max_outstanding: 4}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto base = parsed(tr_yaml);
  const auto gen = generate(base);
  REQUIRE(gen);
  const auto &rtl = artifact(gen.value(), ".v");
  CHECK(port(rtl, "input wire [4:0] nl_i_cpu_awsnoop,"));
  CHECK(port(rtl, "output wire [4:0] nl_t_mmu_awsnoop,"));
  CHECK(port(rtl, "output wire nl_t_mmu_awidunq,"));

  // unstash_translation without untranslated, without write_snoop_width: 5, or on ReadOnly ->
  // NCL_ACE5_LITE_OPCODES.
  for (const bool source : {true, false}) {
    const std::string path = source ? "initiators[0]." : "targets[0].";
    {
      auto d = base;
      auto &p = *(source ? d.initiators[0].axi5 : d.targets[0].axi5);
      p.untranslated = Axi5Untranslated::None;
      p.sid_width = 0;
      if (source)
        d.initiators[0].translation_target.reset();
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + "axi5.untranslated", "untranslated"));
    }
    {
      auto d = base;
      (source ? d.initiators[0].axi5 : d.targets[0].axi5)->write_snoop_width = 4;
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + "axi5.write_snoop_width",
                "write_snoop_width: 5"));
    }
    {
      auto d = base;
      (source ? d.initiators[0].access : d.targets[0].access) = Access::ReadOnly;
      CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", path + "axi5.unstash_translation",
                "write channel"));
    }
  }
  // Folded target IDs on an unstash_translation target give NCL_TARGET_ID_POLICY.
  {
    auto d = base;
    d.targets[0].axi5->cache_stash = Axi5CacheStash::None;
    d.targets[0].id_width = 2;
    d.targets[0].id_policy = TargetIdPolicy::Folded;
    CHECK(has(refused(d), "NCL_TARGET_ID_POLICY", "targets[0].id_policy", "folded"));
  }
}

TEST_CASE("All ACE5-Lite opcode properties parse from YAML and validate together",
          "[ace5-lite][validation]") {
  using namespace nocloom;
  const std::string all_yaml = R"(schema_version: 10
name: ace5_all_opcodes
address_width: 32
clock_gating: false
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
initiators:
  - {name: cpu, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 32,
     id_width: 3, len_width: 8, translation_target: mmu,
     axi5: {write_snoop_width: 5, read_snoop_width: 4, cmo_on_read: true, cmo_on_write: true,
            write_plus_cmo: true, persist_cmo: true, cache_stash: full, stash_nid: true,
            stash_lpid: true, prefetch: true, write_zero: true, write_no_snoop_full: true,
            invalidate_hint: true, deallocation: true, write_deferrable: true,
            unstash_translation: true, shareable_cache: true, untranslated: v3, sid_width: 8,
            unique_id: true, interface_check: all}}
targets:
  - {name: mmu, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 32,
     id_width: 5, len_width: 8, attributes: amba,
     axi5: {write_snoop_width: 5, read_snoop_width: 4, cmo_on_read: true, cmo_on_write: true,
            write_plus_cmo: true, persist_cmo: true, cache_stash: full, stash_nid: true,
            stash_lpid: true, prefetch: true, write_zero: true, write_no_snoop_full: true,
            invalidate_hint: true, deallocation: true, write_deferrable: true,
            unstash_translation: true, shareable_cache: true, untranslated: v3, sid_width: 8,
            unique_id: true, interface_check: all},
     mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: ram, clock_domain: main, protocol: ace5_lite, data_width: 64, address_width: 32,
     id_width: 5, len_width: 8, attributes: amba, mappings: [{base: '0x10000', size: '0x10000'}]}
transport: {data_width: 64, max_outstanding: 4}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto base = parsed(all_yaml);
  GenerationOptions opts;
  opts.ipxact = true;
  const auto gen = generate(base, opts);
  REQUIRE(gen);
  const auto &rtl = artifact(gen.value(), ".v");
  for (const auto *decl :
       {"input wire [4:0] nl_i_cpu_awsnoop,", "input wire [1:0] nl_i_cpu_awcmo,",
        "input wire [10:0] nl_i_cpu_awstashnid,", "input wire [4:0] nl_i_cpu_awstashlpid,",
        "output wire [2:0] nl_i_cpu_bresp,", "output wire [2:0] nl_i_cpu_rresp,",
        "output wire nl_i_cpu_bcomp,", "output wire nl_i_cpu_bpersist,", "nl_i_cpu_awctlchk3",
        "nl_i_cpu_awstashnidchk", "nl_i_cpu_awstashlpidchk", "nl_t_mmu_awctlchk3",
        "nl_t_mmu_awstashnidchk", "nl_t_mmu_awstashlpidchk"})
    CHECK(port(rtl, decl));

  // storage_cmo on ace5_lite emits BOTH NCL_AXI5_PROPERTIES (ACE5-Lite table B2.4) and
  // NCL_AXI5_UNSUPPORTED; on axi5 it emits NCL_AXI5_UNSUPPORTED only.
  {
    auto d = parsed(with("ace5_lite", "{storage_cmo: true}"));
    const auto diags = refused(d);
    CHECK(has(diags, "NCL_AXI5_PROPERTIES", "initiators[0].axi5.storage_cmo", "Storage_CMO"));
    CHECK(has(diags, "NCL_AXI5_UNSUPPORTED", "initiators[0].axi5.storage_cmo", "Storage_CMO"));
  }
  {
    auto d = parsed(with("axi5", "{storage_cmo: true}"));
    const auto diags = refused(d);
    CHECK_FALSE(has(diags, "NCL_AXI5_PROPERTIES", "initiators[0].axi5.storage_cmo"));
    CHECK(has(diags, "NCL_AXI5_UNSUPPORTED", "initiators[0].axi5.storage_cmo", "Storage_CMO"));
  }
  // Out-of-range C++ cache_stash enum gives NCL_AXI5_PROPERTIES.
  {
    auto d = parsed(with("ace5_lite", "{}"));
    d.initiators[0].axi5.emplace().cache_stash = static_cast<Axi5CacheStash>(9);
    CHECK(has(refused(d), "NCL_AXI5_PROPERTIES", "initiators[0].axi5.cache_stash"));
  }
}

TEST_CASE("Shareable_Cache_Support validation and 3-bit RRESP generation",
          "[ace5-lite][shareable-cache]") {
  using namespace nocloom;
  const std::string sc_yaml = R"(schema_version: 10
name: ace5_sc
address_width: 32
clock_gating: false
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n}]
initiators:
  - {name: cpu, clock_domain: main, protocol: ace5_lite, data_width: 64, id_width: 3, len_width: 8,
     axi5: {shareable_cache: true}}
targets:
  - {name: l3, clock_domain: main, protocol: ace5_lite, data_width: 64, id_width: 5, len_width: 8,
     attributes: amba, axi5: {shareable_cache: true}, mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: ram, clock_domain: main, protocol: ace5_lite, data_width: 64, id_width: 5, len_width: 8,
     attributes: amba, mappings: [{base: '0x10000', size: '0x10000'}]}
transport: {data_width: 64}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto base = parsed(sc_yaml);
  const auto gen = generate(base);
  REQUIRE(gen);
  const auto &rtl = artifact(gen.value(), ".v");
  CHECK(port(rtl, "output wire [2:0] nl_i_cpu_rresp,"));
  CHECK(port(rtl, "input wire [2:0] nl_t_l3_rresp,"));
  CHECK(port(rtl, "input wire [1:0] nl_t_ram_rresp,"));

  // Rejected without shareable, ARSNOOP, AWSNOOP, AxCACHE, read channel or write channel.
  {
    auto d =
        parsed(with("axi5", "{shareable_cache: true, read_snoop_width: 4, write_snoop_width: 4}"));
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "initiators[0].axi5.shareable"));
  }
  {
    auto d = base;
    d.targets[0].axi5->read_snoop_width = 0;
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "targets[0].axi5.read_snoop_width"));
  }
  {
    auto d = base;
    d.targets[0].axi5->write_snoop_width = 0;
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "targets[0].axi5.write_snoop_width"));
  }
  {
    auto d = base;
    d.targets[0].axi5->cache = false;
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "targets[0].axi5.cache"));
  }
  {
    auto d = base;
    d.targets[0].access = Access::ReadOnly;
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "targets[0].axi5.shareable_cache"));
  }
  {
    auto d = base;
    d.targets[0].access = Access::WriteOnly;
    CHECK(has(refused(d), "NCL_ACE5_LITE_OPCODES", "targets[0].axi5.shareable_cache"));
  }
  // Atomic transactions combined with shareable_cache give NCL_AXI5_ATOMIC_RESPONSES.
  {
    auto d = base;
    d.initiators[0].axi5->atomic = true;
    d.targets[0].atomic = AtomicAccess::Target;
    const auto diags = refused(d);
    CHECK(has(diags, "NCL_AXI5_ATOMIC_RESPONSES", "initiators[0].axi5.atomic", "cpu"));
    CHECK(has(diags, "NCL_AXI5_ATOMIC_RESPONSES", "targets[0].atomic", "l3"));
  }
}
