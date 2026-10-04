find_package(Catch2 3.4.0...<4 CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_executable(nocloom_unit unit/core.cpp unit/message.cpp)
target_sources(nocloom_unit PRIVATE unit/switch_graph.cpp)
target_sources(nocloom_unit PRIVATE unit/connectivity.cpp)
add_test(NAME connectivity_structure COMMAND nocloom_unit "[connectivity]")
set_tests_properties(connectivity_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/width_adapter.cpp)
target_include_directories(nocloom_unit PRIVATE ${PROJECT_SOURCE_DIR}/cli)
target_compile_definitions(nocloom_unit PRIVATE NOCLOOM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_sources(nocloom_unit PRIVATE unit/multi_outstanding.cpp)
target_sources(nocloom_unit PRIVATE unit/target_id.cpp)
target_sources(nocloom_unit PRIVATE unit/exclusive.cpp)
add_test(NAME exclusive_structure COMMAND nocloom_unit "[exclusive]")
set_tests_properties(exclusive_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120 LABELS "unit;axi4")
add_test(NAME multi_outstanding_structure COMMAND nocloom_unit "[multi-outstanding]")
set_tests_properties(multi_outstanding_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120 LABELS "unit;axi4")
target_sources(nocloom_unit PRIVATE unit/lite_outstanding.cpp)
add_test(NAME lite_outstanding_structure COMMAND nocloom_unit "[lite-outstanding]")
set_tests_properties(lite_outstanding_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120 LABELS "unit;axi4")
target_sources(nocloom_unit PRIVATE unit/axi4_initiator.cpp)
add_test(NAME axi4_initiator_structure COMMAND nocloom_unit "[axi4-initiator]")
set_tests_properties(axi4_initiator_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 60 LABELS "unit;axi4-initiator")
target_link_libraries(nocloom_unit PRIVATE nocloom_io Catch2::Catch2WithMain Threads::Threads nlohmann_json::nlohmann_json)
target_include_directories(nocloom_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit)
add_test(NAME unit COMMAND nocloom_unit)
if(CMAKE_BUILD_TYPE MATCHES "^(Debug|)$")
  set(NOCLOOM_UNIT_TIMEOUT 1800)
else()
  set(NOCLOOM_UNIT_TIMEOUT 600)
endif()
set_tests_properties(unit PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT ${NOCLOOM_UNIT_TIMEOUT} LABELS "unit;quick")
add_test(NAME switch_graph COMMAND nocloom_unit "[switch-graph]")
set_tests_properties(switch_graph PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 30 LABELS "unit;switch-graph")
add_test(NAME width_adapter COMMAND nocloom_unit "[width-adapter]")
set_tests_properties(width_adapter PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 30 LABELS "unit;width-adapter")
add_test(NAME message_layout COMMAND nocloom_unit "[message]")
set_tests_properties(message_layout PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 30 LABELS "unit;message")
target_sources(nocloom_unit PRIVATE unit/async_fifo.cpp)
add_test(NAME async_fifo_structure COMMAND nocloom_unit "[async_fifo]")
set_tests_properties(async_fifo_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 120 LABELS "unit;cdc")
target_sources(nocloom_unit PRIVATE unit/related_clock.cpp unit/related_clock_public.cpp)
add_test(NAME related_clock_structure COMMAND nocloom_unit "[related-clock]")
set_tests_properties(related_clock_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 120 LABELS "unit;quick;cdc")
add_test(NAME related_clock_public_structure COMMAND nocloom_unit "[related-clock-public]")
set_tests_properties(related_clock_public_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 180 LABELS "unit;quick;cdc")
target_sources(nocloom_unit PRIVATE unit/axi4_outlet.cpp)
target_sources(nocloom_unit PRIVATE unit/axi4_width_cut.cpp)
add_test(NAME axi4_width_cut_structure COMMAND nocloom_unit "[axi4-width-cut]")
set_tests_properties(axi4_width_cut_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/converter_stages.cpp)
add_test(NAME converter_stages_structure COMMAND nocloom_unit "[converter-stages]")
set_tests_properties(converter_stages_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
add_test(NAME axi4_outlet_structure COMMAND nocloom_unit "[axi4-outlet]")
set_tests_properties(axi4_outlet_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/ahb_outlet.cpp)
add_test(NAME ahb_outlet_structure COMMAND nocloom_unit "[ahb-outlet]")
set_tests_properties(ahb_outlet_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/ahb_public.cpp)
add_test(NAME ahb_public_structure COMMAND nocloom_unit "[ahb-public]")
set_tests_properties(ahb_public_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/exchange_clocking.cpp)
add_test(NAME exchange_clocking COMMAND nocloom_unit "[exchange-clocking]")
set_tests_properties(exchange_clocking PROPERTIES TIMEOUT 180 LABELS "unit;quick;cdc")
target_sources(nocloom_unit PRIVATE unit/apb_burst_outlet.cpp)
add_test(NAME apb_burst_outlet_structure COMMAND nocloom_unit "[apb-burst-outlet]")
set_tests_properties(apb_burst_outlet_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/apb_burst_example.cpp)
add_test(NAME apb_burst_example_structure COMMAND nocloom_unit "[apb-burst-example]")
set_tests_properties(apb_burst_example_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/register_bank.cpp unit/log_bank_target.cpp
  unit/error_log.cpp)
add_test(NAME log_bank_access
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_bank_access.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/log_bank_access
    --case single --case parts --case audit32 --case sparse --case crossed)
set_tests_properties(log_bank_access PROPERTIES TIMEOUT 60
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 1
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
add_test(NAME log_bank_access_large
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_bank_access.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/log_bank_access_large
    --case chain32 --case chains --case logs64 --case domains)
set_tests_properties(log_bank_access_large PROPERTIES TIMEOUT 300
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;release" PROCESSORS 1
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
add_test(NAME register_bank_plan COMMAND nocloom_unit "[register-bank]")
set_tests_properties(register_bank_plan PROPERTIES TIMEOUT 120 LABELS "unit;focused")
add_test(NAME log_bank_target_plan COMMAND nocloom_unit "[log-bank]")
set_tests_properties(log_bank_target_plan PROPERTIES TIMEOUT 120 LABELS "unit;focused")
add_test(NAME error_log_plan COMMAND nocloom_unit "[error-log]")
set_tests_properties(error_log_plan PROPERTIES TIMEOUT 120 LABELS "unit;focused")
add_executable(nocloom_tree_topology_unit unit/tree_topology.cpp)
target_include_directories(nocloom_tree_topology_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_tree_topology_unit PRIVATE nocloom_core Catch2::Catch2WithMain)
add_test(NAME tree_topology_structure COMMAND nocloom_tree_topology_unit)
set_tests_properties(tree_topology_structure PROPERTIES TIMEOUT 60 LABELS "unit;topology")
add_test(NAME upsize_context_structure COMMAND nocloom_unit "[upsize-context]")
set_tests_properties(upsize_context_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
add_test(NAME apb_cadence_structure COMMAND nocloom_unit "[apb-cadence]")
set_tests_properties(apb_cadence_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
