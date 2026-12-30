# Case registrations of the unified verification environment.
# Each RTL family has legal traffic and designated fault cases.

set(NLV_RUN ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/nlverif/run.py)
set(NLV_CASES ${CMAKE_CURRENT_SOURCE_DIR}/cases)
set(NLV_FIXTURE --fixture $<TARGET_FILE:nocloom_verif_fixture>)

nocloom_verif_case(NAME verif_read_packet_admission LAYER negative TIER focused TIMEOUT 45
  FEATURES axi4 MEMORY_MB 1024
  CONTRACTS AXI.OUTSTANDING.REACH
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_packet_admission.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_read_packet_admission APPEND PROPERTY LABELS edit)

nocloom_verif_case(NAME verif_subpage_destinations LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 decode MEMORY_MB 1024
  CONTRACTS AXI.ERR.UNMAPPED_DECERR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/subpage_destinations.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_subpage_destinations APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME verif_cdc_shaper LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 qos cdc MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/cdc_shaper.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_cdc_shaper APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME verif_axi4_timeout_write_drain LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 timeout MEMORY_MB 1024 CONTRACTS AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_timeout_write_drain.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_axi4_timeout_write_drain APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME verif_axi4_timeout_merged_write LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 width timeout MEMORY_MB 1024 CONTRACTS AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_timeout_merged_write.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_axi4_timeout_merged_write APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME verif_axi3_shared_wrap_read LAYER negative TIER focused TIMEOUT 300
  FEATURES axi3 axi4 width timeout MEMORY_MB 1024 CONTRACTS AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi3_shared_wrap_read.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_axi3_shared_wrap_read APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME verif_axi4_mixed_wrap_read LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 width MEMORY_MB 1024 CONTRACTS AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_mixed_wrap_read.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_axi4_mixed_wrap_read APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME verif_read_block_error LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 ahb width MEMORY_MB 1024 CONTRACTS AXI.ERR.READ_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_block_error.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_read_block_error APPEND PROPERTY LABELS ci)
nocloom_verif_case(NAME verif_read_block_error_split LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 ahb width ci MEMORY_MB 1024 CONTRACTS AXI.ERR.READ_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_block_error.py --param split=1
    --cli $<TARGET_FILE:nocloom_cli> --negative)

nocloom_verif_case(NAME verif_axi4_timeout_wrap_read LAYER negative TIER focused TIMEOUT 300
  FEATURES axi4 timeout MEMORY_MB 1024 CONTRACTS AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_timeout_wrap_read.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_axi4_timeout_wrap_read APPEND PROPERTY LABELS ci)

nocloom_verif_case(NAME retirement_formal LAYER formal TIER formal TIMEOUT 3600
  TIMEOUT_REASON "Replay and cancellation models include completion covers and fault checks"
  FEATURES axi4 ahb MEMORY_MB 4096
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/retirement_formal.py ${NLV_FIXTURE})

# These checks parse the registry and read many source files. Their timeout
# bounds a hang and leaves time for process startup under load.
nocloom_verif_case(NAME verif_selftest LAYER unit TIER quick TIMEOUT 600 FEATURES verif
  MEMORY_MB 256
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/selftest.py ${NLV_FIXTURE})
nocloom_verif_case(NAME verif_registry LAYER structure TIER quick TIMEOUT 600 FEATURES verif
  MEMORY_MB 256
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/registry.py
    --registry ${CMAKE_BINARY_DIR}/tests/verif-registry.json --source ${CMAKE_CURRENT_SOURCE_DIR})
# Every online monitor rule fires on a stub that breaks it, and stays silent
# on the stub's legal mode (registry_contracts evidence).
nocloom_verif_case(NAME verif_rulecheck LAYER unit TIER focused TIMEOUT 300 FEATURES verif
  MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/rulecheck.py
    --stub ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_rule_stub.v)

# AXI4-Lite target: the negative case runs the baseline first, then every
# designated fault; the same target with a report-only timer runs the
# exclusive writes after expiry with its own fault.
nocloom_verif_case(NAME verif_lite_target_32_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4_lite timeout exclusive MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.LITE.WORD_ACCESS AXI.TIMEOUT.EXACT AXI.EXCL.MONITOR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/lite_target.py ${NLV_FIXTURE} --negative)

# Wide source -> fixed-width cutter -> 32-bit target, per source width. The
# 128-bit width also runs alone; every negative case runs the baseline first.
nocloom_verif_case(NAME verif_axi4_width_cut_128_32 LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 width MEMORY_MB 2048
  CONTRACTS AXI.WIDTH.DOWNSIZE.PIECES AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY AXI.RESET.CANCEL
    AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_width_cut.py ${NLV_FIXTURE})
foreach(bits IN ITEMS 64 128 256 512 1024)
  nocloom_verif_case(NAME verif_axi4_width_cut_${bits}_32_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES axi4 width MEMORY_MB 3072
    CONTRACTS AXI.WIDTH.DOWNSIZE.PIECES AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_width_cut.py --param data_bits=${bits}
      ${NLV_FIXTURE} --negative)
endforeach()
# Pair limits below an initiator's largest WRAP hold at the target.
nocloom_verif_case(NAME verif_packet_caps_wrap LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 width ci MEMORY_MB 1024 CONTRACTS AXI.WIDTH.ENDPOINT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/packet_caps_wrap.py --cli $<TARGET_FILE:nocloom_cli>)
# Reads across mapping edges of a page at targets with read interleave blocks.
nocloom_verif_case(NAME verif_read_block_edges LAYER rtl TIER focused TIMEOUT 300 PROCESSORS 4
  FEATURES axi4 outstanding ci MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_block_edges.py --cli $<TARGET_FILE:nocloom_cli>
    --jobs 4)
# Refused FIXED reads beside decode errors, for narrower targets of each protocol.
nocloom_verif_case(NAME verif_refused_fixed_reads LAYER rtl TIER focused TIMEOUT 300 PROCESSORS 4
  FEATURES axi4 axi3 axi4_lite apb ahb tilelink wishbone width ci
  MEMORY_MB 2048 CONTRACTS AXI.WIDTH.ENDPOINT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/refused_fixed_reads.py --cli $<TARGET_FILE:nocloom_cli>
    --jobs 4)
# Bursts from a wide target into a narrower one of the same page.
nocloom_verif_case(NAME verif_packet_window_width LAYER rtl TIER focused TIMEOUT 300 PROCESSORS 4
  FEATURES axi4 apb width outstanding ci
  MEMORY_MB 2048 CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/packet_window_width.py --cli $<TARGET_FILE:nocloom_cli>
    --jobs 4)

nocloom_verif_case(NAME verif_qos_outstanding LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 qos arbiter MEMORY_MB 2048
  CONTRACTS AXI.QOS.LEVEL AXI.OUTSTANDING.REACH AXI.ROUTE.LOCAL_OFFSET AXI.MERGE.SEVERITY
    AXI.RESET.CANCEL AXI.ERR.READ_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/qos_outstanding.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE})
nocloom_verif_case(NAME verif_qos_outstanding_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 qos arbiter MEMORY_MB 2048
  CONTRACTS AXI.QOS.LEVEL AXI.OUTSTANDING.REACH AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/qos_outstanding.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE} --negative)

# Liveness premises of shared read and write routes: the baseline keeps the
# endpoint premises; each scenario fault breaks one through the stimulus
# (same RTL) and must hang with the premise named (LIVE.E1..E3).
nocloom_verif_case(NAME verif_rw_merge_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 apb4 liveness MEMORY_MB 1024
  CONTRACTS AXI.LIVE.PREMISES APB.TARGET.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_merge.py --cli $<TARGET_FILE:nocloom_cli> --negative)

# The same network with separate paths, two burst entries per AXI4 target
# and four per source. The AXI4 E2 scenario, E1 and E3 traffic,
# and both loops complete. The APB4 E2 scenario still tests the serial target.
nocloom_verif_case(NAME verif_rw_merge_separate_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 apb4 liveness MEMORY_MB 1024
  CONTRACTS AXI.LIVE.PREMISES APB.TARGET.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_merge.py --param paths=separate
    --cli $<TARGET_FILE:nocloom_cli> --negative)
nocloom_verif_case(NAME verif_rw_merge_mixed_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 apb4 liveness ci MEMORY_MB 1024
  CONTRACTS AXI.LIVE.PREMISES APB.TARGET.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_merge.py --param paths=mixed
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# A read beside a longer write to the same target: no slower than alone with
# separate read and write paths, slower with shared paths.
nocloom_verif_case(NAME verif_rw_latency LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 MEMORY_MB 1024 CONTRACTS AXI.PATHS.SEPARATE AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_latency.py --cli $<TARGET_FILE:nocloom_cli>)
# Network exclusive access at a one-entry target with shared, separate and
# mixed paths: each exclusive write follows the R of its own exclusive read.
nocloom_verif_case(NAME verif_rw_exclusive LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 exclusive ci MEMORY_MB 1024 CONTRACTS AXI.PATHS.SEPARATE AXI.EXCL.MONITOR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_exclusive.py --cli $<TARGET_FILE:nocloom_cli>)
# Decode misses beside writes whose head the AXI4 target took in part, the
# AxID order of misses, turns for the last entry with reads pressing, and a
# miss that holds back the other path while it waits.
nocloom_verif_case(NAME verif_rw_entries LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 MEMORY_MB 1024 CONTRACTS AXI.PATHS.SEPARATE AXI.ERR.UNMAPPED_DECERR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_entries.py --cli $<TARGET_FILE:nocloom_cli>)
# A stream of decode misses beside a request of the other direction: the paths take turns at
# the default target, so the request completes within a bound.
nocloom_verif_case(NAME verif_rw_miss_turns LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 ci MEMORY_MB 1024 CONTRACTS AXI.PATHS.SEPARATE AXI.ERR.UNMAPPED_DECERR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rw_miss_turns.py --cli $<TARGET_FILE:nocloom_cli>)

# Existing traffic again with separate read and write paths (--read-write
# separate): mixed protocols and clocks, exclusive access and target timeouts,
# AXI3, width conversion with several bursts in flight, AXI4-Lite in flight,
# and resets during clock domain crossings. The timeout cases (as every
# target_timeouts case) and the clocked graph case run at release, the others in
# the CI selection.
set(rw_separate_release verif_target_timeouts_separate_exclusive
  verif_target_timeouts_separate_clocked verif_graph_clocked_separate_ratios_inflight)
set(rw_separate_cases
  "soc_mixed|examples axi4 ahb apb cdc width|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.DOWNSIZE.PIECES APB.TARGET.ACCESS AXI.CDC.CROSSING|"
  "target_timeouts|timeout apb ahb axi4_lite axi4 exclusive|AXI.TIMEOUT.EXACT AXI.ERR.READ_ZERO AXI.ROUTE.LOCAL_OFFSET AXI.RESET.CANCEL APB.SUBPAGE.DECODE|configuration=exclusive"
  "target_timeouts|timeout apb ahb axi4_lite axi4 cdc|AXI.TIMEOUT.EXACT AXI.ERR.READ_ZERO AXI.ROUTE.LOCAL_OFFSET AXI.RESET.CANCEL APB.SUBPAGE.DECODE|configuration=clocked"
  "axi3_shared_wrap_read|axi3 axi4 width timeout|AXI.OUTLET.FRAMING|"
  "mixed_widths|axi4 width cdc|AXI.WIDTH.ENDPOINT AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY AXI.ATTR.MAP AXI.W.UNSTROBED_ZERO AXI.ERR.READ_ZERO|mode=clocked"
  "mixed_widths|axi4 width|AXI.WIDTH.ENDPOINT AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY AXI.ATTR.MAP AXI.W.UNSTROBED_ZERO AXI.ERR.READ_ZERO|mode=outstanding"
  "width_stress|axi4 width stress|AXI.WIDTH.DOWNSIZE.PIECES AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO AXI.ERR.READ_ZERO AXI.ERR.UNMAPPED_DECERR AXI.ROUTE.LOCAL_OFFSET AXI.OUTSTANDING.REACH|mode=mo_bsplit_cut"
  "width_stress|axi4 width stress|AXI.WIDTH.DOWNSIZE.PIECES AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO AXI.ERR.READ_ZERO AXI.ERR.UNMAPPED_DECERR AXI.ROUTE.LOCAL_OFFSET AXI.OUTSTANDING.REACH|mode=mo_merge2"
  "lite_cut|axi4_lite width cdc|AXI.LITE.WORD_ACCESS AXI.WIDTH.DOWNSIZE.PIECES AXI.OUTSTANDING.REACH AXI.W.UNSTROBED_ZERO|"
  "lite_target64|axi4_lite exclusive|AXI.LITE.WORD_ACCESS AXI.ERR.READ_ZERO AXI.ROUTE.LOCAL_OFFSET AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO AXI.EXCL.MONITOR AXI.LITE.SOURCE_WRITE|"
  "graph_clocked|axi4 cdc graph|AXI.ROUTE.LOCAL_OFFSET AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.RESET.CANCEL AXI.CDC.CROSSING AXI.RESET.DOMAIN AXI.CLOCK.GATE AXI.PIPE.SLOTS|mode=ratios group=inflight")
foreach(entry IN LISTS rw_separate_cases)
  string(REPLACE "|" ";" fields "${entry}")
  list(GET fields 0 case)
  list(GET fields 1 features)
  list(GET fields 2 contracts)
  list(GET fields 3 params)
  separate_arguments(features)
  separate_arguments(contracts)
  separate_arguments(params)
  set(name verif_${case}_separate)
  set(param_args)
  foreach(param IN LISTS params)
    string(REGEX REPLACE "^.*=" "" value "${param}")
    string(APPEND name "_${value}")
    list(APPEND param_args --param ${param})
  endforeach()
  set(tier focused)
  if(name IN_LIST rw_separate_release)
    set(tier release)
  else()
    list(APPEND features ci)
  endif()
  nocloom_verif_case(NAME ${name} LAYER rtl TIER ${tier} TIMEOUT 600
    FEATURES ${features} MEMORY_MB 2048 CONTRACTS ${contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/${case}.py ${param_args} --read-write separate
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
set_property(TEST verif_rw_merge_separate_negative verif_rw_latency verif_rw_entries
  APPEND PROPERTY LABELS ci)

# Configuration layer: the public CLI against data tables (accept, reject
# with the named code, artifact set, determinism across working directories).
set(NLV_CONFIG ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/config.py
  --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_config_subpage_flows LAYER config TIER quick TIMEOUT 120
  FEATURES config axi4 decode MEMORY_MB 512
  COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_subpage_flows.py
    --cli $<TARGET_FILE:nocloom_cli>)
set_property(TEST verif_config_subpage_flows APPEND PROPERTY LABELS ci)

if(UNIX)
  nocloom_verif_case(NAME address_selectors_scale LAYER config TIER focused TIMEOUT 50
    FEATURES ci MEMORY_MB 512
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/address_selectors.py
      --cli $<TARGET_FILE:nocloom_cli>)
  nocloom_verif_case(NAME address_selectors_decode LAYER unit TIER focused TIMEOUT 60
    FEATURES ci MEMORY_MB 512 CONTRACTS APB.TARGET.ACCESS AXI.ROUTE.MODE
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/address_selectors.py
      --cli $<TARGET_FILE:nocloom_cli> --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_address_selectors_tb.sv)
endif()

foreach(case IN ITEMS axi4 widths arbitration connectivity mixed_widths endpoint_widths dedicated
    outlets shorthand modes routes route_cycles target_ids read_write)
  set(config_tools)
  set(config_procs 1)
  if(case STREQUAL "endpoint_widths")
    list(APPEND config_tools
      --tool endpoint_data=$<TARGET_FILE:nocloom_verif_api_axi4_endpoint_data>
      --tool public=$<TARGET_FILE:nocloom_verif_api_axi4_public>
      --entry-jobs 4)
    set(config_procs 4)
  elseif(case STREQUAL "outlets")
    list(APPEND config_tools --tool timeout_public=$<TARGET_FILE:nocloom_verif_api_timeout_public>)
  endif()
  nocloom_verif_case(NAME verif_config_${case} LAYER config TIER quick TIMEOUT 600
    PROCESSORS ${config_procs} FEATURES config MEMORY_MB 512
    COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_${case}.py ${config_tools})
  if(case STREQUAL "endpoint_widths")
    nocloom_test_memory(512 verif_config_endpoint_widths)
  endif()
endforeach()
# Every shipped example: artifact set, determinism and the AHB HRESP width;
# the eight feature examples then run their directed protocol traffic.
nocloom_verif_case(NAME verif_examples LAYER structure TIER focused TIMEOUT 1200
  TIMEOUT_REASON "generates every example and simulates eight feature networks"
  PROCESSORS 2 FEATURES examples determinism MEMORY_MB 2048
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/examples.py
    --cli $<TARGET_FILE:nocloom_cli> ${NLV_FIXTURE}
    --config-case ${NLV_CASES}/config_examples.py --traffic-case ${NLV_CASES}/example_features.py
    --jobs 2)
nocloom_test_memory(2816 verif_examples)
# The two-domain SoC definition with every connected initiator-target pair.
nocloom_verif_case(NAME verif_soc_mixed LAYER rtl TIER focused TIMEOUT 300
  FEATURES examples axi4 ahb apb cdc width MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.DOWNSIZE.PIECES APB.TARGET.ACCESS AXI.CDC.CROSSING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/soc_mixed.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_soc_mixed_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES examples axi4 ahb apb cdc width MEMORY_MB 3072
  CONTRACTS AXI.WIDTH.DOWNSIZE.PIECES
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/soc_mixed.py --cli $<TARGET_FILE:nocloom_cli> --negative)
# A release check builds the CLI with a second compiler and compares every
# generated artifact. Without a second compiler the case reports skipped (77).
if(CMAKE_TOOLCHAIN_FILE)
  set(nlv_toolchain_define "--define=CMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
  set(nlv_toolchain_args --toolchain "${CMAKE_TOOLCHAIN_FILE}")
endif()
if(NOCLOOM_DETERMINISM_COMPILERS)
  nocloom_verif_case(NAME verif_determinism_compilers LAYER structure TIER release TIMEOUT 1800
    TIMEOUT_REASON "builds a second CLI and generates all example and TileLink definitions"
    PROCESSORS 6 FEATURES examples determinism MEMORY_MB 4096
    COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_examples.py --case ${NLV_CASES}/config_tilelink.py
      --other-cxx=${nocloom_other_cxx} --initial-cache=${nocloom_other_cxx_tools}
      --source ${PROJECT_SOURCE_DIR} --cmake ${CMAKE_COMMAND}
      "--generator=${CMAKE_GENERATOR}" --jobs 6 ${nlv_toolchain_define}
      "--define=CMAKE_PREFIX_PATH=${CMAKE_PREFIX_PATH}" "--define=nlohmann_json_DIR=${nlohmann_json_DIR}"
      "--define=yaml-cpp_DIR=${yaml-cpp_DIR}" "--define=CLI11_DIR=${CLI11_DIR}")
  set_tests_properties(verif_determinism_compilers PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Random-backpressure stress of the width converters and the packet splitter
# (public CLI), per mode: six fixed seeds (merge2b sixteen) and two more on
# the configuration with an exclusive-capable target.
foreach(mode IN ITEMS pw32 pw64 up128 cut128 cut1024 down64 down128 bounded32 bounded_pw
    bounded_up bounded_cut merge2 merge2b mix2 bsplit32 bsplit_pw bsplit_up bsplit_cut
    merge2auto merge2s
    mo_up128 mo_pw32 mo_merge2 mo_wide mo_bounded mo_bsplit mo_bsplit_up
    mo_down128 mo_cut1024 mo_bsplit_cut mo_merge2_id16 target_merge_id16)
  set(stress_contracts AXI.WIDTH.DOWNSIZE.PIECES AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY
    AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO AXI.ERR.READ_ZERO AXI.ERR.UNMAPPED_DECERR
    AXI.ROUTE.LOCAL_OFFSET)
  if(mode MATCHES "^mo_|_id16$")
    list(APPEND stress_contracts AXI.OUTSTANDING.REACH)
  endif()
  nocloom_verif_case(NAME verif_width_stress_${mode} LAYER rtl TIER focused TIMEOUT 600
    FEATURES axi4 width stress MEMORY_MB 2048 CONTRACTS ${stress_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/width_stress.py --param mode=${mode}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
# Narrow bursts of a 32-bit source at a 64-bit target of a short AxLEN, on a 64-bit network (the
# target merges them into its words) and on a 32-bit one.
foreach(entry IN ITEMS axi4:4:64 axi4:5:64 axi4:6:64 axi4:8:64 axi3:4:64 axi4:4:32)
  string(REPLACE ":" ";" fields "${entry}")
  list(GET fields 0 target)
  list(GET fields 1 len)
  list(GET fields 2 network)
  nocloom_verif_case(NAME verif_narrow_length_${target}_${len}_${network} LAYER rtl TIER focused
    TIMEOUT 300 FEATURES axi4 width ci MEMORY_MB 1024 CONTRACTS AXI.WIDTH.ENDPOINT
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/narrow_length.py --param target=${target}
      --param len=${len} --param network=${network} --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
# Pooled target IDs under the same random traffic, target errors included.
foreach(mode IN ITEMS pw32 up128 cut128 down128 bsplit_cut mo_bsplit_cut)
  set(stress_contracts AXI.WIDTH.DOWNSIZE.PIECES AXI.WIDTH.FIXED_REFUSE AXI.MERGE.SEVERITY
    AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO AXI.ERR.READ_ZERO AXI.ERR.UNMAPPED_DECERR
    AXI.ROUTE.LOCAL_OFFSET)
  if(mode MATCHES "^mo_")
    list(APPEND stress_contracts AXI.OUTSTANDING.REACH)
  endif()
  nocloom_verif_case(NAME verif_width_stress_${mode}_pool LAYER rtl TIER focused TIMEOUT 600
    FEATURES axi4 width stress ci MEMORY_MB 2048 CONTRACTS ${stress_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/width_stress.py --param mode=${mode} --param pool=1
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
# Designated faults on the stress networks: a narrowing, a merging and a
# multi-burst mode (text faults on the generated port assignments).
foreach(mode IN ITEMS cut1024 merge2 mo_bsplit_up)
  nocloom_verif_case(NAME verif_width_stress_${mode}_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES axi4 width stress MEMORY_MB 3072
    CONTRACTS AXI.W.UNSTROBED_ZERO AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.DOWNSIZE.PIECES
      AXI.MERGE.SEVERITY
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/width_stress.py --param mode=${mode}
      --cli $<TARGET_FILE:nocloom_cli> --negative)
endforeach()

# Beat rates through the public CLI: the width converters and the packet
# splitter (narrow-side within-burst gates, cut-burst spans, deep crossings)
# and a one-node graph whose read and write packets share each link.
foreach(mode IN ITEMS perwidth32 perwidth64 perwidth_up perwidth_cut perwidth_cut128 downsize64
    downsize128 downsize1024 bounded32 bounded_perwidth bounded_down64 bounded_cut cut_deep
    down_deep bounded_deep bounded_down_deep bounded_stall graph_single graph_multi graph_wide
    graph_deep)
  nocloom_verif_case(NAME verif_rate_${mode} LAYER rtl TIER focused TIMEOUT 600
    FEATURES axi4 width rate MEMORY_MB 2048
    CONTRACTS AXI.RATE.BEATS AXI.WIDTH.DOWNSIZE.PIECES AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/rates.py --param mode=${mode}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
nocloom_verif_case(NAME verif_rate_perwidth32_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 width rate MEMORY_MB 2048 CONTRACTS AXI.RATE.BEATS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/rates.py --param mode=perwidth32
    --cli $<TARGET_FILE:nocloom_cli> --negative)

# Arbitration policies: eight networks under every policy and per-output
# overrides plus one with fixed QoS levels, each replayed cycle by cycle
# against the policy model (probe groups of the fixture recipe arbitration).
nocloom_verif_case(NAME verif_arbitration LAYER rtl TIER focused TIMEOUT 600
  FEATURES axi4 arbiter qos MEMORY_MB 2048 CONTRACTS AXI.ARB.POLICY AXI.QOS.LEVEL
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/arbitration.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE})
nocloom_verif_case(NAME verif_arbitration_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 arbiter MEMORY_MB 2048 CONTRACTS AXI.ARB.POLICY
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/arbitration.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE} --negative)

# Burst exchange compositions under sixteen directed phases: the two-source
# exchange at 32 and 64 bits (flat and laddered node words) and the
# three-source graph; each negative case runs its baselines first.
foreach(dut IN ITEMS exchange32 exchange64 graph_axi)
  nocloom_verif_case(NAME verif_exchange_${dut}_negative LAYER negative TIER focused TIMEOUT 600
    FEATURES axi4 exchange MEMORY_MB 2048 CONTRACTS AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/exchange_phases.py --param dut=${dut} ${NLV_FIXTURE}
      --negative)
endforeach()

# Install layer: the build installed once into a relocated prefix; consumers
# built with find_package only; installed CLI and Core give the same bytes;
# metadata controls; the examples' RTL through the verif stack on the selected
# simulator engine, with its negative control.
set(NLV_INSTALL ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/install.py
  --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR} --compiler ${CMAKE_CXX_COMPILER}
  --generator ${CMAKE_GENERATOR} --make-program ${CMAKE_MAKE_PROGRAM} ${nlv_toolchain_args})
nocloom_verif_case(NAME verif_install_examples LAYER install TIER focused TIMEOUT 900
  TIMEOUT_REASON "installs once, builds four consumers and simulates ten example networks"
  PROCESSORS 2 FEATURES install examples MEMORY_MB 2048
  COMMAND ${NLV_INSTALL} --case ${NLV_CASES}/install_examples.py)
# Run up to four shapes at once against the same installation and consumer.
foreach(protocol IN ITEMS apb axi)
  nocloom_verif_case(NAME verif_install_scale_${protocol} LAYER install TIER release
    TIMEOUT 7200 TIMEOUT_REASON "six scale networks up to 256 sources and 256 targets or 64 clock domains, each compiled and simulated"
    PROCESSORS 4 FEATURES install examples large_network MEMORY_MB 8192
    COMMAND ${NLV_INSTALL} --case ${NLV_CASES}/install_scale.py --param protocol=${protocol}
      --jobs 4)
  nocloom_test_memory(8192 verif_install_scale_${protocol})
endforeach()

# Clocked graphs: the three-source graph with selective pairs over switch
# nodes in their own domain (internal), with targets in a third (endpoints)
# or twelve domains, each with crossing FIFO and reset faults; the ratios
# case runs the endpoints network at six clock ratios and the twelve-domain
# one at random periods and phases.
foreach(mode IN ITEMS internal endpoints twelve)
  set(clocked_contracts AXI.ROUTE.LOCAL_OFFSET AXI.CDC.CROSSING)
  if(NOT mode STREQUAL "internal")
    list(APPEND clocked_contracts AXI.RESET.CANCEL)
  endif()
  nocloom_verif_case(NAME verif_graph_clocked_${mode}_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES axi4 cdc graph MEMORY_MB 2048 CONTRACTS ${clocked_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/graph_clocked.py --param mode=${mode} ${NLV_FIXTURE}
      --negative)
endforeach()
# The ratios case also holds the per-domain reset network (main configuration,
# public CLI): three reset ports released one domain at a time, with faults
# that tie a domain to another domain's reset port; every ratio configuration
# runs its baseline. Every network but the staggered one (clock_gating false) is gated; the
# gated staggered network (with faults that break a gate's enable), its copy with synchronous
# register reset, and one endpoints and the twelve network run their tape with the test port low
# and high: the same events. The gated staggered network, the twelve network and one
# endpoints ratio carry link pipes, the gated staggered network every endpoint pipe kind;
# faults drop the pipe slots from a gate's idle and clock pipes from another domain.
nocloom_verif_case(NAME verif_graph_clocked_ratios LAYER negative TIER focused TIMEOUT 1500
  TIMEOUT_REASON "Includes clock and reset configurations with separate fault controls"
  FEATURES axi4 cdc graph MEMORY_MB 2048
  CONTRACTS AXI.RESET.DOMAIN AXI.CLOCK.GATE AXI.CDC.CROSSING AXI.PIPE.SLOTS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/graph_clocked.py --param mode=ratios
    --param group=clocks ${NLV_FIXTURE} --cli $<TARGET_FILE:nocloom_cli> --negative)
# Reset one domain while a packet crosses its boundary. Faults break the
# reset handshake or the source's handling of responses after reset.
nocloom_verif_case(NAME verif_graph_clocked_ratios_inflight LAYER negative TIER focused TIMEOUT 1500
  TIMEOUT_REASON "The in-flight reset configuration runs each fault control"
  FEATURES axi4 cdc graph MEMORY_MB 2048 CONTRACTS AXI.RESET.DOMAIN
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/graph_clocked.py --param mode=ratios
    --param group=inflight ${NLV_FIXTURE} --cli $<TARGET_FILE:nocloom_cli> --negative)
# The aligned-burst AXI4 outlet behind an AXI4 front and a packet shim, per
# bus width: packet cases with the designated faults, the several-bursts
# outlet (32 and 1024 bits), beat rates and (32 bits) random stress.
foreach(bits IN ITEMS 32 64 128 256 512 1024)
  set(outlet_contracts AXI.OUTLET.FRAMING AXI.ROUTE.LOCAL_OFFSET AXI.MERGE.SEVERITY)
  nocloom_verif_case(NAME verif_axi4_outlet_${bits}_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES axi4 outlet MEMORY_MB 3072 CONTRACTS ${outlet_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_outlet.py --param data_bits=${bits}
      ${NLV_FIXTURE} --negative)
endforeach()
# The upsize merge behind an AXI4 front of the target width and an outlet,
# per target width: burst cases for sources 0 and 1 against its
# oracle and added faults; the context case (128 bits) fills fifteen (one
# direction at a time), two and seven merge contexts from two sources behind
# a front and an outlet each taking one burst more of a shared pool, with B
# reordered and a read tail held at the source.
foreach(bits IN ITEMS 32 128 256 512 1024)
  nocloom_verif_case(NAME verif_axi4_upsize_${bits}_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES axi4 width upsize MEMORY_MB 3072 CONTRACTS AXI.UPSIZE.MERGE
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_upsize.py --param data_bits=${bits}
      ${NLV_FIXTURE} --negative)
endforeach()
nocloom_verif_case(NAME verif_axi4_upsize_context_negative LAYER negative TIER focused
  TIMEOUT 600 FEATURES axi4 width upsize MEMORY_MB 3072 CONTRACTS AXI.UPSIZE.MERGE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_upsize.py --param data_bits=128 --param mode=context
    ${NLV_FIXTURE} --negative)
# Per-target data widths through the CLI (cut, merge, fold and packet pieces,
# attribute maps), each mode with its designated text faults.
foreach(mode IN ITEMS graph clocked net64 packets attributes outstanding wide wide_packets
    wide_clocked)
  set(mixed_timeout 600)
  set(mixed_reason "")
  if(mode STREQUAL "wide_packets")
    set(mixed_timeout 900)
    set(mixed_reason "Icarus takes 585 s for the wide packet configuration and four controls")
  endif()
  nocloom_verif_case(NAME verif_mixed_widths_${mode}_negative LAYER negative TIER focused
    TIMEOUT ${mixed_timeout} TIMEOUT_REASON "${mixed_reason}"
    FEATURES axi4 width MEMORY_MB 4096 CONTRACTS AXI.WIDTH.ENDPOINT
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/mixed_widths.py --param mode=${mode}
      --cli $<TARGET_FILE:nocloom_cli> --negative)
endforeach()
# The two transport widths keep the same target packet limits.
foreach(mode IN ITEMS packets wide_packets)
  nocloom_verif_case(NAME verif_mixed_widths_net64_${mode} LAYER negative TIER release TIMEOUT 900
    TIMEOUT_REASON "The width matrix compiles a network and several controls"
    FEATURES axi4 width MEMORY_MB 4096 CONTRACTS AXI.WIDTH.ENDPOINT
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/mixed_widths.py --param mode=${mode} --param network=64
      --cli $<TARGET_FILE:nocloom_cli> --negative)
endforeach()
nocloom_verif_case(NAME verif_packet_caps_net64 LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 width ci MEMORY_MB 1024 CONTRACTS AXI.WIDTH.ENDPOINT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/packet_caps.py --cli $<TARGET_FILE:nocloom_cli>)
# An AXI4 default target answers a write miss as the miss enters.
nocloom_verif_case(NAME verif_axi4_write_miss_answer LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 errors MEMORY_MB 1024
  CONTRACTS AXI.ERR.UNMAPPED_DECERR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/axi4_write_miss_answer.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# The decode miss answers of a source of two flows: over their own flow's route, behind the
# earlier answers of their AxID, or over the miss's flow pair where theirs is unconnected.
nocloom_verif_case(NAME verif_miss_routes LAYER rtl TIER focused TIMEOUT 120
  FEATURES axi4 errors ci MEMORY_MB 1024 CONTRACTS AXI.ERR.UNMAPPED_DECERR
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/miss_routes.py --cli $<TARGET_FILE:nocloom_cli>)
foreach(protocol IN ITEMS axi4 axi3 axi4_lite apb4 ahb_lite wishbone tl_ul)
  nocloom_verif_case(NAME verif_source_decode_miss_${protocol} LAYER rtl TIER focused
    TIMEOUT 60 FEATURES errors MEMORY_MB 1024
    CONTRACTS FABRIC.ERR.DECODE_MISS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/source_decode_miss.py
      --param protocol=${protocol} --cli $<TARGET_FILE:nocloom_cli> --negative)
  set_property(TEST verif_source_decode_miss_${protocol} APPEND PROPERTY LABELS ci)
endforeach()
foreach(mode IN ITEMS clocked uniform)
  nocloom_verif_case(NAME verif_source_decode_miss_${mode} LAYER rtl TIER focused
    TIMEOUT 60 FEATURES errors MEMORY_MB 1024
    CONTRACTS FABRIC.ERR.DECODE_MISS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/source_decode_miss.py
      --param ${mode}=1 --cli $<TARGET_FILE:nocloom_cli> --negative)
  set_property(TEST verif_source_decode_miss_${mode} APPEND PROPERTY LABELS ci)
endforeach()
foreach(protocol IN ITEMS axi4 axi3 axi4_lite apb4 logged axi4_folded axi4_compact)
  nocloom_verif_case(NAME verif_initiator_error_responses_${protocol} LAYER negative TIER focused
    TIMEOUT 60 FEATURES errors MEMORY_MB 1024
    CONTRACTS FABRIC.ERR.DECODE_MISS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/initiator_error_responses.py
      --param protocol=${protocol} --cli $<TARGET_FILE:nocloom_cli> --negative)
  set_property(TEST verif_initiator_error_responses_${protocol} APPEND PROPERTY LABELS ci)
endforeach()
set(source_miss_fallback ${Python3_EXECUTABLE} ${NLV_CASES}/source_miss_fallback.py
  --cli $<TARGET_FILE:nocloom_cli>)
foreach(group IN ITEMS target_choice address_map protocol_and_qos)
  nocloom_verif_case(NAME verif_source_miss_fallback_paths_${group} LAYER unit TIER quick
    TIMEOUT 15 FEATURES errors MEMORY_MB 256 CONTRACTS FABRIC.ERR.DECODE_MISS
    COMMAND ${source_miss_fallback} --case paths --path-group ${group})
endforeach()
# A zero rate, a shaper and a marker, each with the generated network and with one whose
# miss takes no charge: one simulation per test.
foreach(rate IN ITEMS zero shaper marker)
  foreach(variant IN ITEMS normal skip_miss_charge)
    set(name verif_source_miss_rate_${rate}_${variant})
    nocloom_verif_case(NAME ${name} LAYER rtl TIER focused
      TIMEOUT 45 FEATURES apb qos MEMORY_MB 1024 CONTRACTS QOS.SHAPER.DECODE_MISS
      COMMAND ${source_miss_fallback} --case ${rate} --variant ${variant})
    set_property(TEST ${name} APPEND PROPERTY LABELS edit)
  endforeach()
endforeach()
# Target IDs follow the map; requests of one ID wait, those of different IDs overtake.
nocloom_verif_case(NAME verif_target_id_rule LAYER rtl TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.ID_RULE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_id_rule.py
    --cli $<TARGET_FILE:nocloom_cli> ${NLV_FIXTURE} --negative)
# Random AxIDs return to their initiators from targets that answer out of order.
nocloom_verif_case(NAME verif_target_id_fields_negative LAYER negative TIER focused TIMEOUT 120
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.ID.RETURN AXI.TARGET.ID_RULE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_id_fields.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_target_id_fields_negative APPEND PROPERTY LABELS ci)
# The address mapping selects the low ID bit on a two-flow target, even on a flow-only port.
nocloom_verif_case(NAME verif_target_id_folded_flows_negative LAYER negative TIER focused TIMEOUT 60
  FEATURES axi4 outstanding MEMORY_MB 1024 CONTRACTS AXI.TARGET.ID_RULE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_id_flows.py --param width=3
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_target_id_folded_flows_negative APPEND PROPERTY LABELS edit)
nocloom_verif_case(NAME verif_target_id_flow_only_negative LAYER negative TIER focused TIMEOUT 60
  FEATURES axi4 outstanding MEMORY_MB 1024 CONTRACTS AXI.TARGET.ID_RULE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_id_flows.py --param width=1
    --cli $<TARGET_FILE:nocloom_cli> --negative)
set_property(TEST verif_target_id_flow_only_negative APPEND PROPERTY LABELS edit)
# A merged read's pool entry returns while the outlet's protocol zone rests.
nocloom_verif_case(NAME verif_merged_tail_gating LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/merged_tail_gating.py --cli $<TARGET_FILE:nocloom_cli>)
# A source's merger keeps its chosen request; responses free units as they enter the staging.
nocloom_verif_case(NAME verif_source_merge LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.SOURCE.MERGE AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/source_merge.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_source_merge_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.SOURCE.MERGE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/source_merge.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# Two AXI4 targets interleave read data of different IDs beat by beat toward two sources.
nocloom_verif_case(NAME verif_target_interleave LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_interleave.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_target_interleave_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_interleave.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
nocloom_verif_case(NAME verif_target_read_granule LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_read_granule.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_target_read_granule_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_read_granule.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
nocloom_verif_case(NAME verif_read_decode_packet LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.ERR.READ_PACKET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_decode_packet.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_read_decode_packet_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.ERR.READ_PACKET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_decode_packet.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# One-burst AXI4 targets behind per-target merging take reads in response segments.
nocloom_verif_case(NAME verif_target_merged_segments LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_merged_segments.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_target_merged_segments_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_merged_segments.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# AXI4 targets with several bursts behind per-target merging alternate read data by target ID.
foreach(shape narrow single wide two third collide read_only wider)
  nocloom_verif_case(NAME verif_target_merged_read_interleave_${shape} LAYER rtl TIER focused
    TIMEOUT 300 FEATURES axi4 outstanding MEMORY_MB 2048
    CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_merged_read_interleave.py --param shape=${shape}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
nocloom_verif_case(NAME verif_target_merged_read_interleave_negative LAYER negative TIER focused
  TIMEOUT 600 FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_merged_read_interleave.py --param shape=narrow
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# Wider sources with reads of several IDs and a target alternating them word by word.
foreach(shape IN ITEMS wide64 wide128 two_sources wide_word)
  nocloom_verif_case(NAME verif_clamp_read_interleave_${shape} LAYER rtl TIER focused TIMEOUT 300
    FEATURES axi4 width outstanding MEMORY_MB 1024
    CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_read_interleave.py --param shape=${shape}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
nocloom_verif_case(NAME verif_clamp_read_interleave_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 width outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_read_interleave.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# Two such sources and two such targets: each target alternates reads of both sources.
nocloom_verif_case(NAME verif_clamp_response_exchange LAYER rtl TIER focused TIMEOUT 600
  FEATURES axi4 width outstanding MEMORY_MB 1024
  CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_response_exchange.py
    --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_clamp_response_exchange_negative LAYER negative TIER focused
  TIMEOUT 600 FEATURES axi4 width outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_response_exchange.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# A read-only target that takes its ID from the plan interleaves by it toward a wider link.
nocloom_verif_case(NAME verif_read_only_interleave LAYER rtl TIER focused TIMEOUT 600
  FEATURES axi4 width outstanding MEMORY_MB 1024 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_only_interleave.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_read_only_interleave_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 width outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/read_only_interleave.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# Sources with one read ID that read and write at once: crossed on two targets, or beside another.
foreach(shape IN ITEMS k4 k2 one_target)
  nocloom_verif_case(NAME verif_clamp_single_id_crossing_${shape} LAYER rtl TIER focused TIMEOUT 600
    FEATURES axi4 width outstanding MEMORY_MB 1024
    CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_single_id_crossing.py --param shape=${shape}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
nocloom_verif_case(NAME verif_clamp_single_id_crossing_negative LAYER negative TIER focused
  TIMEOUT 600 FEATURES axi4 width outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_single_id_crossing.py
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# Clamped sources with several bursts between one-burst targets, some of which do not interleave.
foreach(shape IN ITEMS single two wider)
  nocloom_verif_case(NAME verif_clamp_one_burst_targets_${shape} LAYER rtl TIER focused TIMEOUT 600
    FEATURES axi4 width outstanding MEMORY_MB 1024
    CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_one_burst_targets.py --param shape=${shape}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
nocloom_verif_case(NAME verif_clamp_one_burst_targets_negative LAYER negative TIER focused
  TIMEOUT 600 FEATURES axi4 width outstanding MEMORY_MB 2048 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/clamp_one_burst_targets.py --param shape=two
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# Long WRAP bursts of wide sources and target lengths too short to carry them as one burst.
foreach(shape IN ITEMS 64 128 256)
  nocloom_verif_case(NAME verif_wrap_cut_${shape} LAYER rtl TIER focused TIMEOUT 300
    FEATURES axi4 width MEMORY_MB 1024 CONTRACTS AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/wrap_cut.py --param source_bits=${shape}
      --param target_len=4 --cli $<TARGET_FILE:nocloom_cli>)
endforeach()
nocloom_verif_case(NAME verif_wrap_cut_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 width MEMORY_MB 2048 CONTRACTS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wrap_cut.py --param target_len=4
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# Response beats of a narrow target gather into runs on a wider transport word.
nocloom_verif_case(NAME verif_response_runs LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 outstanding MEMORY_MB 2048
  CONTRACTS AXI.TARGET.R_INTERLEAVE AXI.ROUTE.LOCAL_OFFSET AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/response_runs.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_response_runs_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.OUTLET.FRAMING
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/response_runs.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# Two sources of different widths merge into one wider target that stalls
# WREADY before every burst's last beat.
nocloom_verif_case(NAME verif_merge_contention LAYER rtl TIER focused TIMEOUT 300
  FEATURES axi4 width MEMORY_MB 1024
  CONTRACTS AXI.WIDTH.UPSIZE.MERGE AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/merge_contention.py --cli $<TARGET_FILE:nocloom_cli>)
# Connectivity matrices (seven configurations), the stalled-target bound,
# the oracle controls and the band matrix over crossed links (a cycle that no
# route chains, configuration "crossed").
nocloom_verif_case(NAME verif_connectivity_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 connectivity MEMORY_MB 2048 CONTRACTS AXI.ROUTE.CONNECTIVITY
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/connectivity.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# Conditional mappings: four selector combinations from AXI4, AXI4-Lite and APB4 sources, with
# selector changes before write data and during a read and a write.
nocloom_verif_case(NAME verif_mode_remap_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 modes MEMORY_MB 2048 CONTRACTS AXI.ROUTE.MODE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/mode_remap.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
# Explicit routes: every pair on its written request and response route, alone (each link of each
# transaction checked against the routes) and together, over a diamond, merged sources, merged
# targets, a route through one switch twice and two flows of one initiator.
nocloom_verif_case(NAME verif_explicit_routes_negative LAYER negative TIER focused TIMEOUT 1500
  TIMEOUT_REASON "five networks, each simulated with the two route swap faults"
  FEATURES axi4 apb4 routes MEMORY_MB 2048 CONTRACTS AXI.ROUTE.EXPLICIT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/explicit_routes.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE} --negative)
# Multihop routes around one-way request and response rings that no route cycle closes: every
# connected pair writes and reads under random backpressure (baseline, then the fault).
nocloom_verif_case(NAME verif_route_ring_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 routes MEMORY_MB 2048 CONTRACTS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/route_ring.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
set_property(TEST verif_route_ring_negative APPEND PROPERTY LABELS ci)
# Unequal and wide source widths at native ports: contention and the cut
# cases on every route (data: four width sets; downsizeN: both sources N bits).
# Per-mode timeouts cover the baseline and every fault control.
foreach(mode IN ITEMS data downsize64 downsize128 downsize256 downsize512 downsize1024)
  if(mode STREQUAL "data")
    set(endpoint_contracts AXI.WIDTH.DOWNSIZE.PIECES)
  else()
    set(endpoint_contracts AXI.WIDTH.DOWNSIZE.PIECES AXI.ROUTE.LOCAL_OFFSET)
  endif()
  set(endpoint_timeout 600)
  set(endpoint_reason "")
  if(mode STREQUAL "data")
    set(endpoint_timeout 1500)
    set(endpoint_reason "four width-set configurations, each with its baseline and negative control")
  elseif(mode STREQUAL "downsize256")
    set(endpoint_timeout 1400)
    set(endpoint_reason "256-bit sources need a longer timeout")
  elseif(mode STREQUAL "downsize512")
    set(endpoint_timeout 2000)
    set(endpoint_reason "512-bit sources need a longer timeout for the full tape")
  elseif(mode STREQUAL "downsize1024")
    set(endpoint_timeout 3300)
    set(endpoint_reason "1024-bit sources need a longer timeout for the full tape")
  endif()
  nocloom_verif_case(NAME verif_endpoint_widths_${mode}_negative LAYER negative TIER focused
    TIMEOUT ${endpoint_timeout} TIMEOUT_REASON "${endpoint_reason}"
    FEATURES axi4 width MEMORY_MB 3072 CONTRACTS ${endpoint_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/endpoint_widths.py --param mode=${mode}
      --cli $<TARGET_FILE:nocloom_cli> --negative)
endforeach()
# Dedicated AXI4-Lite, APB and AHB targets through the public CLI. The
# 64-bit Lite target runs every configuration's baseline, then the faults of
# its exclusive configuration (16-word exclusive admission, Lite source
# write storage).
nocloom_verif_case(NAME verif_lite_target64_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4_lite exclusive MEMORY_MB 1024
  CONTRACTS AXI.EXCL.MONITOR AXI.LITE.SOURCE_WRITE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/lite_target64.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
nocloom_verif_case(NAME verif_lite_cut LAYER rtl TIER focused TIMEOUT 600
  FEATURES axi4_lite width MEMORY_MB 1024
  CONTRACTS AXI.LITE.WORD_ACCESS AXI.WIDTH.DOWNSIZE.PIECES AXI.OUTSTANDING.REACH
    AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/lite_cut.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_small_address LAYER rtl TIER focused TIMEOUT 600
  FEATURES apb axi4_lite MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO
    APB.INITIATOR.TRANSFER
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/small_address.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_small_address_net64 LAYER rtl TIER focused TIMEOUT 300
  FEATURES apb axi4_lite width ci MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.RESET.CANCEL AXI.W.UNSTROBED_ZERO
    APB.INITIATOR.TRANSFER
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/small_address.py --param network=64
    --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_lite_unaligned LAYER rtl TIER focused TIMEOUT 600
  FEATURES axi4_lite apb ahb MEMORY_MB 1024
  CONTRACTS AXI.LITE.WORD_ACCESS AXI.ERR.UNMAPPED_DECERR AXI.ROUTE.LOCAL_OFFSET
    APB.TARGET.ACCESS APB.SUBPAGE.DECODE AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/lite_unaligned.py --cli $<TARGET_FILE:nocloom_cli>)
# The pipelined AXI4-Lite outlet: the negative run's baseline pins the
# back-to-back word rate at the target port and the 16-packets-in-flight
# phase; the faults hit the reload bypass and the AR channel timing.
nocloom_verif_case(NAME verif_lite_outlet_16_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4_lite MEMORY_MB 1024
  CONTRACTS AXI.RATE.BEATS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/lite_outlet.py --param outstanding=16 ${NLV_FIXTURE}
    --negative)
nocloom_verif_case(NAME verif_apb_target_widths LAYER rtl TIER focused TIMEOUT 600
  FEATURES apb MEMORY_MB 1024
  CONTRACTS APB.TARGET.ACCESS AXI.ERR.READ_ZERO AXI.RESET.CANCEL AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/apb_target_widths.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_apb_target_widths_net64 LAYER rtl TIER focused TIMEOUT 300
  FEATURES apb width ci MEMORY_MB 1024
  CONTRACTS APB.TARGET.ACCESS AXI.ERR.READ_ZERO AXI.RESET.CANCEL AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/apb_target_widths.py --param network=64
    --cli $<TARGET_FILE:nocloom_cli>)
# Sub-page windows under a 40-bit address: one registration per group of
# modes (the first carries the designated faults, the rest are companion
# configurations of the same scenario).
foreach(group IN ITEMS graph uniform widths packets fixed)
  nocloom_verif_case(NAME verif_subpage_${group}_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES apb ahb axi4_lite MEMORY_MB 2048
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET APB.SUBPAGE.DECODE AXI.ID.RETURN APB.TARGET.ACCESS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/subpage.py --param group=${group}
      --cli $<TARGET_FILE:nocloom_cli> --negative)
endforeach()
# Bounded packets at a multi-transaction AXI4 target through the public CLI:
# capacity 4 and 2 and 16-bit IDs (each its baseline), the pool, read order
# and cross-source B order judged from the target handshakes, and a source's
# pool of four transactions below a target of eight (a six-packet burst of
# src1 holds one entry); the faults run
# on capacity 4 (fixture recipe target_bounded, the CLI netlist byte for byte).
nocloom_verif_case(NAME verif_target_bounded_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES axi4 outstanding MEMORY_MB 2048 CONTRACTS AXI.OUTSTANDING.REACH AXI.ID.RETURN
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_bounded.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE} --negative)
# The APB4, APB3 and APB2 burst outlet behind an AXI4 front (fixture recipe
# apb_outlet): the case list per dialect and with FIXED single
# transfers; with back-to-back accesses (queue probes, a 2048-cycle
# timeout) alone and in a clocked network through the CLI (map storage
# release nets). Each configuration runs its baseline and its faults.
nocloom_verif_case(NAME verif_apb_outlet_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES apb outlet MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET APB.TARGET.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/apb_outlet.py --cli $<TARGET_FILE:nocloom_cli>
    ${NLV_FIXTURE} --negative)
# Exercise every target timeout mode on one clock and on a slower clock.
# Exclusive response controls and timer faults use independent runs. The
# clocked configuration also runs with test high, and an ungated companion
# keeps the same traffic and checks.
foreach(configuration IN ITEMS exclusive exclusive_timers implicit graph
    clocked clocked-ungated)
  set(timeout_configuration ${configuration})
  set(timeout_selection "")
  set(timeout_layer rtl)
  set(timeout_contracts AXI.TIMEOUT.EXACT AXI.ERR.READ_ZERO
    AXI.ROUTE.LOCAL_OFFSET AXI.RESET.CANCEL APB.SUBPAGE.DECODE)
  string(REPLACE "-" "_" timeout_suffix "${configuration}")
  set(timeout_name verif_target_timeouts_${timeout_suffix})
  if(configuration STREQUAL "exclusive")
    set(timeout_name verif_target_timeouts_negative)
    set(timeout_layer negative)
    set(timeout_contracts AXI.TIMEOUT.EXACT)
    set(timeout_selection --negative --only
      xp_exclusive_swapped,xl_exclusive_swapped,xx_exclusive_swapped,default_target_ignored)
  elseif(configuration STREQUAL "exclusive_timers")
    set(timeout_name verif_target_timeouts_exclusive_timers_negative)
    set(timeout_configuration exclusive)
    set(timeout_layer negative)
    set(timeout_contracts AXI.TIMEOUT.EXACT)
    set(timeout_selection --negative --only
      pa_timer_stopped,ah_timer_stopped,lt_timer_stopped,ax_timer_stopped,mx_timer_stopped,ml_timer_stopped)
  endif()
  nocloom_verif_case(NAME ${timeout_name} LAYER ${timeout_layer} TIER focused TIMEOUT 600
    FEATURES timeout apb ahb axi4_lite axi4 MEMORY_MB 3072 CONTRACTS ${timeout_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_timeouts.py --cli $<TARGET_FILE:nocloom_cli>
      --param configuration=${timeout_configuration} ${timeout_selection})
endforeach()
# The AHB outlet behind an AXI4 front of its width (fixture recipe
# ahb_outlet), per data width: the case list of every outlet variant and
# wait profile against the shape model and bus rules of cases/ahb_shape.py,
# each configuration with its baseline, the designated faults on the first.
foreach(bits IN ITEMS 32 64 128 256 512 1024)
  set(ahb_contracts APB.TARGET.ACCESS)
  if(bits EQUAL 32)
    list(APPEND ahb_contracts AXI.ROUTE.LOCAL_OFFSET AXI.LIVE.PREMISES)
  endif()
  nocloom_verif_case(NAME verif_ahb_outlet_${bits}_negative LAYER negative TIER focused
    TIMEOUT 600 FEATURES ahb outlet MEMORY_MB 3072
    CONTRACTS ${ahb_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/ahb_outlet.py --param data_bits=${bits} ${NLV_FIXTURE}
      --negative)
endforeach()
# All 4-byte masks and seeded 8- and 16-byte masks with readback.
foreach(bits IN ITEMS 32 64 128)
  set(mask_layer rtl)
  set(mask_args "")
  if(bits EQUAL 32)
    set(mask_layer negative)
    set(mask_args --negative)
  endif()
  nocloom_verif_case(NAME verif_ahb_write_masks_${bits} LAYER ${mask_layer} TIER focused
    TIMEOUT 45 FEATURES ahb outlet MEMORY_MB 1024 CONTRACTS APB.TARGET.ACCESS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/ahb_write_masks.py --param data_bits=${bits}
      ${NLV_FIXTURE} ${mask_args})
  set_property(TEST verif_ahb_write_masks_${bits} APPEND PROPERTY LABELS ci)
endforeach()
# Wide AHB targets in an explicit graph through the CLI (64 and 256 bits): a
# source of the target width, one twice as wide and a 32-bit one merged; the
# same networks with an idle 1024-bit target that makes every source cut its
# WRAP bursts.
nocloom_verif_case(NAME verif_ahb_wide_graph_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES ahb width MEMORY_MB 4096 CONTRACTS APB.TARGET.ACCESS AXI.WIDTH.ENDPOINT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/ahb_wide_graph.py --cli $<TARGET_FILE:nocloom_cli>
    --negative)
nocloom_verif_case(NAME verif_ahb_wide_graph_net64 LAYER negative TIER release TIMEOUT 600
  FEATURES ahb width MEMORY_MB 4096 CONTRACTS APB.TARGET.ACCESS AXI.WIDTH.ENDPOINT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/ahb_wide_graph.py --param network=64
    --cli $<TARGET_FILE:nocloom_cli> --negative)
# Packets overlapping at the several-packets AHB outlet behind an AXI4 front
# (fixture recipe ahb_outlet overlap=1), 32 and 1024 bits, plain, 2-bit
# HRESP, shaped and with a timeout; the faults run on 32 bits plain.
nocloom_verif_case(NAME verif_ahb_overlap_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES ahb outlet MEMORY_MB 3072 CONTRACTS AXI.ID.RETURN APB.TARGET.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/ahb_overlap.py ${NLV_FIXTURE} --negative)

# The log bank target on the network: the unmodified netlist against the bench,
# then each designated fault against the check that names it.
# The twelve configurations run four at a time on the processors they reserve.
nocloom_verif_case(NAME verif_error_logger LAYER unit TIER focused TIMEOUT 600 FEATURES verif
  PROCESSORS 4 MEMORY_MB 1024
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/error_logger.py ${NLV_FIXTURE}
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_logger_tb.sv
    --keep-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_keep_logger_tb.sv
    --banks-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_logger_banks_tb.sv
    --crossed-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_crossed_logger_tb.sv
    --shared-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_shared_crossing_tb.sv --jobs 4)
nocloom_test_memory(3840 verif_error_logger)
nocloom_verif_case(NAME log_response_segments LAYER unit TIER focused TIMEOUT 180
  FEATURES verif ci MEMORY_MB 1536
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_response_segments.py
    --cli $<TARGET_FILE:nocloom_cli>)
# Two logs in the banks' domain behind one crossing of the serial path each way: reads, writes and
# clears of each bank while the banks' clock stops, two sources at once, and a reset at every
# distance into an access.
nocloom_verif_case(NAME verif_log_shared_crossing LAYER unit TIER focused TIMEOUT 300
  FEATURES verif cdc MEMORY_MB 1024
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/error_logger.py ${NLV_FIXTURE}
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_logger_tb.sv
    --keep-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_keep_logger_tb.sv
    --banks-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_logger_banks_tb.sv
    --crossed-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_crossed_logger_tb.sv
    --shared-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_shared_crossing_tb.sv --labels shared)
nocloom_verif_case(NAME verif_log_bank_target LAYER unit TIER focused TIMEOUT 600 FEATURES verif
  MEMORY_MB 1024
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_bank_target.py ${NLV_FIXTURE}
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_bank_tb.sv)

foreach(binding IN ITEMS apb4_a_ram apb4_ram axi4_a_ram axi4_ram no_timeout)
  nocloom_verif_case(NAME log_clock_binding_${binding} LAYER unit TIER focused TIMEOUT 45
    FEATURES cdc ci MEMORY_MB 512
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/log_clock.py
      --cli $<TARGET_FILE:nocloom_cli> --binding ${binding}
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_clock_tb.sv)
endforeach()
nocloom_verif_case(NAME log_related_clocks LAYER unit TIER focused TIMEOUT 150
  FEATURES cdc ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/log_clock.py
    --cli $<TARGET_FILE:nocloom_cli> --related
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_clock_tb.sv)
nocloom_verif_case(NAME log_related_reset LAYER unit TIER focused TIMEOUT 210
  FEATURES cdc ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/log_clock.py
    --cli $<TARGET_FILE:nocloom_cli> --split-reset
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_clock_tb.sv)
nocloom_verif_case(NAME log_related_overflow LAYER unit TIER focused TIMEOUT 20
  FEATURES cdc ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/log_clock.py
    --cli $<TARGET_FILE:nocloom_cli> --wait-overflow
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_clock_tb.sv)
nocloom_verif_case(NAME log_probe_drops LAYER unit TIER focused TIMEOUT 60
  FEATURES cdc ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/log_probe_drops.py
    --cli $<TARGET_FILE:nocloom_cli>
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_probe_drops_tb.sv)

foreach(part IN ITEMS same_domain same_domain_axi5 same_domain_ace5_lite crossed gated_window)
  nocloom_verif_case(NAME log_bank_atomic_${part} LAYER unit TIER focused TIMEOUT 30
    FEATURES verif ci MEMORY_MB 512
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/log_bank_atomic.py
      --cli $<TARGET_FILE:nocloom_cli> --part ${part}
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_bank_atomic_tb.sv)
endforeach()

# Register banks at their serial port: the unmodified netlist against the bench,
# then each designated fault against the check that names it.
nocloom_verif_case(NAME verif_register_bank LAYER unit TIER focused TIMEOUT 300 FEATURES verif
  MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/register_bank.py ${NLV_FIXTURE}
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_register_bank_tb.sv)

# Chains of 9, 16, 17 and 32 register banks at the serial port, a register stage after every
# eighth bank, random accesses while the answer stalls at random: the unmodified netlist against
# the bench, the same netlist without stalls against the stall checks, then each designated fault
# on each stage against the checks of that stage that name it.
nocloom_verif_case(NAME verif_register_chain LAYER unit TIER focused TIMEOUT 300 FEATURES verif
  MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/register_chain.py ${NLV_FIXTURE}
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_register_chain_tb.sv)
set_property(TEST verif_register_chain APPEND PROPERTY LABELS precommit)

# The outlet of a register window at its faces, three banks behind it, words of four sources one
# under way at a time as the network admits them, both response faces stalled at random: the
# unmodified netlist against the bench, the same netlist without stalls against the stall checks,
# the same netlist with a word offered while another is under way against the check of the
# admission, then each designated fault of the outlet against the check that names it.
nocloom_verif_case(NAME verif_log_bank_outlet LAYER unit TIER focused TIMEOUT 300 FEATURES verif
  MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_bank_outlet.py ${NLV_FIXTURE}
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_log_bank_outlet_tb.sv)
set_property(TEST verif_log_bank_outlet APPEND PROPERTY LABELS edit)


nocloom_verif_case(NAME mesh_topology_structure LAYER unit TIER quick TIMEOUT 120
  FEATURES topology MEMORY_MB 1024
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/run_mesh_topology.py
    --unit $<TARGET_FILE:nocloom_mesh_topology_unit>)
# The link ranks of every helper route on all 645 grid shapes of 1 to 128 cells.
nocloom_verif_case(NAME mesh_topology_ranks LAYER unit TIER release TIMEOUT 600
  FEATURES topology MEMORY_MB 1024
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/run_mesh_topology.py
    --unit $<TARGET_FILE:nocloom_mesh_topology_unit> --tag [mesh-topology-ranks])
if(TARGET nocloom_mesh_example)
  nocloom_verif_case(NAME mesh_topology_example LAYER structure TIER quick TIMEOUT 120
    FEATURES topology MEMORY_MB 1024
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/run_mesh_topology.py
      --example $<TARGET_FILE:nocloom_mesh_example> --cli $<TARGET_FILE:nocloom_cli>)
  nocloom_verif_case(NAME mesh_topology_transactions LAYER rtl TIER focused TIMEOUT 600
    FEATURES topology axi4 MEMORY_MB 4096 PROCESSORS 4
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/run_mesh_topology.py
      --example $<TARGET_FILE:nocloom_mesh_example> --cli $<TARGET_FILE:nocloom_cli> --transactions
      --case ${NLV_CASES}/mesh_topology.py)
  # Y-then-X requests, and both mixed order pairs with column 2 in a second clock domain.
  foreach(variant IN ITEMS "yx;yx,xy;" "yx_cdc;yx,xy;--cdc" "xy_yx_cdc;xy,yx;--cdc")
    list(GET variant 0 suffix)
    list(GET variant 1 order)
    list(GET variant 2 cdc)
    nocloom_verif_case(NAME mesh_topology_${suffix} LAYER rtl TIER focused TIMEOUT 600
      FEATURES topology axi4 MEMORY_MB 4096 PROCESSORS 4
      CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
      COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/run_mesh_topology.py
        --example $<TARGET_FILE:nocloom_mesh_example> --cli $<TARGET_FILE:nocloom_cli>
        --transactions --order ${order} ${cdc} --case ${NLV_CASES}/mesh_topology.py)
  endforeach()
endif()

nocloom_verif_case(NAME dependency_matrix_transactions LAYER rtl TIER focused TIMEOUT 600
  FEATURES topology axi4 cdc MEMORY_MB 4096 PROCESSORS 4
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/dependency_matrix.py --cli $<TARGET_FILE:nocloom_cli>)
set_property(TEST dependency_matrix_transactions APPEND PROPERTY LABELS ci)
foreach(mesh IN ITEMS mesh_yx_4x4 mesh_mixed_turns_4x4)
  nocloom_verif_case(NAME dependency_${mesh}_transactions LAYER rtl TIER focused TIMEOUT 600
    FEATURES topology axi4 MEMORY_MB 4096 PROCESSORS 4
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/dependency_matrix.py --param mesh=${mesh}
      --cli $<TARGET_FILE:nocloom_cli>)
  set_property(TEST dependency_${mesh}_transactions APPEND PROPERTY LABELS ci)
endforeach()

foreach(mode IN ITEMS write_only separate_upsize)
  nocloom_verif_case(NAME dependency_${mode}_transactions LAYER rtl TIER focused TIMEOUT 120
    FEATURES axi4 MEMORY_MB 512
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/dependency_width_access.py --param mode=${mode}
      --cli $<TARGET_FILE:nocloom_cli>)
  set_property(TEST dependency_${mode}_transactions APPEND PROPERTY LABELS ci)
endforeach()

# The link load report against the transfers counted at every link position: each start address
# of each flow issued once. A gaps case runs a target that pauses read data and fails one beat.
foreach(variant IN ITEMS "single;examples;12;" "shared;examples;16;" "clocks;examples;12;"
    "half;examples;12;" "wide;examples;19;" "wide_gaps;examples;19;--gaps" "separate;tests;38;"
    "mixed;tests;14;" "down;tests;22;" "up;tests;22;" "merge;tests;21;" "packets;tests;19;"
    "packets_gaps;tests;19;--gaps")
  list(GET variant 0 suffix)
  list(GET variant 1 root)
  list(GET variant 2 positions)
  list(GET variant 3 gaps)
  string(REPLACE "_gaps" "" example ${suffix})
  nocloom_verif_case(NAME link_load_counts_${suffix} LAYER rtl TIER focused TIMEOUT 600
    FEATURES topology axi4 ci MEMORY_MB 2048 PROCESSORS 2
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/run_link_load_counts.py
      --cli $<TARGET_FILE:nocloom_cli> --case ${NLV_CASES}/link_load_counts.py
      --definition ${PROJECT_SOURCE_DIR}/${root}/link_loads/${example}.yaml
      --traffic ${PROJECT_SOURCE_DIR}/${root}/link_loads/${example}.traffic.yaml
      --positions ${positions} ${gaps})
endforeach()

nocloom_verif_case(NAME verif_wishbone_classic LAYER rtl TIER focused TIMEOUT 600
  FEATURES wishbone ci MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_test_memory(2560 verif_wishbone_classic)
nocloom_verif_case(NAME verif_wishbone_idle LAYER rtl TIER focused TIMEOUT 180
  FEATURES wishbone clock_gating ci MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${Python3_EXECUTABLE} ${NLV_CASES}/wishbone_idle.py ${NLV_FIXTURE})
nocloom_test_memory(2560 verif_wishbone_idle)
nocloom_verif_case(NAME verif_wishbone_classic_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES wishbone MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO AXI.TIMEOUT.EXACT
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone.py --cli $<TARGET_FILE:nocloom_cli> --negative)
nocloom_test_memory(2560 verif_wishbone_classic_negative)

foreach(network IN ITEMS 32 64)
  nocloom_verif_case(NAME verif_wishbone_64_network_${network} LAYER negative TIER focused
    TIMEOUT 180 FEATURES wishbone width ci PROCESSORS 4 MEMORY_MB 2560
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_widths.py --cli $<TARGET_FILE:nocloom_cli>
      --param network=${network} --negative --jobs 4 --processors 4)
  nocloom_test_memory(2560 verif_wishbone_64_network_${network})
endforeach()
# Narrow reads into a 64-bit tagged target beside a 32-bit tagged target.
nocloom_verif_case(NAME verif_wishbone_tagged_narrow LAYER rtl TIER focused TIMEOUT 300
  FEATURES wishbone width ci MEMORY_MB 1024 CONTRACTS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_tagged_narrow.py
    --cli $<TARGET_FILE:nocloom_cli>)

nocloom_verif_case(NAME verif_wishbone_configuration LAYER config TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_wishbone.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_wishbone_checker LAYER unit TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_check.py)
nocloom_test_memory(2560 verif_wishbone_checker)
nocloom_verif_case(NAME verif_wishbone_pipelined LAYER rtl TIER focused TIMEOUT 600
  FEATURES wishbone ci MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_pipelined.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_test_memory(2560 verif_wishbone_pipelined)
nocloom_verif_case(NAME verif_wishbone_pipelined_negative LAYER negative TIER release TIMEOUT 600
  FEATURES wishbone PROCESSORS 3 MEMORY_MB 6144
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_pipelined.py --cli $<TARGET_FILE:nocloom_cli>
    --negative --jobs 3 --processors 3)
nocloom_test_memory(7680 verif_wishbone_pipelined_negative)
nocloom_verif_case(NAME verif_wishbone_pipelined_short_faults LAYER negative TIER focused TIMEOUT 180
  FEATURES wishbone ci PROCESSORS 3 MEMORY_MB 6144
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.W.UNSTROBED_ZERO
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_pipelined.py --cli $<TARGET_FILE:nocloom_cli>
    --negative --jobs 3 --processors 3 --param short=true)
nocloom_test_memory(7680 verif_wishbone_pipelined_short_faults)
nocloom_verif_case(NAME verif_wishbone_pipelined_checker LAYER unit TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_pipelined_check.py)
nocloom_test_memory(2560 verif_wishbone_pipelined_checker)
nocloom_verif_case(NAME verif_wishbone_pipelined_configuration LAYER config TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_wishbone_pipelined.py
    --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_tilelink_gate LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink clock_gating ci MEMORY_MB 1024
  CONTRACTS TL.ACCESS AXI.CLOCK.GATE
  COMMAND ${Python3_EXECUTABLE} ${NLV_CASES}/tilelink_gate.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_test_memory(3584 verif_tilelink_gate)

foreach(scenario IN ITEMS single flood)
  nocloom_verif_case(NAME verif_tilelink_arbitration_${scenario} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink arbiter ci MEMORY_MB 1024
    CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${NLV_CASES}/tilelink_arbitration.py
      --cli $<TARGET_FILE:nocloom_cli> --scenario ${scenario})
  nocloom_test_memory(3584 verif_tilelink_arbitration_${scenario})
endforeach()

# Each maximum uses a separate network and work directory.
nocloom_verif_case(NAME verif_tilelink_uh_target LAYER rtl TIER release TIMEOUT 600
  PROCESSORS 4 FEATURES tilelink MEMORY_MB 2048
  CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target.py
    --case ${NLV_CASES}/tilelink_uh_target.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_tb.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target --all-maxima
    --jobs 4)
nocloom_verif_case(NAME verif_tilelink_uh_target_single_maximum LAYER rtl TIER focused TIMEOUT 180
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target.py
    --case ${NLV_CASES}/tilelink_uh_target.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_tb.svh
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_single_maximum --capacity 1 --maximum 1024)
nocloom_test_memory(3584 verif_tilelink_uh_target_single_maximum)
foreach(capacity IN ITEMS 1 3)
  nocloom_verif_case(NAME verif_tilelink_uh_target_wrap_${capacity} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target.py
      --case ${NLV_CASES}/tilelink_uh_target.py
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_tb.svh
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_wrap_${capacity}
      --capacity ${capacity} --maximum 4 --wrap-regression)
  nocloom_test_memory(3584 verif_tilelink_uh_target_wrap_${capacity})
endforeach()
nocloom_verif_case(NAME verif_tilelink_uh_target_contexts LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target.py
    --case ${NLV_CASES}/tilelink_uh_target.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_tb.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_contexts
    --maximum 64 --capacity 3)
nocloom_test_memory(3584 verif_tilelink_uh_target_contexts)
nocloom_verif_case(NAME verif_tilelink_uh_target_high_address LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink MEMORY_MB 2048
  CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target.py
    --case ${NLV_CASES}/tilelink_uh_target.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_tb.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_high --high-address)
nocloom_test_memory(3584 verif_tilelink_uh_target_high_address)

# TL-UH target packet contexts under seeded AXI4 tapes of several IDs. Each
# sweep entry runs five seeds on one build.
set(uh_interleave ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_interleave.py
  --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_interleave_tb.svh --cli $<TARGET_FILE:nocloom_cli>)
set(uh_interleave_case ${uh_interleave} --case ${NLV_CASES}/tilelink_uh_target_interleave.py)
nocloom_verif_case(NAME verif_tilelink_uh_target_interleave LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${uh_interleave_case} --batches 2 --seeds 1,2)
nocloom_test_memory(3584 verif_tilelink_uh_target_interleave)
nocloom_verif_case(NAME verif_tilelink_uh_target_miss LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${uh_interleave_case} --profile miss --other --batches 2 --seeds 1)
nocloom_test_memory(3584 verif_tilelink_uh_target_miss)
foreach(profile IN ITEMS interleave miss)
  set(uh_fault_args --batches 0)
  if(profile STREQUAL "miss")
    set(uh_fault_args --profile miss --other --batches 0)
  endif()
  nocloom_verif_case(NAME verif_tilelink_uh_target_${profile}_negative LAYER negative TIER focused
    TIMEOUT 300 FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
    COMMAND ${uh_interleave} --case ${NLV_CASES}/tilelink_uh_target_interleave_negative.py
      --negative ${uh_fault_args})
  nocloom_test_memory(3584 verif_tilelink_uh_target_${profile}_negative)
endforeach()
# width:contexts:message bytes, then width:contexts:default target for the
# decode miss tapes beside a second target.
foreach(shape IN ITEMS 128:3:1024 128:16:1024 128:1:1024 128:3:4096 128:16:4096 128:16:64
    64:3:1024 32:3:1024 128:3:t 128:3:q 128:3:auto 128:16:t 128:1:t 32:3:t)
  string(REPLACE ":" ";" uh_shape "${shape}")
  list(GET uh_shape 0 uh_width)
  list(GET uh_shape 1 uh_contexts)
  list(GET uh_shape 2 uh_last)
  if(uh_last MATCHES "^[0-9]+$")
    set(uh_name interleave_w${uh_width}_k${uh_contexts}_m${uh_last})
    set(uh_args --maximum ${uh_last})
  else()
    set(uh_name miss_w${uh_width}_k${uh_contexts}_${uh_last})
    set(uh_args --profile miss --other --default ${uh_last})
  endif()
  foreach(seeds IN ITEMS 1-5 6-10 11-15 16-20)
    string(REPLACE "-" "_" uh_seeds "${seeds}")
    nocloom_verif_case(NAME verif_tilelink_uh_target_${uh_name}_s${uh_seeds} LAYER rtl TIER focused
      TIMEOUT 600 FEATURES tilelink MEMORY_MB 2048 CONTRACTS TL.ACCESS
      COMMAND ${uh_interleave_case} --width ${uh_width} --capacity ${uh_contexts} ${uh_args}
        --seeds ${seeds})
  endforeach()
endforeach()
# A TL-UH target behind gated endpoints in another clock domain: three pool
# sizes, every endpoint gating mode and sixteen clock pairs. Each half of a
# sweep holds two pairs of every ratio class. Each sweep uses its own work
# directory, so the release scheduler can run several at once.
set(NLV_UH_GATED ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_gating.py
  --cli $<TARGET_FILE:nocloom_cli> --env ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_env.svh)
set(NLV_UH_GATING ${NLV_UH_GATED} --case ${NLV_CASES}/tilelink_uh_target_gating.py
  --scenario ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_gating.svh)
nocloom_verif_case(NAME verif_tilelink_uh_target_gating LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink cdc ci MEMORY_MB 1024 CONTRACTS TL.ACCESS AXI.CLOCK.GATE
  COMMAND ${NLV_UH_GATING} --network k3 --mode independent --pairs 1,6,9,13 --all-classes)
nocloom_test_memory(3584 verif_tilelink_uh_target_gating)
nocloom_verif_case(NAME verif_tilelink_uh_target_gating_faults LAYER negative TIER focused TIMEOUT 300
  FEATURES tilelink cdc ci MEMORY_MB 1024 CONTRACTS TL.ACCESS AXI.CLOCK.GATE
  COMMAND ${NLV_UH_GATING} --network k3 --mode independent --pairs 12 --negative
    --fixture $<TARGET_FILE:nocloom_verif_fixture>)
nocloom_test_memory(3584 verif_tilelink_uh_target_gating_faults)
foreach(network IN ITEMS k1 k3 k16)
  foreach(mode IN ITEMS independent combined transport)
    foreach(half IN ITEMS even odd)
      set(uh_pairs 0,2,4,6,8,10,12,14 --seeds 1)
      if(half STREQUAL "odd")
        set(uh_pairs 1,3,5,7,9,11,13,15 --seeds 2)
      endif()
      set(uh_name verif_tilelink_uh_target_gating_${network}_${mode}_${half})
      set(uh_limit 600)
      if(network STREQUAL "k16")
        set(uh_limit 1500 TIMEOUT_REASON "Eight clock pairs of the 16-context network")
      endif()
      nocloom_verif_case(NAME ${uh_name} LAYER rtl TIER release TIMEOUT ${uh_limit}
        FEATURES tilelink cdc MEMORY_MB 2048 CONTRACTS TL.ACCESS AXI.CLOCK.GATE
        COMMAND ${NLV_UH_GATING} --network ${network} --mode ${mode} --pairs ${uh_pairs}
          --all-classes)
    endforeach()
  endforeach()
endforeach()
# Long runs of the same target with more requests in flight than contexts and
# bounded stalls on every channel. Each release configuration runs 20 seeds of
# 200000 clock cycles. Each entry runs five seeds at one clock pair and uses a
# separate work directory.
set(NLV_UH_SOAK ${NLV_UH_GATED} --case ${NLV_CASES}/tilelink_uh_target_soak.py
  --scenario ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_target_soak.svh)
nocloom_verif_case(NAME verif_tilelink_uh_target_soak LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink cdc ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${NLV_UH_SOAK} --network k3 --mode independent --pairs 0,1 --seeds 1
    --plus GOAL=12000 --plus LONG=12)
nocloom_test_memory(3584 verif_tilelink_uh_target_soak)
nocloom_verif_case(NAME verif_tilelink_uh_target_soak_faults LAYER negative TIER focused TIMEOUT 300
  FEATURES tilelink cdc ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${NLV_UH_SOAK} --network k3 --mode independent --pairs 0 --seeds 1 --negative
    --plus GOAL=30000 --fixture $<TARGET_FILE:nocloom_verif_fixture>)
nocloom_test_memory(3584 verif_tilelink_uh_target_soak_faults)
foreach(config IN ITEMS k1:transport k3:combined k16:independent k3:off k16:off)
  string(REPLACE ":" ";" uh_config "${config}")
  list(GET uh_config 0 network)
  list(GET uh_config 1 mode)
  set(uh_domain "")
  if(mode STREQUAL "off")
    set(uh_domain --single-domain)
  endif()
  foreach(part IN ITEMS 0 1 2 3)
    math(EXPR uh_first "${part} * 5 + 1")
    math(EXPR uh_last "${part} * 5 + 5")
    set(uh_seeds "")
    foreach(seed RANGE ${uh_first} ${uh_last})
      list(APPEND uh_seeds ${seed})
    endforeach()
    list(JOIN uh_seeds "," uh_seeds)
    set(uh_name verif_tilelink_uh_target_soak_${network}_${mode}_${part})
    nocloom_verif_case(NAME ${uh_name} LAYER rtl TIER release TIMEOUT 3000
      TIMEOUT_REASON "Five seeds of 200000 clock cycles each"
      FEATURES tilelink cdc MEMORY_MB 2048 CONTRACTS TL.ACCESS
      COMMAND ${NLV_UH_SOAK} --network ${network} --mode ${mode} ${uh_domain} --pairs ${part}
        --seeds ${uh_seeds} --plus GOAL=200000 --run-timeout 1500)
  endforeach()
endforeach()
foreach(pair IN ITEMS tl_ul:tl_ul tl_ul:axi4 axi4:tl_ul tl_ul:apb4 apb4:tl_ul tl_ul:ahb_lite ahb_lite:tl_ul)
  string(REPLACE ":" ";" ends "${pair}")
  list(GET ends 0 source)
  list(GET ends 1 target)
  nocloom_verif_case(NAME verif_tilelink_${source}_${target} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink MEMORY_MB 1024
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO TL.ACCESS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/tilelink.py --cli $<TARGET_FILE:nocloom_cli>
      --param source=${source} --param target=${target})
  nocloom_test_memory(3584 verif_tilelink_${source}_${target})
endforeach()
# A 64-bit TileLink endpoint against every protocol, the other endpoint 32 or 64 bits wide.
foreach(entry IN ITEMS tl_ul:tl_ul:64 tl_ul:axi4:32 tl_ul:axi4:64 axi4:tl_ul:32 axi4:tl_ul:64
    tl_ul:apb4:32 apb4:tl_ul:32 tl_ul:ahb_lite:32 tl_ul:ahb_lite:64 ahb_lite:tl_ul:32
    ahb_lite:tl_ul:64)
  string(REPLACE ":" ";" ends "${entry}")
  list(GET ends 0 source)
  list(GET ends 1 target)
  list(GET ends 2 other)
  set(name verif_tilelink64_${source}_${target}_${other})
  nocloom_verif_case(NAME ${name} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink width ci MEMORY_MB 1024
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO TL.ACCESS
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/tilelink.py --cli $<TARGET_FILE:nocloom_cli>
      --param source=${source} --param target=${target} --param width=64 --param other=${other})
  nocloom_test_memory(3584 ${name})
endforeach()
nocloom_verif_case(NAME verif_tilelink_cdc LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink cdc MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO TL.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/tilelink.py --cli $<TARGET_FILE:nocloom_cli> --param cdc=1)
set_tests_properties(verif_tilelink_cdc PROPERTIES LABELS "rtl;focused;tilelink;cdc;ci")
nocloom_test_memory(3584 verif_tilelink_cdc)

foreach(protocol IN ITEMS tl_ul tl_uh)
  foreach(network IN ITEMS 32 64)
    nocloom_verif_case(NAME verif_tilelink_widths_${protocol}_${network} LAYER negative TIER focused
      TIMEOUT 120 FEATURES tilelink width ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_widths.py
        --case ${NLV_CASES}/tilelink_widths.py --bench ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_widths.svh
        --cli $<TARGET_FILE:nocloom_cli> --protocol ${protocol} --network ${network})
  endforeach()
endforeach()
foreach(group IN ITEMS fields options source_limits target_limits small_capacity
    capacity_9_10 capacity_11_12 capacity_13_14 capacity_15_16 clocked_targets)
  nocloom_verif_case(NAME verif_tilelink_config_${group} LAYER config TIER quick TIMEOUT 120
    FEATURES tilelink MEMORY_MB 512
    COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_tilelink.py --group ${group})
endforeach()
nocloom_verif_case(NAME verif_tilelink_negative LAYER negative TIER focused TIMEOUT 300
  FEATURES tilelink MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_negative.py
    --peer ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_peer_tb.sv
    --case ${NLV_CASES}/tilelink.py --cli $<TARGET_FILE:nocloom_cli> --negative)
set_tests_properties(verif_tilelink_negative PROPERTIES LABELS "negative;focused;tilelink;ci")
nocloom_test_memory(3584 verif_tilelink_negative)

nocloom_verif_case(NAME verif_tilelink_source16 LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO TL.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/tilelink.py --cli $<TARGET_FILE:nocloom_cli>
    --param source_width=16)
nocloom_test_memory(3584 verif_tilelink_source16)

nocloom_verif_case(NAME verif_tilelink_source0 LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink MEMORY_MB 1024
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO TL.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/tilelink.py --cli $<TARGET_FILE:nocloom_cli>
    --param source_width=0)
nocloom_test_memory(3584 verif_tilelink_source0)

nocloom_verif_case(NAME verif_tilelink_uh_ingress LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh
    --axi-check ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_axi_check.sv)
nocloom_test_memory(3584 verif_tilelink_uh_ingress)

nocloom_verif_case(NAME verif_tilelink_uh_long LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 1
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh)
nocloom_test_memory(3584 verif_tilelink_uh_long)

foreach(variant IN ITEMS sizes width64 cdc128 source0 source16)
  set(uh_args "")
  if(variant STREQUAL "sizes")
    set(uh_args --all-maxima)
  elseif(variant STREQUAL "width64")
    set(uh_args --maximum 4096 --target-width 64)
  elseif(variant STREQUAL "cdc128")
    set(uh_args --maximum 4096 --target-width 128 --cdc)
  elseif(variant STREQUAL "source0")
    set(uh_args --maximum 4096 --source-width 0 --slots 1)
  elseif(variant STREQUAL "source16")
    set(uh_args --source-width 16 --sink-width 16)
  endif()
  nocloom_verif_case(NAME verif_tilelink_uh_${variant} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
      --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh ${uh_args})
  nocloom_test_memory(3584 verif_tilelink_uh_${variant})
endforeach()

nocloom_verif_case(NAME verif_tilelink_uh_order LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1536 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_stress.svh)
nocloom_test_memory(3584 verif_tilelink_uh_order)

foreach(variant IN ITEMS consecutive consecutive_order oversize)
  set(uh_args --back-to-back)
  if(variant STREQUAL "consecutive_order")
    list(APPEND uh_args --maximum 4096 --slots 8
      --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_stress.svh)
  elseif(variant STREQUAL "oversize")
    set(uh_args --all-maxima --oversize)
  endif()
  nocloom_verif_case(NAME verif_tilelink_uh_${variant} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink ci MEMORY_MB 1536 CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
      --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh ${uh_args})
  nocloom_test_memory(3584 verif_tilelink_uh_${variant})
endforeach()

nocloom_verif_case(NAME verif_tilelink_uh_fairness LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_fairness.svh)
nocloom_test_memory(3584 verif_tilelink_uh_fairness)

nocloom_verif_case(NAME verif_tilelink_uh_fairness_wrap LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 3
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_fairness_wrap.svh)
nocloom_test_memory(3584 verif_tilelink_uh_fairness_wrap)

nocloom_verif_case(NAME verif_tilelink_uh_narrow LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_narrow.svh)
set_tests_properties(verif_tilelink_uh_narrow PROPERTIES RESOURCE_LOCK tilelink)

nocloom_verif_case(NAME verif_tilelink_uh_pool LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 4 --target-outstanding 8 --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --pool ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_pool_monitor.svh
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_pool.svh)
set_tests_properties(verif_tilelink_uh_pool PROPERTIES RESOURCE_LOCK tilelink)

nocloom_verif_case(NAME verif_tilelink_uh_pool_ingress LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1536 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8 --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --pool ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_pool_monitor.svh
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh)
set_tests_properties(verif_tilelink_uh_pool_ingress PROPERTIES RESOURCE_LOCK tilelink)

nocloom_verif_case(NAME tilelink_uh_pool_formal LAYER formal TIER formal TIMEOUT 1200
  TIMEOUT_REASON "Bounded pool checks and reachability covers of a generated network"
  FEATURES tilelink MEMORY_MB 4096
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_pool_formal.py ${NLV_FIXTURE})

nocloom_verif_case(NAME verif_tilelink_uh_admission LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_admission.svh)
nocloom_test_memory(3584 verif_tilelink_uh_admission)

nocloom_verif_case(NAME verif_tilelink_uh_concurrent LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_concurrent.svh)
nocloom_test_memory(3584 verif_tilelink_uh_concurrent)

nocloom_verif_case(NAME verif_tilelink_uh_mask LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_mask.svh)
nocloom_test_memory(3584 verif_tilelink_uh_mask)

foreach(variant IN ITEMS windows tail_miss)
  set(uh_args --windows 4)
  if(variant STREQUAL "tail_miss")
    list(APPEND uh_args --miss-last)
  endif()
  nocloom_verif_case(NAME verif_tilelink_uh_${variant} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
      --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
      --maximum 4096 --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh ${uh_args})
  nocloom_test_memory(3584 verif_tilelink_uh_${variant})
endforeach()

nocloom_verif_case(NAME verif_tilelink_uh_tl_ul LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --target-protocol tl_ul
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh)
nocloom_test_memory(3584 verif_tilelink_uh_tl_ul)

nocloom_verif_case(NAME verif_wishbone_bursts LAYER rtl TIER focused TIMEOUT 600
  FEATURES wishbone ci MEMORY_MB 2048
  CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO WB.BURST.SEQUENCE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_bursts.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_test_memory(2560 verif_wishbone_bursts)
nocloom_verif_case(NAME verif_wishbone_bursts_checker LAYER unit TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_bursts_check.py)
nocloom_test_memory(2560 verif_wishbone_bursts_checker)
foreach(family IN ITEMS source width backpressure banks)
  set(wb_bursts_run ${NLV_RUN})
  set(wb_bursts_param --param family=${family})
  if(family STREQUAL "source")
    set(wb_bursts_run ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_bursts_source.py)
    set(wb_bursts_param "")
  endif()
  nocloom_verif_case(NAME verif_wishbone_bursts_${family} LAYER rtl TIER focused TIMEOUT 600
    FEATURES wishbone MEMORY_MB 2048
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO WB.BURST.SEQUENCE
    COMMAND ${wb_bursts_run} --case ${NLV_CASES}/wishbone_bursts.py ${wb_bursts_param}
      --cli $<TARGET_FILE:nocloom_cli>)
  nocloom_test_memory(2560 verif_wishbone_bursts_${family})
endforeach()
set_property(TEST verif_wishbone_bursts_source APPEND PROPERTY LABELS ci)
nocloom_verif_case(NAME verif_wishbone_bursts_timeout LAYER rtl TIER focused TIMEOUT 600
  FEATURES wishbone ci MEMORY_MB 2048
  CONTRACTS AXI.TIMEOUT.EXACT AXI.ERR.READ_ZERO WB.BURST.SEQUENCE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_bursts_timeout.py --cli $<TARGET_FILE:nocloom_cli>)
nocloom_verif_case(NAME verif_wishbone_bursts_configuration LAYER config TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_wishbone_bursts.py)
foreach(family IN ITEMS throughput banks backpressure)
  nocloom_verif_case(NAME verif_wishbone_bursts_unit_${family} LAYER unit TIER focused TIMEOUT 300
    FEATURES wishbone MEMORY_MB 2048
    CONTRACTS AXI.ROUTE.LOCAL_OFFSET AXI.ERR.READ_ZERO WB.BURST.SEQUENCE
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_bursts_unit.py
      ${NLV_FIXTURE} --family ${family})
  nocloom_test_memory(2560 verif_wishbone_bursts_unit_${family})
endforeach()
nocloom_verif_case(NAME verif_wishbone_bursts_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES wishbone ci MEMORY_MB 2048
  CONTRACTS WB.BURST.SEQUENCE AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_bursts.py --cli $<TARGET_FILE:nocloom_cli> --negative)
nocloom_test_memory(2560 verif_wishbone_bursts_negative)
nocloom_verif_case(NAME verif_wishbone_bursts_source_negative LAYER negative TIER focused TIMEOUT 600
  FEATURES wishbone MEMORY_MB 2048
  CONTRACTS WB.BURST.SEQUENCE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/wishbone_bursts.py --param family=source
    --cli $<TARGET_FILE:nocloom_cli> --negative)
nocloom_test_memory(2560 verif_wishbone_bursts_source_negative)
nocloom_verif_case(NAME verif_wishbone_bursts_formal LAYER formal TIER formal TIMEOUT 600
  FEATURES wishbone MEMORY_MB 4096
  CONTRACTS WB.BURST.SEQUENCE WB.BUFFER.CREDIT
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_bursts_formal.py ${NLV_FIXTURE})
nocloom_test_memory(2560 verif_wishbone_bursts_formal)
nocloom_verif_case(NAME verif_wishbone_bursts_peer LAYER unit TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_bursts_peer.py)
nocloom_test_memory(2560 verif_wishbone_bursts_peer)
nocloom_verif_case(NAME verif_wishbone_bursts_bytes LAYER structure TIER focused TIMEOUT 180
  FEATURES wishbone ci MEMORY_MB 1024
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_bursts_bytes.py
    --cli $<TARGET_FILE:nocloom_cli>)


nocloom_verif_case(NAME packet_lengths_transactions LAYER rtl TIER focused TIMEOUT 600
  FEATURES ci packet_lengths MEMORY_MB 2048 CONTRACTS AXI.ROUTE.LOCAL_OFFSET
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/packet_lengths.py
    --fixture $<TARGET_FILE:nocloom_packet_lengths_fixture>
    --case ${NLV_CASES}/packet_lengths.py)
set_tests_properties(packet_lengths_transactions PROPERTIES
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1024 packet_lengths_transactions)

nocloom_verif_case(NAME verif_tilelink_uh_configuration LAYER config TIER focused TIMEOUT 180
  FEATURES tilelink ci MEMORY_MB 512
  COMMAND ${NLV_CONFIG} --case ${NLV_CASES}/config_tilelink_uh.py)

nocloom_verif_case(NAME verif_tilelink_uh_negative LAYER negative TIER release TIMEOUT 600
  FEATURES tilelink MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_negative.py
    --case ${NLV_CASES}/tilelink_uh_negative.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_stress.svh)
nocloom_test_memory(3584 verif_tilelink_uh_negative)
nocloom_verif_case(NAME verif_tilelink_uh_selected_faults LAYER negative TIER focused TIMEOUT 180
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_negative.py
    --case ${NLV_CASES}/tilelink_uh_negative.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_b_independence.svh
    --maximum 8)
nocloom_test_memory(3584 verif_tilelink_uh_selected_faults)

foreach(gate IN ITEMS independent combined)
  nocloom_verif_case(NAME verif_tilelink_uh_idle_${gate} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
      --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
      --maximum 4096 --slots 8 --gating ${gate} --fixture $<TARGET_FILE:nocloom_verif_fixture>
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
      --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_idle.svh)
  nocloom_test_memory(3584 verif_tilelink_uh_idle_${gate})
endforeach()

nocloom_verif_case(NAME verif_tilelink_uh_hint LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
    --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
    --maximum 4096 --slots 8
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_regression_tb.svh
    --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_hint.svh)
nocloom_test_memory(3584 verif_tilelink_uh_hint)

nocloom_verif_case(NAME verif_tilelink_uh_checker LAYER unit TIER focused TIMEOUT 180
  FEATURES tilelink ci MEMORY_MB 512
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_check.py)

foreach(protocol IN ITEMS apb4 ahb_lite wishbone)
  nocloom_verif_case(NAME verif_tilelink_uh_${protocol} LAYER rtl TIER focused TIMEOUT 300
    FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh.py
      --case ${NLV_CASES}/tilelink_uh.py --cli $<TARGET_FILE:nocloom_cli>
      --target-protocol ${protocol} --bus-model ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_buses.py
      --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_ingress_tb.svh
      --extra ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_bus_errors.svh)
  nocloom_test_memory(3584 verif_tilelink_uh_${protocol})
endforeach()

nocloom_verif_case(NAME verif_tilelink_uh_target_capacity LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_capacity.py
    --case ${CMAKE_CURRENT_SOURCE_DIR}/cases/tilelink_uh_target.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_capacity_tb.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_capacity)
nocloom_test_memory(3584 verif_tilelink_uh_target_capacity)

nocloom_verif_case(NAME verif_tilelink_ul_target_capacity LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_capacity.py --ul
    --case ${NLV_CASES}/tilelink_uh_target.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_capacity_tb.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ul_target_capacity)
nocloom_test_memory(3584 verif_tilelink_ul_target_capacity)

nocloom_verif_case(NAME verif_tilelink_ul_timeout LAYER rtl TIER focused TIMEOUT 90
  FEATURES tilelink timeout ci MEMORY_MB 1024 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_ul_timeout.py
    --case ${NLV_CASES}/tilelink_ul_timeout.py --cli $<TARGET_FILE:nocloom_cli>)
# Write blocks without strobes make no message at one to four contexts.
nocloom_verif_case(NAME verif_tilelink_ul_zero_strobes LAYER rtl TIER focused TIMEOUT 300
  FEATURES tilelink ci MEMORY_MB 1024 CONTRACTS AXI.W.UNSTROBED_ZERO TL.ACCESS
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/tilelink_ul_zero_strobes.py
    --cli $<TARGET_FILE:nocloom_cli>)

nocloom_verif_case(NAME verif_target_id_pool LAYER rtl TIER focused TIMEOUT 180
  FEATURES axi4 ci MEMORY_MB 1024 CONTRACTS AXI.TARGET.R_INTERLEAVE
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/target_id_pool.py
    --case ${NLV_CASES}/target_id_pool.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_target_id_pool.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/target_id_pool)
nocloom_test_memory(3584 verif_target_id_pool)

# Target error responses through each outlet form: every form with one burst in flight at the
# source, three with four, and the other ID policies on the cut form.
foreach(entry IN ITEMS cut:pooled:1 cut_alone:pooled:1 up:pooled:1 up_alone:pooled:1
    same:pooled:1 same_alone:pooled:1 split:pooled:1 split_alone:pooled:1 net64:pooled:1
    cut:pooled:4 split:pooled:4 up:pooled:4 cut:automatic:4 cut:fields:4 cut:folded:4)
  string(REPLACE ":" ";" fields "${entry}")
  list(GET fields 0 form)
  list(GET fields 1 policy)
  list(GET fields 2 outstanding)
  nocloom_verif_case(NAME verif_target_id_errors_${form}_${policy}_${outstanding} LAYER rtl
    TIER focused TIMEOUT 300 FEATURES axi4 width ci MEMORY_MB 1024
    CONTRACTS AXI.MERGE.SEVERITY AXI.ERR.READ_ZERO
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/target_id_errors.py --param form=${form}
      --param policy=${policy} --param outstanding=${outstanding} --cli $<TARGET_FILE:nocloom_cli>)
endforeach()

nocloom_verif_case(NAME verif_wishbone_target_capacity LAYER rtl TIER focused TIMEOUT 300
  FEATURES wishbone ci MEMORY_MB 2048 CONTRACTS WB.PIPELINED.CREDIT
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/wishbone_target_capacity.py
    --case ${NLV_CASES}/wishbone_target_capacity.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_wishbone_target_capacity.svh
    --blocked-bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_wishbone_target_blocked.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/wishbone_target_capacity)
nocloom_test_memory(3584 verif_wishbone_target_capacity)

nocloom_verif_case(NAME verif_tilelink_uh_target_large LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_large.py
    --case ${NLV_CASES}/tilelink_uh_large.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_large_tb.svh
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_large)
nocloom_test_memory(3584 verif_tilelink_uh_target_large)

nocloom_verif_case(NAME verif_tilelink_uh_target_matrix LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_large.py
    --case ${NLV_CASES}/tilelink_uh_large.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_matrix_tb.svh --mode matrix
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_matrix)
nocloom_test_memory(3584 verif_tilelink_uh_target_matrix)

nocloom_verif_case(NAME verif_tilelink_uh_target_segments LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_large.py
    --case ${NLV_CASES}/tilelink_uh_large.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_segments_tb.svh --mode segments
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_segments)
nocloom_test_memory(3584 verif_tilelink_uh_target_segments)

nocloom_verif_case(NAME verif_tilelink_uh_target_bridge LAYER rtl TIER focused TIMEOUT 600
  FEATURES tilelink ci MEMORY_MB 2048 CONTRACTS TL.ACCESS
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_large.py
    --case ${NLV_CASES}/tilelink_uh_large.py
    --bench ${CMAKE_CURRENT_SOURCE_DIR}/sv/nlv_tl_uh_bridge_tb.svh --mode bridge
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/uh_target_bridge)
nocloom_test_memory(3584 verif_tilelink_uh_target_bridge)

# Wide transport words (64-byte and 128-byte nodes and links).
foreach(entry IN ITEMS
    "matrix|axi4 apb width ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO APB.TARGET.ACCESS"
    "separate|axi4 apb width ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO APB.TARGET.ACCESS AXI.PATHS.SEPARATE"
    "mixed|axi4 apb width ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO APB.TARGET.ACCESS AXI.PATHS.SEPARATE"
    "parity|axi4 apb width ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO APB.TARGET.ACCESS"
    "crossings_137|axi4 apb width cdc ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO APB.TARGET.ACCESS AXI.CDC.CROSSING AXI.PIPE.SLOTS"
    "crossings_250|axi4 apb width cdc ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO APB.TARGET.ACCESS AXI.CDC.CROSSING AXI.PIPE.SLOTS"
    "axi3|axi3 axi4 width ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO AXI.OUTLET.FRAMING"
    "axi5_offpath|axi4 axi5 width ci|AXI.ROUTE.LOCAL_OFFSET AXI.WIDTH.ENDPOINT AXI.MERGE.SEVERITY AXI.ERR.UNMAPPED_DECERR AXI.ERR.READ_ZERO AXI.W.UNSTROBED_ZERO")
  string(REPLACE "|" ";" fields "${entry}")
  list(GET fields 0 ww_mode)
  list(GET fields 1 ww_features)
  list(GET fields 2 ww_contracts)
  separate_arguments(ww_features)
  separate_arguments(ww_contracts)
  nocloom_verif_case(NAME verif_wide_words_${ww_mode} LAYER rtl TIER focused TIMEOUT 600
    FEATURES ${ww_features} MEMORY_MB 2048 CONTRACTS ${ww_contracts}
    COMMAND ${NLV_RUN} --case ${NLV_CASES}/wide_words.py --param mode=${ww_mode}
      --cli $<TARGET_FILE:nocloom_cli>)
endforeach()

# Narrow WRAP writes cut at their start word beside reads, with separate read and write paths.
nocloom_verif_case(NAME verif_separate_narrow_wrap LAYER rtl TIER focused TIMEOUT 300 PROCESSORS 4
  FEATURES axi4 width outstanding ci MEMORY_MB 2048 CONTRACTS AXI.PATHS.SEPARATE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/separate_narrow_wrap.py --cli $<TARGET_FILE:nocloom_cli>
    --jobs 4)
nocloom_verif_case(NAME verif_separate_narrow_wrap_gaps LAYER rtl TIER release TIMEOUT 300
  PROCESSORS 4 FEATURES axi4 width outstanding MEMORY_MB 2048 CONTRACTS AXI.PATHS.SEPARATE
  COMMAND ${NLV_RUN} --case ${NLV_CASES}/separate_narrow_wrap.py --param gaps=3+12
    --cli $<TARGET_FILE:nocloom_cli> --jobs 4)

# These short fault controls cover decode, write drain and mixed-width read framing.
set_property(TEST verif_subpage_destinations verif_axi4_timeout_write_drain
  verif_axi3_shared_wrap_read verif_axi4_mixed_wrap_read APPEND PROPERTY LABELS edit)

# Keep the full width, timing and seed sweeps available for the release run.
string(CONCAT NOCLOOM_RELEASE_PATTERN "^verif_("
  "graph_clocked_ratios.*|arbitration|install_examples|read_decode_packet_negative|response_runs.*|"
  "endpoint_widths_.*_negative|mixed_widths_.*_negative|axi4_width_cut_(256|512|1024)_32_negative|"
  "width_stress_.*1024(_negative)?|subpage_(graph|uniform|widths|packets|fixed)_negative|"
  "target_timeouts.*|ahb_outlet_(512|1024)_negative|ahb_wide_graph_negative|"
  "tilelink_uh_target_(interleave|miss)_w.*)$")
