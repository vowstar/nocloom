if(NOT NOCLOOM_BUILD_CONFIG OR NOT NOCLOOM_BUILD_CLI)
  message(FATAL_ERROR "Demo verification requires config and CLI targets")
endif()
find_package(Catch2 3.4.0...<4 CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
# CTest 3.28 runs the test that writes the resource specification first.
if(CMAKE_VERSION VERSION_LESS 3.28)
  message(FATAL_ERROR "The tests need CMake 3.28 or newer for memory reservations")
endif()
# A test that needs much memory under some simulation engine reserves it:
# RESOURCE_GROUPS "memory_mib:N". tests/resource_spec.py writes the capacity
# when CTest starts, so tests that together need more memory than the machine
# has wait for each other. See tests/SUITES.md.
set_property(GLOBAL PROPERTY NOCLOOM_TEST_MEMORY_LARGEST 0)
function(nocloom_test_memory mib)
  if(NOT mib MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "nocloom_test_memory: ${mib} is not a positive number of MiB")
  endif()
  foreach(test IN LISTS ARGN)
    set_property(TEST ${test} PROPERTY RESOURCE_GROUPS "memory_mib:${mib}")
    set_property(TEST ${test} APPEND PROPERTY FIXTURES_REQUIRED nocloom_test_memory)
  endforeach()
  get_property(largest GLOBAL PROPERTY NOCLOOM_TEST_MEMORY_LARGEST)
  if(mib GREATER largest)
    set_property(GLOBAL PROPERTY NOCLOOM_TEST_MEMORY_LARGEST ${mib})
  endif()
endfunction()
if(UNIX)
  add_test(NAME large_address_map_small_stack
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/large_address_maps.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/large_address_map_small_stack
      --count 4096 --stack-kib 1024)
  set_tests_properties(large_address_map_small_stack PROPERTIES TIMEOUT 90 LABELS "config;quick;ci")
endif()
add_test(NAME large_address_map_scaling
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/large_address_maps.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/large_address_map_scaling
    --count 16384 65536)
set_tests_properties(large_address_map_scaling PROPERTIES TIMEOUT 600 LABELS "config;release")
foreach(case IN ITEMS clock_domains no_crossing two_bit_selector two_port_selector
    case_collision shared_endpoint_name reserved_macro crossing crossing_two_bit crossing_reserved)
  add_test(NAME command_agreement_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/command_agreement.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/command_agreement_${case}
      --case ${case})
  set_tests_properties(command_agreement_${case} PROPERTIES TIMEOUT 150 LABELS "config;quick;ci")
endforeach()
foreach(first IN ITEMS read write lock oversize narrow)
  add_test(NAME ahb_reset_release_${first}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ahb_reset_release_bench.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/ahb_reset_release_${first}
      --first ${first})
  set_tests_properties(ahb_reset_release_${first} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
    LABELS "rtl;focused;ci"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(1024 ahb_reset_release_${first})
endforeach()
add_executable(nocloom_clamp_read_fixture clamp_read_fixture.cpp)
target_link_libraries(nocloom_clamp_read_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_clamp_read_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(nocloom_clamp_read_fixture PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
foreach(bits IN ITEMS 64 128)
  foreach(mode IN ITEMS 1 3 4)
    add_test(NAME axi4_clamp_refused_${bits}_${mode}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi4_clamp_refused_bench.py
        --fixture $<TARGET_FILE:nocloom_clamp_read_fixture>
        --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_clamp_refused_${bits}_${mode}
        --bits ${bits} --mode ${mode})
    set_tests_properties(axi4_clamp_refused_${bits}_${mode} PROPERTIES
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
      LABELS "rtl;focused;ci"
      ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
    nocloom_test_memory(1024 axi4_clamp_refused_${bits}_${mode})
  endforeach()
endforeach()
add_test(NAME exclusive_axi3_cache
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_cache.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_axi3_cache)
set_tests_properties(exclusive_axi3_cache PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_axi3_cache)
# A read that its target answers in several transfers, and a declared wait of that target.
add_test(NAME external_wait_held_read
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/external_wait_held_read.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/external_wait_held_read)
set_tests_properties(external_wait_held_read PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 900 LABELS "rtl;focused;ci")
nocloom_test_memory(1024 external_wait_held_read)

add_test(NAME exclusive_target_ids
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_target_ids.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_target_ids)
set_tests_properties(exclusive_target_ids PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_target_ids)

add_test(NAME exclusive_commit
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_commit.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_commit)
set_tests_properties(exclusive_commit PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_commit)

foreach(monitor IN ITEMS network shared wide)
  add_test(NAME exclusive_timeout_${monitor}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_timeout.py
      --monitor ${monitor}
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_timeout_${monitor})
  set_tests_properties(exclusive_timeout_${monitor} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 60 PROCESSORS 1
    LABELS "rtl;exclusive;focused;ci"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(3584 exclusive_timeout_${monitor})
endforeach()
add_test(NAME exclusive_read_order
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_read_order.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_read_order)
set_tests_properties(exclusive_read_order PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 4
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_read_order)
add_test(NAME exclusive_okay_read
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_okay_read.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_okay_read)
set_tests_properties(exclusive_okay_read PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 4
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_okay_read)
add_test(NAME exclusive_first_beat
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_first_beat.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_first_beat)
set_tests_properties(exclusive_first_beat PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 4
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_first_beat)
add_test(NAME exclusive_owner
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_owner.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_owner)
set_tests_properties(exclusive_owner PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_owner)
add_test(NAME exclusive_local_alias
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_alias.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_local_alias)
set_tests_properties(exclusive_local_alias PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_local_alias)
add_test(NAME exclusive_derived_owner
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_derived_owner.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_derived_owner)
set_tests_properties(exclusive_derived_owner PROPERTIES TIMEOUT 30 PROCESSORS 1
  LABELS "rtl;exclusive;edit"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(3584 exclusive_derived_owner)
add_test(NAME exclusive_packet_limits
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_limits.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_packet_limits)
set_tests_properties(exclusive_packet_limits PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_packet_limits)
add_test(NAME exclusive_merged_write
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/exclusive_merged_write.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_merged_write)
set_tests_properties(exclusive_merged_write PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 60 PROCESSORS 1
  LABELS "rtl;exclusive;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 exclusive_merged_write)
add_executable(nocloom_tilelink_uh_target_fixture tilelink_uh_target_fixture.cpp)
target_link_libraries(nocloom_tilelink_uh_target_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_tilelink_uh_target_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(nocloom_tilelink_uh_target_fixture PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
foreach(kind IN ITEMS selector endpoint write)
  add_test(NAME tilelink_uh_target_${kind}_formal
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_formal.py
      --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_${kind}_formal --kind ${kind} --all-maxima)
  set_tests_properties(tilelink_uh_target_${kind}_formal PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 6000 PROCESSORS 1
    LABELS "formal;focused")
  nocloom_test_memory(1280 tilelink_uh_target_${kind}_formal)
endforeach()
add_executable(nocloom_atomic_engine_fixture atomic_engine_fixture.cpp)
target_link_libraries(nocloom_atomic_engine_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_atomic_engine_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(nocloom_atomic_engine_fixture PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
add_test(NAME atomic_engine_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/atomic_engine_formal.py
    --fixture $<TARGET_FILE:nocloom_atomic_engine_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/atomic_engine_formal)
set_tests_properties(atomic_engine_formal PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 900 PROCESSORS 1
  LABELS "formal;axi5;focused")
nocloom_test_memory(2048 atomic_engine_formal)
add_test(NAME atomic_alu_lean
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/atomic_alu_lean.py
    --fixture $<TARGET_FILE:nocloom_atomic_engine_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/atomic_alu_lean)
set_tests_properties(atomic_alu_lean PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 1
  LABELS "formal;axi5;focused")
nocloom_test_memory(2048 atomic_alu_lean)
# Each pair proves its checks in sixteen groups, four at a time, with its own input directory.
foreach(kind IN ITEMS footprint errors)
  foreach(first IN ITEMS 4 16 64 256 1024 4096)
    set(name tilelink_uh_target_${kind}_formal)
    if(NOT first EQUAL 4)
      string(APPEND name "_m${first}")
    endif()
    set(maxima ${first})
    if(first LESS 4096)
      math(EXPR second "${first} * 2")
      list(APPEND maxima ${second})
    endif()
    add_test(NAME ${name}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_formal.py
        --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
        --work ${CMAKE_CURRENT_BINARY_DIR}/${name} --kind ${kind} --maxima ${maxima} --jobs 4)
    set_tests_properties(${name} PROPERTIES
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 4 LABELS "formal;focused")
  endforeach()
endforeach()
add_test(NAME tilelink_uh_target_contexts_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_contexts_formal.py
    --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_contexts_formal)
set_tests_properties(tilelink_uh_target_contexts_formal PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 1800 PROCESSORS 2
  LABELS "formal;focused")
nocloom_test_memory(1280 tilelink_uh_target_contexts_formal)
add_test(NAME tilelink_uh_target_ranges_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_contexts_formal.py
    --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_ranges_formal --capacity 16)
set_tests_properties(tilelink_uh_target_ranges_formal PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 1200 PROCESSORS 2
  LABELS "formal;focused")
nocloom_test_memory(1280 tilelink_uh_target_ranges_formal)
# Each pool size of the full packet maximum runs its tasks four at a time.
foreach(capacity IN ITEMS 2 3 4 16)
  add_test(NAME tilelink_uh_target_large_contexts_formal_c${capacity}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_contexts_formal.py
      --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_large_contexts_formal_c${capacity}
      --capacity ${capacity} --maximum 4096 --jobs 4)
  set_tests_properties(tilelink_uh_target_large_contexts_formal_c${capacity} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 4 LABELS "formal;focused")
  nocloom_test_memory(1536 tilelink_uh_target_large_contexts_formal_c${capacity})
endforeach()
# The nineteen networks simulate four at a time on the processors the entry reserves.
add_test(NAME tilelink_uh_target_contexts
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_contexts.py
    --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_contexts --jobs 4)
set_tests_properties(tilelink_uh_target_contexts PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 4
  LABELS "rtl;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(4352 tilelink_uh_target_contexts)
add_test(NAME tilelink_uh_target_ownership
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_ownership.py
    --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_ownership)
set_tests_properties(tilelink_uh_target_ownership PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 1
  LABELS "rtl;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3584 tilelink_uh_target_ownership)
add_test(NAME tilelink_uh_target_read_rotation
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_read_rotation.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_read_rotation)
set_tests_properties(tilelink_uh_target_read_rotation PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 60
  LABELS "rtl;edit")
nocloom_test_memory(3584 tilelink_uh_target_read_rotation)
foreach(kind IN ITEMS read_release read_random write_random)
  add_test(NAME tilelink_uh_target_${kind}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_ordering.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_${kind} --case ${kind})
  set_tests_properties(tilelink_uh_target_${kind} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
    LABELS "rtl;focused;ci"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(3584 tilelink_uh_target_${kind})
endforeach()
foreach(capacity IN ITEMS 1 3)
  add_test(NAME tilelink_uh_target_timeout_${capacity}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_timeout.py
      --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_tilelink_uh_target_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_timeout_${capacity}
      --capacity ${capacity})
  set_tests_properties(tilelink_uh_target_timeout_${capacity} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
    LABELS "rtl;focused;ci"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(3584 tilelink_uh_target_timeout_${capacity})
endforeach()
# A context watchdog counts slave waits only: network stalls stay quiet and slave stalls expire
# at the exact cycle. The long case keeps the 1024-cycle stalls. The negative case runs three
# contexts, then removes one watchdog term at a time.
foreach(kind IN ITEMS 1 2 16 long negative)
  set(watchdog_labels "rtl;focused;ci")
  set(watchdog_arguments --capacity ${kind})
  if(kind STREQUAL "long")
    set(watchdog_arguments --capacity 1 2 3 --cycles 1024 --stall 2500 --reproductions)
  elseif(kind STREQUAL "negative")
    set(watchdog_arguments --capacity 3 --negative
      --fixture $<TARGET_FILE:nocloom_verif_fixture>)
  elseif(NOT kind EQUAL 16)
    set(watchdog_labels "rtl;focused")
  endif()
  add_test(NAME tilelink_uh_target_watchdog_${kind}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_uh_target_watchdog.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_uh_target_watchdog_${kind}
      ${watchdog_arguments})
  set_tests_properties(tilelink_uh_target_watchdog_${kind} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 600 PROCESSORS 1
    LABELS "${watchdog_labels}"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(3584 tilelink_uh_target_watchdog_${kind})
endforeach()
foreach(kind IN ITEMS apb3 apb4 apb5 wb_classic wb_pipelined ahb_lite tl_ul
                      axi3 axi4 axi3_multi axi4_multi axi4_lite)
  add_test(NAME target_watchdog_${kind}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/target_watchdog.py
      --cli $<TARGET_FILE:nocloom_cli> --kind ${kind}
      --work ${CMAKE_CURRENT_BINARY_DIR}/target_watchdog_${kind})
  set_tests_properties(target_watchdog_${kind} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 40 PROCESSORS 1
    LABELS "rtl;focused;precommit" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
endforeach()
add_test(NAME target_dispatch_miss
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/target_dispatch_miss.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/target_dispatch_miss)
set_tests_properties(target_dispatch_miss PROPERTIES TIMEOUT 60 PROCESSORS 1
  LABELS "rtl;focused;quick;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
add_test(NAME target_dispatch_miss_arrival
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/target_dispatch_miss.py
    --network arrival --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_dispatch_miss_arrival)
set_tests_properties(target_dispatch_miss_arrival PROPERTIES TIMEOUT 60 PROCESSORS 1
  LABELS "rtl;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
add_executable(nocloom_unit unit/core.cpp unit/message.cpp unit/wishbone.cpp)
target_sources(nocloom_unit PRIVATE unit/subpage_route_classes.cpp)
add_test(NAME subpage_route_classes_structure COMMAND nocloom_unit "[subpage-route-classes]")
set_tests_properties(subpage_route_classes_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
add_test(NAME subpage_route_classes
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/subpage_route_classes_bench.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/subpage_route_classes)
set_tests_properties(subpage_route_classes PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 180 PROCESSORS 1
  LABELS "rtl;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(2048 subpage_route_classes)
add_test(NAME narrow_unmapped_burst
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/narrow_unmapped_burst_bench.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/narrow_unmapped_burst
    --case async_protocols --case sync_4hop --case mo8_async --case target_shape)
set_tests_properties(narrow_unmapped_burst PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 60 PROCESSORS 1
  LABELS "rtl;axi4;focused;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(2048 narrow_unmapped_burst)
add_test(NAME narrow_unmapped_tail
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/narrow_unmapped_burst_bench.py
    --cli $<TARGET_FILE:nocloom_cli> --case long_tail
    --work ${CMAKE_CURRENT_BINARY_DIR}/narrow_unmapped_tail)
set_tests_properties(narrow_unmapped_tail PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 60 PROCESSORS 1
  LABELS "rtl;axi4;focused;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(2048 narrow_unmapped_tail)
add_test(NAME narrow_merge_miss
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/narrow_merge_miss_bench.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/narrow_merge_miss)
set_tests_properties(narrow_merge_miss PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 180 PROCESSORS 1
  LABELS "rtl;axi4;focused;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(2048 narrow_merge_miss)
foreach(group IN ITEMS boundary control)
  add_test(NAME narrow_packets_pipe_${group}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/narrow_packets_pipe_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --group ${group}
      --work ${CMAKE_CURRENT_BINARY_DIR}/narrow_packets_pipe_${group})
  set_tests_properties(narrow_packets_pipe_${group} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 180 PROCESSORS 1
    LABELS "rtl;axi4;focused;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(2048 narrow_packets_pipe_${group})
endforeach()
foreach(group IN ITEMS boundary control)
  add_test(NAME lite_count_${group}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lite_count_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --group ${group}
      --work ${CMAKE_CURRENT_BINARY_DIR}/lite_count_${group})
  set_tests_properties(lite_count_${group} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
    LABELS "rtl;axi4;focused;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(2048 lite_count_${group})
endforeach()
foreach(case IN ITEMS two_target same_target meter_no_pipe backward_cdc)
  add_test(NAME packetizer_miss_lag_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/packetizer_miss_lag_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --case ${case}
      --work ${CMAKE_CURRENT_BINARY_DIR}/packetizer_miss_lag_${case})
  set_tests_properties(packetizer_miss_lag_${case} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 180 PROCESSORS 1
    LABELS "rtl;axi4;focused;quick;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(2048 packetizer_miss_lag_${case})
endforeach()
target_sources(nocloom_unit PRIVATE unit/subpage_destinations.cpp)
add_test(NAME subpage_destinations_structure COMMAND nocloom_unit "[subpage-destinations]")
set_tests_properties(subpage_destinations_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
target_sources(nocloom_unit PRIVATE unit/clamp_own_window.cpp)
add_test(NAME clamp_own_window_structure COMMAND nocloom_unit "[clamp-own-window]")
set_tests_properties(clamp_own_window_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;focused;ci" PROCESSORS 1)
foreach(case IN ITEMS apb4 ahb_lite axi4_lite axi4 axi4_write axi4_piece_len
                      reverse_fixed stripe)
  add_test(NAME clamp_own_window_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clamp_own_window_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --case ${case}
      --work ${CMAKE_CURRENT_BINARY_DIR}/clamp_own_window_${case})
  set_tests_properties(clamp_own_window_${case} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 180 PROCESSORS 1
    LABELS "rtl;width_adapter;axi4;focused;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(2048 clamp_own_window_${case})
endforeach()
target_sources(nocloom_unit PRIVATE unit/packets_pipe_count.cpp)
add_test(NAME packets_pipe_count_structure COMMAND nocloom_unit "[packets-pipe-count]")
set_tests_properties(packets_pipe_count_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;focused;ci" PROCESSORS 1)
add_test(NAME cdc_shaper_structure COMMAND nocloom_unit "[cdc-shaper]")
set_tests_properties(cdc_shaper_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
target_sources(nocloom_unit PRIVATE unit/packet_lengths.cpp)
add_test(NAME packet_lengths_structure COMMAND nocloom_unit "[packet-lengths]")
set_tests_properties(packet_lengths_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
add_executable(nocloom_packet_lengths_fixture packet_lengths_fixture.cpp)
target_link_libraries(nocloom_packet_lengths_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_packet_lengths_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(nocloom_packet_lengths_fixture PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
target_sources(nocloom_unit PRIVATE unit/switch_graph.cpp)
target_sources(nocloom_unit PRIVATE unit/connectivity.cpp)
target_sources(nocloom_unit PRIVATE unit/canonical.cpp unit/tilelink.cpp)
target_sources(nocloom_unit PRIVATE unit/address_table.cpp unit/modes.cpp unit/routes.cpp unit/c_header.cpp unit/stripe.cpp)
add_test(NAME stripe_structure COMMAND nocloom_unit "[stripe]")
set_tests_properties(stripe_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
add_test(NAME stripe_reports COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_reports.py
  $<TARGET_FILE:nocloom_cli> ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(stripe_reports PROPERTIES TIMEOUT 120 LABELS "focused;ci")
add_test(NAME address_selector_windows COMMAND nocloom_unit "[windows]")
set_tests_properties(address_selector_windows PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 30 LABELS "unit;quick;ci")
add_test(NAME c_header_structure COMMAND nocloom_unit "[c-header]")
set_tests_properties(c_header_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick" PROCESSORS 1)
find_program(NOCLOOM_C_COMPILER NAMES cc gcc clang REQUIRED)
add_executable(nocloom_c_header_definition c_header_definition.cpp)
target_link_libraries(nocloom_c_header_definition PRIVATE nocloom_core)
target_compile_options(nocloom_c_header_definition PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
add_test(NAME c_header_compile COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py
  --case c_header --cli $<TARGET_FILE:nocloom_cli> --source ${PROJECT_SOURCE_DIR}
  --build ${PROJECT_BINARY_DIR} --work ${CMAKE_CURRENT_BINARY_DIR}/c_header
  --compiler ${CMAKE_CXX_COMPILER} --c-compiler ${NOCLOOM_C_COMPILER}
  --definition-generator $<TARGET_FILE:nocloom_c_header_definition>)
set_tests_properties(c_header_compile PROPERTIES TIMEOUT 120
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "integration;quick" PROCESSORS 1)
add_test(NAME stripe_header COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_header.py
  --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/stripe_header
  --compiler ${CMAKE_CXX_COMPILER} --c-compiler ${NOCLOOM_C_COMPILER})
set_tests_properties(stripe_header PROPERTIES TIMEOUT 120
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "integration;quick;ci" PROCESSORS 1)
foreach(shape RANGE 0 6)
  add_test(NAME stripe_boundaries_${shape}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_boundaries.py
      $<TARGET_FILE:nocloom_cli> ${shape})
  set_tests_properties(stripe_boundaries_${shape} PROPERTIES TIMEOUT 300 LABELS "rtl;focused;ci")
endforeach()
foreach(combo IN ITEMS slot_direct multiflow errlog protocols wide_words excl_def_rej)
  add_test(NAME stripe_combinations_${combo}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_combinations.py
      $<TARGET_FILE:nocloom_cli> ${combo})
  set_tests_properties(stripe_combinations_${combo} PROPERTIES TIMEOUT 300 LABELS "rtl;focused;ci")
endforeach()
foreach(shadow_group IN ITEMS basic protocols multiflow rejections unified)
  add_test(NAME shadowed_mappings_${shadow_group}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shadowed_mappings.py
      --cli $<TARGET_FILE:nocloom_cli> --group ${shadow_group}
      --work ${CMAKE_CURRENT_BINARY_DIR}/shadowed_mappings_${shadow_group})
  if(shadow_group STREQUAL "rejections")
    set_tests_properties(shadowed_mappings_${shadow_group} PROPERTIES TIMEOUT 180 LABELS "integration;quick;ci")
  else()
    set_tests_properties(shadowed_mappings_${shadow_group} PROPERTIES TIMEOUT 480 LABELS "rtl;focused;ci")
  endif()
endforeach()
foreach(stripe_case IN ITEMS axi4 axi4_48b axi4_rows axi3_wide lite partial_pages)
  add_test(NAME stripe_${stripe_case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_bench.py
      --case ${stripe_case} --cli $<TARGET_FILE:nocloom_cli>
      --c-compiler ${NOCLOOM_C_COMPILER}
      --work ${CMAKE_CURRENT_BINARY_DIR}/stripe_${stripe_case})
  set_tests_properties(stripe_${stripe_case} PROPERTIES TIMEOUT 300
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 1)
endforeach()
add_test(NAME c_header_transactions COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py
  --case c_header_transactions --cli $<TARGET_FILE:nocloom_cli> --source ${PROJECT_SOURCE_DIR}
  --build ${PROJECT_BINARY_DIR} --work ${CMAKE_CURRENT_BINARY_DIR}/c_header
  --definition-generator $<TARGET_FILE:nocloom_c_header_definition>)
set_tests_properties(c_header_transactions PROPERTIES TIMEOUT 120
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "integration;quick" PROCESSORS 1)
add_executable(nocloom_log_mapping_definition log_mapping_definition.cpp)
target_link_libraries(nocloom_log_mapping_definition PRIVATE nocloom_core)
target_compile_options(nocloom_log_mapping_definition PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
add_test(NAME log_mapping_transactions COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py
  --case log_mapping --cli $<TARGET_FILE:nocloom_cli> --source ${PROJECT_SOURCE_DIR}
  --build ${PROJECT_BINARY_DIR} --work ${CMAKE_CURRENT_BINARY_DIR}/log_mapping
  --definition-generator $<TARGET_FILE:nocloom_log_mapping_definition>)
set_tests_properties(log_mapping_transactions PROPERTIES TIMEOUT 180
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 1)
nocloom_test_memory(1536 log_mapping_transactions)
add_test(NAME log_region_transactions
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_region_bench.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/log_region_transactions)
set_tests_properties(log_region_transactions PROPERTIES TIMEOUT 180
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 3)
nocloom_test_memory(4608 log_region_transactions)
add_test(NAME canonical_ir COMMAND nocloom_unit "[canonical]")
set_tests_properties(canonical_ir PROPERTIES TIMEOUT 60 LABELS "unit;quick")
add_test(NAME connectivity_structure COMMAND nocloom_unit "[connectivity]")
set_tests_properties(connectivity_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
add_test(NAME dependency_release_cone COMMAND nocloom_unit "[.dependency-cone]")
set_tests_properties(dependency_release_cone PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 900 LABELS "unit;focused")
add_test(NAME dependency_view_cone COMMAND nocloom_unit "[.dependency-view-cone]")
set_tests_properties(dependency_view_cone PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 300 LABELS "unit;quick")
# The cone test reads every shape of the liveness test, which this fixture writes.
add_test(NAME liveness_shapes
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_liveness_formal.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/liveness_shapes
    --write-shapes ${CMAKE_CURRENT_BINARY_DIR}/liveness_shapes/shapes)
set_tests_properties(liveness_shapes PROPERTIES TIMEOUT 60 LABELS "unit;quick;ci"
  FIXTURES_SETUP liveness_shapes)
add_test(NAME dependency_hardware_cone COMMAND nocloom_unit "[.dependency-hw-cone]")
set_tests_properties(dependency_hardware_cone PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 300 LABELS "unit;quick;ci" FIXTURES_REQUIRED liveness_shapes
  ENVIRONMENT "NOCLOOM_LIVENESS_SHAPES=${CMAKE_CURRENT_BINARY_DIR}/liveness_shapes/shapes")
add_test(NAME dependency_hardware_cone_matrix COMMAND nocloom_unit "[.dependency-hw-cone-matrix]")
set_tests_properties(dependency_hardware_cone_matrix PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 600 LABELS "unit;focused;release")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # Interpose a hardware fact only for this consumer of the normal public APIs.
  add_executable(nocloom_dependency_rejection dependency_rejection.cpp)
  target_link_libraries(nocloom_dependency_rejection PRIVATE nocloom_io Catch2::Catch2WithMain)
  target_include_directories(nocloom_dependency_rejection PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_definitions(nocloom_dependency_rejection PRIVATE NOCLOOM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  target_link_options(nocloom_dependency_rejection PRIVATE
    "LINKER:--wrap=_ZN7nocloom6detail16dependency_factsERKNS0_11NetworkPlanE")
  add_test(NAME dependency_rejection COMMAND nocloom_dependency_rejection)
  set_tests_properties(dependency_rejection PROPERTIES TIMEOUT 30 LABELS "unit;quick;ci")
endif()
add_test(NAME dependency_declarations
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_dependency_declarations.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/dependency_declarations)
set_tests_properties(dependency_declarations PROPERTIES TIMEOUT 300 LABELS "formal;focused")
# Bounded liveness of small networks (run_liveness_formal.py), with the controls of each assumption.
# The slowest proofs and the hang controls run one network per entry.
foreach(part IN ITEMS "prove_l1;^L1_prove$" "prove_l2;^L2_prove$" "prove_l2s;^L2s_prove$"
    "prove_l3;^L3_prove$" "prove_b;^(L[4568].*|L7)_prove$" "prove_l7s;^L7s_prove$"
    "prove_l9;^L9_prove$" "prove_l10;^L10_prove$" "prove_l11;^L11_prove$" "held_l7;^L7s?_held_prove$"
    "hang_l1;^L1_hang$" "hang_l2;^L2_hang$" "hang_l2s;^L2s_hang$" "hang_l6;^L6_hang$"
    "hang_l6_multi_hop;^L6_multi_hop_hang$" "hang_l9;^L9_hang$"
    "hang_l10;^L10_piece_turn_hang$" "needed;_needed$" "covers;cover"
    "exclusions;^(X[23]_one_way|X7_broken)$")
  list(GET part 0 part_name)
  list(GET part 1 part_regex)
  add_test(NAME liveness_formal_${part_name}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_liveness_formal.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/liveness_formal_${part_name}
      --only "${part_regex}")
  set_tests_properties(liveness_formal_${part_name} PROPERTIES TIMEOUT 3600 LABELS "formal;liveness")
  nocloom_test_memory(2816 liveness_formal_${part_name})
endforeach()
add_test(NAME liveness_formal_driver
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_liveness_formal.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/liveness_formal_driver --self-test)
set_tests_properties(liveness_formal_driver PROPERTIES TIMEOUT 120 LABELS quick)
add_test(NAME connectivity_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_connectivity_formal.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/connectivity_formal)
set_tests_properties(connectivity_formal PROPERTIES TIMEOUT 3600 LABELS "formal;focused")
# Model and certificate proofs. Lean is required: a missing tool fails the test.
add_test(NAME formal_lean
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/formal/lean/tools/run_checks.py
    --work ${CMAKE_CURRENT_BINARY_DIR}/formal_lean)
set_tests_properties(formal_lean PROPERTIES TIMEOUT 900 LABELS "formal;release")
# The printed Verilog read back in Lean and compared with the netlist (formal/lean/NetlistCheck).
# Lean is required: a missing tool fails the test.
add_test(NAME netlist_roundtrip
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_netlist_roundtrip.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/netlist_roundtrip)
set_tests_properties(netlist_roundtrip PROPERTIES TIMEOUT 900 LABELS "formal;release"
  PROCESSORS 1)
# The printed Verilog run in the simulator of NOCLOOM_SIM against its netlist run in
# Lean on the same stimulus, value by value (run_rtl_differential.py), and the mutants of
# the Lean reading that it must catch. Lean and the simulator are required.
# rtl_differential_small takes the four smallest designs and the signed order mutant,
# which check_sound accepts. The full corpus and all mutants run at release.
add_test(NAME rtl_differential_small
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_differential.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_differential_small
    --only "^(apb_simple|apb_simple_unheld|cross_tree_apb_unheld|variant_held)$"
    --steps 150 --jobs 2 --mutants --mutant-only "^signed_less$")
set_tests_properties(rtl_differential_small PROPERTIES TIMEOUT 600 LABELS "formal;focused;ci"
  PROCESSORS 2 ENVIRONMENT "LEAN_NUM_THREADS=2")
add_test(NAME rtl_differential
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_differential.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_differential
    --jobs 4)
set_tests_properties(rtl_differential PROPERTIES TIMEOUT 3600 LABELS "formal;release"
  PROCESSORS 4)
add_test(NAME rtl_differential_mutants
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_differential.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_differential_mutants
    --only "^(apb_simple|apb_simple_unheld|cross_tree_apb_unheld|variant_held|variant_sync_reset|parity_payload)$"
    --steps 150 --jobs 4 --mutants)
set_tests_properties(rtl_differential_mutants PROPERTIES TIMEOUT 3600 LABELS "formal;release"
  PROCESSORS 4)
# Four simulations of the largest designs at once reach about 3.3 GB. In the small run the
# largest process, a Lean build, reaches about 0.7 GB, and the build runs several at once.
nocloom_test_memory(4096 rtl_differential rtl_differential_mutants)
nocloom_test_memory(2048 rtl_differential_small)
# The printed Verilog elaborated by slang and compared with the netlist, and its syntax
# kinds compared with the Lean subset (run_rtl_second_parser.py). slang is required.
add_test(NAME rtl_second_parser
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_second_parser.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_second_parser)
set_tests_properties(rtl_second_parser PROPERTIES TIMEOUT 1800 LABELS "formal;release"
  PROCESSORS 1)
# The elaborated tree of the largest design takes about 2.5 GB to read.
nocloom_test_memory(3072 rtl_second_parser)
add_test(NAME sva_generation
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_sva_generation.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/sva_generation)
set_tests_properties(sva_generation PROPERTIES TIMEOUT 120 LABELS "formal;focused;release")
# The pinned open formal tools: CaDiCaL 2.1 (Lean 4.24 rejects the LRAT of 3.0) and rIC3 1.5.2.
# CaDiCaL not found or another version fails the tests that use it. rIC3 is checked when found or
# set (formal_tools.py).
find_path(NOCLOOM_CADICAL_INCLUDE cadical.hpp)
find_library(NOCLOOM_CADICAL_LIBRARY cadical)
if(NOCLOOM_CADICAL_INCLUDE AND NOCLOOM_CADICAL_LIBRARY)
  add_executable(nocloom_formal_sat formal_sat.cpp)
  target_include_directories(nocloom_formal_sat SYSTEM PRIVATE ${NOCLOOM_CADICAL_INCLUDE})
  target_link_libraries(nocloom_formal_sat PRIVATE ${NOCLOOM_CADICAL_LIBRARY})
  target_compile_options(nocloom_formal_sat PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
  message(STATUS "nocloom_formal_sat: ${NOCLOOM_CADICAL_INCLUDE}, ${NOCLOOM_CADICAL_LIBRARY}")
endif()
find_program(NOCLOOM_CADICAL cadical)
find_program(NOCLOOM_RIC3 rIC3)
foreach(tool IN ITEMS NOCLOOM_CADICAL NOCLOOM_RIC3)
  set(nocloom_version "not found")
  if(${tool})
    execute_process(COMMAND ${${tool}} --version OUTPUT_VARIABLE nocloom_version
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  endif()
  message(STATUS "${tool}: ${${tool}} (${nocloom_version})")
endforeach()
# Every example cut by the lowering steps of its verify manifest, and one switch output proved on
# its netlist fragment (run_netlist_split.py). Lean and CaDiCaL 2.1 are required.
add_test(NAME netlist_split
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_netlist_split.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/netlist_split
    --cadical ${NOCLOOM_CADICAL}
    ${PROJECT_SOURCE_DIR}/examples/axi4_graph.yaml ${PROJECT_SOURCE_DIR}/examples)
set_tests_properties(netlist_split PROPERTIES TIMEOUT 900 LABELS "formal;focused;ci"
  PROCESSORS 2 ENVIRONMENT "LEAN_NUM_THREADS=2")
# Its largest process, a Lean build or check, reaches about 0.8 GB.
nocloom_test_memory(2048 netlist_split)
# Registered after netlist_split so that the two Lean builds of the CI sample, in
# rtl_differential_small and netlist_split, fall into different CI shards.
set(nocloom_ric3_check)
if(NOCLOOM_RIC3)
  set(nocloom_ric3_check --ric3 ${NOCLOOM_RIC3})
endif()
add_test(NAME formal_tools
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/formal_tools.py
    --cadical ${NOCLOOM_CADICAL} ${nocloom_ric3_check})
set_tests_properties(formal_tools PROPERTIES TIMEOUT 30 LABELS "formal;focused;ci")
foreach(width IN ITEMS 32 64)
  add_test(NAME rtl_proof_${width}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_proof.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_proof_${width}
      --width ${width} --cadical ${NOCLOOM_CADICAL})
  set_tests_properties(rtl_proof_${width} PROPERTIES TIMEOUT 5400 LABELS "formal;release"
    PROCESSORS 2 ENVIRONMENT "LEAN_NUM_THREADS=2")
  nocloom_test_memory(6144 rtl_proof_${width})
  add_test(NAME rtl_mutants_${width}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_mutants.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_mutants_${width}
      --width ${width} --cadical ${NOCLOOM_CADICAL} --jobs 6)
  set_tests_properties(rtl_mutants_${width} PROPERTIES TIMEOUT 7200 LABELS "formal;release"
    PROCESSORS 12 ENVIRONMENT "LEAN_NUM_THREADS=2")
  nocloom_test_memory(18432 rtl_mutants_${width})
endforeach()
add_test(NAME rtl_proof_ar_fault
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_rtl_proof_control.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/rtl_proof_ar_fault)
set_tests_properties(rtl_proof_ar_fault PROPERTIES TIMEOUT 600 LABELS "formal;release"
  PROCESSORS 2 ENVIRONMENT "LEAN_NUM_THREADS=2")
nocloom_test_memory(2048 rtl_proof_ar_fault)
foreach(sources IN ITEMS 1 2)
  add_test(NAME port_read_proof_${sources}x1
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_port_read_proof.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/port_read_proof_${sources}x1
      --sources ${sources} --cadical ${NOCLOOM_CADICAL} --ric3 ${NOCLOOM_RIC3})
  set_tests_properties(port_read_proof_${sources}x1 PROPERTIES TIMEOUT 1800 LABELS "formal;release"
    PROCESSORS 2 ENVIRONMENT "LEAN_NUM_THREADS=2")
  nocloom_test_memory(6144 port_read_proof_${sources}x1)
endforeach()
add_test(NAME read_refinement
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_read_refinement.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/read_refinement)
set_tests_properties(read_refinement PROPERTIES TIMEOUT 900 LABELS "formal;release"
  PROCESSORS 3)
add_test(NAME transaction_refinement
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_transaction_refinement.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/transaction_refinement)
set_tests_properties(transaction_refinement PROPERTIES TIMEOUT 900 LABELS "formal;release"
  PROCESSORS 3)
add_test(NAME transaction_completion
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_transaction_refinement.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/transaction_completion
    --completion)
set_tests_properties(transaction_completion PROPERTIES TIMEOUT 900 LABELS "formal;release"
  PROCESSORS 3)
add_executable(nocloom_certificate_graphs generate_certificate_graphs.cpp)
target_link_libraries(nocloom_certificate_graphs PRIVATE nocloom_config)
target_include_directories(nocloom_certificate_graphs PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(nocloom_certificate_graphs PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
foreach(case IN ITEMS import lean)
  if(case STREQUAL "lean")
    set(certificate_case proof)
    set(certificate_labels "formal;release")
    set(certificate_timeout 900)
  else()
    set(certificate_case import)
    set(certificate_labels "quick;focused;ci")
    set(certificate_timeout 120)
  endif()
  add_test(NAME dependency_certificate_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/certificate_import_test.py
      --source ${PROJECT_SOURCE_DIR} --fixture $<TARGET_FILE:nocloom_certificate_graphs>
      --work ${CMAKE_CURRENT_BINARY_DIR}/dependency_certificate_${case} --case ${certificate_case})
  set_tests_properties(dependency_certificate_${case} PROPERTIES
    TIMEOUT ${certificate_timeout} PROCESSORS 1 LABELS "${certificate_labels}"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(2048 dependency_certificate_${case})
endforeach()
# The Lean copy of the mesh helper routes (formal/lean/GenericNoC/MeshRank.lean) against the helper.
add_executable(nocloom_mesh_rank_table mesh_rank_table.cpp)
target_link_libraries(nocloom_mesh_rank_table PRIVATE nocloom_core)
target_compile_options(nocloom_mesh_rank_table PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
add_test(NAME mesh_rank_lean
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/mesh_rank_lean_test.py
    --source ${PROJECT_SOURCE_DIR} --table $<TARGET_FILE:nocloom_mesh_rank_table>
    --work ${CMAKE_CURRENT_BINARY_DIR}/mesh_rank_lean)
set_tests_properties(mesh_rank_lean PROPERTIES TIMEOUT 900 PROCESSORS 1 LABELS "formal;release")
nocloom_test_memory(6144 mesh_rank_lean)
add_test(NAME wide_link_chains_lean
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/formal/lean/tools/check_link_chains.py
    --source ${PROJECT_SOURCE_DIR} --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/wide_link_chains_lean
    --depends-records ${CMAKE_CURRENT_BINARY_DIR}/wide_adapter_formal/proof_records.json
    --depends-records ${CMAKE_CURRENT_BINARY_DIR}/wide_crossing_formal/proof_records.json)
set_tests_properties(wide_link_chains_lean PROPERTIES TIMEOUT 900 PROCESSORS 1
  LABELS "formal;release"
  FIXTURES_REQUIRED "wide_adapter_records;wide_crossing_records"
  FIXTURES_SETUP wide_chain_records)
nocloom_test_memory(4096 wide_link_chains_lean)
list(APPEND NOCLOOM_PROOF_RECORDS --records ${CMAKE_CURRENT_BINARY_DIR}/wide_link_chains_lean/proof_records.json)
list(APPEND NOCLOOM_PROOF_REQUIRED_PROPERTIES --require-property wide_link_chains.composition)
list(APPEND NOCLOOM_PROOF_FIXTURES wide_chain_records)
add_test(NAME wide_words_rate
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_wide_words_rate.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/wide_words_rate)
set_tests_properties(wide_words_rate PROPERTIES TIMEOUT 600 PROCESSORS 1 LABELS "rtl;focused;ci")
# Every example and liveness shape through the Lean certificate check.
add_test(NAME formal_lean_examples
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lean_examples_test.py
    --source ${PROJECT_SOURCE_DIR} --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/formal_lean_examples)
set_tests_properties(formal_lean_examples PROPERTIES TIMEOUT 1800 PROCESSORS 1
  LABELS "formal;release")
foreach(case IN ITEMS import lean)
  if(case STREQUAL "lean")
    set(matrix_case proof)
    set(matrix_labels "formal;release")
    set(matrix_timeout 1800)
  else()
    set(matrix_case import)
    set(matrix_labels "quick;focused;ci")
    set(matrix_timeout 300)
  endif()
  add_test(NAME dependency_matrix_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dependency_matrix_test.py
      --source ${PROJECT_SOURCE_DIR} --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/dependency_matrix_${case} --case ${matrix_case})
  set_tests_properties(dependency_matrix_${case} PROPERTIES
    TIMEOUT ${matrix_timeout} PROCESSORS 1 LABELS "${matrix_labels}"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(2048 dependency_matrix_${case})
endforeach()
# The claims in formal/lean/README.md name registered tests and the scripts' own counts.
add_test(NAME formal_claims
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/formal_claims_test.py
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR})
set_tests_properties(formal_claims PROPERTIES TIMEOUT 60 LABELS "quick;focused;ci")
# Helper tools that no other test runs: the synthetic scale graphs of the Lean checks and the
# report of formal wall times against their limits.
foreach(tool IN ITEMS scale margins)
  add_test(NAME formal_tool_${tool}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_formal_tools.py
      --case ${tool} --work ${CMAKE_CURRENT_BINARY_DIR}/formal_tool_${tool})
  set_tests_properties(formal_tool_${tool} PROPERTIES TIMEOUT 60 LABELS "quick;focused;ci")
endforeach()
# Address stripe formulas checked byte by byte on small regions, apart from the Lean model.
add_test(NAME stripe_model
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_model.py)
set_tests_properties(stripe_model PROPERTIES TIMEOUT 60 LABELS "quick;focused;ci"
  ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
# Lean bv_decide translation validation of generated striped RTL (32-bit and 48-bit).
add_test(NAME stripe_formal_lean
  COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/formal/lean/tools/prove_stripe_rtl.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/stripe_formal_lean)
set_tests_properties(stripe_formal_lean PROPERTIES TIMEOUT 600 PROCESSORS 1
  LABELS "formal;release")
nocloom_test_memory(2048 stripe_formal_lean)
add_test(NAME proof_records
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/proof_records_test.py
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
    --work ${CMAKE_CURRENT_BINARY_DIR}/proof_records)
set_tests_properties(proof_records PROPERTIES TIMEOUT 60 LABELS "unit;quick;ci")
# The RTL hang fault of the liveness test is a cycle of the dependency graph.
add_test(NAME hang_controls
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/hang_controls_test.py
    --source ${PROJECT_SOURCE_DIR} --fixture $<TARGET_FILE:nocloom_certificate_graphs>
    --work ${CMAKE_CURRENT_BINARY_DIR}/hang_controls)
set_tests_properties(hang_controls PROPERTIES TIMEOUT 120 LABELS "quick;focused;ci")
target_sources(nocloom_unit PRIVATE unit/width_adapter.cpp unit/wide_transport_words.cpp)
add_test(NAME wide_transport_words_unit COMMAND nocloom_unit "[wide-transport-words]")
set_tests_properties(wide_transport_words_unit PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
target_sources(nocloom_unit PRIVATE unit/axi4_config.cpp unit/axi3.cpp)
target_sources(nocloom_unit PRIVATE unit/axi5.cpp)
add_test(NAME axi5_structure COMMAND nocloom_unit "[axi5]")
set_tests_properties(axi5_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 120 LABELS "unit;config;axi5;ci")
target_sources(nocloom_unit PRIVATE unit/ace5_lite.cpp)
add_test(NAME ace5_lite_structure COMMAND nocloom_unit "[ace5-lite]")
set_tests_properties(ace5_lite_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120 LABELS "unit;config;axi5;ci")
foreach(axi5_mode IN ITEMS switch clocked data)
  add_test(NAME axi5_check_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_check_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_check_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_check_${axi5_mode} PROPERTIES TIMEOUT 180
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AXI5 request attributes: every bit through width conversion, packet splitting and a crossing.
foreach(axi5_mode IN ITEMS switch clocked)
  add_test(NAME axi5_request_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_request_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_request_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_request_${axi5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AXI5 untranslated transactions: MMU bit carriage, routing, address-map DECERR, parity and faults.
foreach(axi5_mode IN ITEMS carry clocked routing fault check)
  add_test(NAME axi5_mmu_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_mmu_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_mmu_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_mmu_${axi5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AxMMUVALID of overlapping requests through each request pipe of an AXI5 or ACE5-Lite initiator.
foreach(slice IN ITEMS backward forward full)
  add_test(NAME axi5_mmu_pipe_${slice}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_mmu_pipe.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_mmu_pipe_${slice}
      --slice ${slice})
  set_tests_properties(axi5_mmu_pipe_${slice} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
add_test(NAME axi5_transfault_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_transfault_formal.py
    --fixture $<TARGET_FILE:nocloom_axi4_initiator_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_transfault_formal)
set_tests_properties(axi5_transfault_formal PROPERTIES TIMEOUT 600 PROCESSORS 1
  LABELS "formal;axi5;focused" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# AXI5 memory tagging: all width pairs on 32/64-bit networks (with strobe merge and mid-word WRAP),
# two-part B, concurrent stress (single-context and multi-pending), non-tag targets, local errors,
# parity checks and formal two-part B merge proof.
foreach(axi5_mode IN ITEMS widths32 widths64 twopart stress nontag_err check)
  add_test(NAME axi5_mte_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_mte_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_mte_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_mte_${axi5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Two-part write responses: one write with a single slot and every legal order of two same-ID
# writes in CI. Use three same-ID writes at release.
foreach(writes IN ITEMS 1 2 3)
  add_test(NAME axi5_mte_same_id_${writes}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_mte_same_id.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_mte_same_id_${writes}
      --writes ${writes})
endforeach()
set_tests_properties(axi5_mte_same_id_1 axi5_mte_same_id_2 PROPERTIES TIMEOUT 300
  LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(axi5_mte_same_id_3 PROPERTIES TIMEOUT 900
  LABELS "rtl;axi5;release" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(axi5_mte_same_id_2 axi5_mte_same_id_3 PROPERTIES PROCESSORS 2)
nocloom_test_memory(3072 axi5_mte_same_id_1)
nocloom_test_memory(6144 axi5_mte_same_id_2 axi5_mte_same_id_3)
add_test(NAME axi5_mte_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_mte_formal.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_mte_formal)
set_tests_properties(axi5_mte_formal PROPERTIES TIMEOUT 600 PROCESSORS 1
  LABELS "formal;axi5;focused" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# AXI5 data side: every byte group bit through width conversion, packet splitting and a crossing.
foreach(axi5_mode IN ITEMS widths split net64 maxbytes clocked ace5_lite)
  add_test(NAME axi5_data_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_data_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_data_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_data_${axi5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AXI5 unique ID and loopback: several requests in flight, split packets and local errors.
foreach(axi5_mode IN ITEMS switch clocked)
  add_test(NAME axi5_echo_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_echo_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_echo_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_echo_${axi5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Target AxREGION of each window and AxQOS of each level, with and without levels, and with
# AxQOS-mapped initiators wider than the targets.
foreach(axi5_mode IN ITEMS levels clocked wide wide_mapped)
  add_test(NAME axi5_target_${axi5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_target_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_target_${axi5_mode}
      --mode ${axi5_mode})
  set_tests_properties(axi5_target_${axi5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Shareable transactions: AxDOMAIN and AxSNOOP of every legal transaction at each target, the
# WriteUniqueFull shape at each width, and SLVERR for each refused opcode. The outstanding mode
# keeps several bursts of each direction in flight at every initiator.
foreach(ace5_mode IN ITEMS switch clocked line plain outstanding)
  add_test(NAME ace5_lite_${ace5_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ace5_lite_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ace5_lite_${ace5_mode}
      --mode ${ace5_mode})
  set_tests_properties(ace5_lite_${ace5_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Read cache maintenance: line encoding, target selection and single-beat completions.
foreach(cmo_mode IN ITEMS mixed clocked wide plain interleaved disabled)
  set(cmo_args --mode ${cmo_mode})
  if(cmo_mode STREQUAL "disabled")
    set(cmo_args --mode mixed --disable)
  endif()
  add_test(NAME ace5_cmo_${cmo_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ace5_cmo_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ace5_cmo_${cmo_mode}
      ${cmo_args})
  set_tests_properties(ace5_cmo_${cmo_mode} PROPERTIES TIMEOUT 120
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AXI5 atomic transactions: independent IHI 0022 memory model across native and network engine
# targets, width pairs, contention, exclusive access, timeouts and local error answers.
add_test(NAME axi5_atomic_self_test
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_atomic_bench.py --mode self_test)
set_tests_properties(axi5_atomic_self_test PROPERTIES TIMEOUT 60
  LABELS "unit;axi5;quick;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
foreach(atomic_mode IN ITEMS matrix_native native_response_timing matrix_engine memory_types contention_errors write_tag_reuse)
  add_test(NAME axi5_atomic_${atomic_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_atomic_bench.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_atomic_${atomic_mode}
      --mode ${atomic_mode})
  set_tests_properties(axi5_atomic_${atomic_mode} PROPERTIES TIMEOUT 600
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(3072 axi5_atomic_${atomic_mode})
endforeach()
# TL-UH atomic messages: an independent TileLink memory model across AXI5, adapter and TL-UH
# targets, both port widths, local answers, target errors and concurrent traffic.
add_test(NAME tilelink_atomic_self_test
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_atomic_bench.py --mode self_test)
set_tests_properties(tilelink_atomic_self_test PROPERTIES TIMEOUT 60
  LABELS "unit;tilelink;quick;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
foreach(tl_atomic_mode IN ITEMS matrix32 matrix64 reverse errors32 errors64 contention32
    contention64)
  add_test(NAME tilelink_atomic_${tl_atomic_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tilelink_atomic_bench.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/tilelink_atomic_${tl_atomic_mode}
      --mode ${tl_atomic_mode})
  set(tl_atomic_labels "rtl;tilelink;focused")
  if(tl_atomic_mode MATCHES "^(matrix32|reverse|errors32|contention64)$")
    set(tl_atomic_labels "rtl;tilelink;focused;ci")
  endif()
  set_tests_properties(tilelink_atomic_${tl_atomic_mode} PROPERTIES TIMEOUT 600
    LABELS "${tl_atomic_labels}" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(3072 tilelink_atomic_${tl_atomic_mode})
endforeach()
add_test(NAME axi5_atomic_wide_1024
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/axi5_atomic_bench.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi5_atomic_wide_1024
    --mode wide_1024)
set_tests_properties(axi5_atomic_wide_1024 PROPERTIES TIMEOUT 600
  LABELS "rtl;axi5;focused" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(4096 axi5_atomic_wide_1024)
# Extended ACE5-Lite opcodes: conversions, walking bits across width/CDC, two-part Persist B and
# interface checks. Fast modes join quick; longer matrices stay in ci.
foreach(op_mode IN ITEMS opcodes bits_cdc persist check shareable_cache)
  set(op_labels "rtl;axi5;focused;ci")
  if(op_mode STREQUAL "persist" OR op_mode STREQUAL "check")
    set(op_labels "rtl;axi5;focused;quick;ci")
  endif()
  add_test(NAME ace5_opcode_${op_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ace5_opcode_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ace5_opcode_${op_mode}
      --mode ${op_mode})
  set_tests_properties(ace5_opcode_${op_mode} PROPERTIES TIMEOUT 180
    LABELS "${op_labels}" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(3072 ace5_opcode_${op_mode})
endforeach()
foreach(tag_level IN ITEMS none basic simplified standard)
  add_test(NAME ace5_tag_admission_${tag_level}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ace5_tag_admission.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/ace5_tag_admission_${tag_level}
      --level ${tag_level})
  set_tests_properties(ace5_tag_admission_${tag_level} PROPERTIES TIMEOUT 180
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(3072 ace5_tag_admission_${tag_level})
endforeach()
add_test(NAME ace5_lite_sva_syntax
  COMMAND slang --std 1800-2017 ${CMAKE_CURRENT_SOURCE_DIR}/ace5_lite_properties.sv)
set_tests_properties(ace5_lite_sva_syntax PROPERTIES TIMEOUT 15 LABELS "formal;focused")
# The shorthand pairs read tests/shorthand and examples from the source tree.
target_sources(nocloom_unit PRIVATE unit/shorthand.cpp ${PROJECT_SOURCE_DIR}/cli/diff.cpp)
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
  TIMEOUT 60 LABELS "unit;axi4_initiator")

add_executable(nocloom_axi4_initiator_fixture generate_axi4_initiator.cpp)
target_link_libraries(nocloom_axi4_initiator_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_axi4_initiator_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
foreach(config IN ITEMS "32;8;4" "64;4;0" "128;8;4")
  list(GET config 0 ai_data)
  list(GET config 1 ai_len)
  list(GET config 2 ai_id)
  add_test(NAME axi4_initiator_${ai_data}b_len${ai_len}_id${ai_id}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_initiator.py
      --fixture $<TARGET_FILE:nocloom_axi4_initiator_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_initiator_${ai_data}b_len${ai_len}_id${ai_id}
      --data ${ai_data} --len-bits ${ai_len} --id-bits ${ai_id})
  set_tests_properties(axi4_initiator_${ai_data}b_len${ai_len}_id${ai_id} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 900 LABELS "rtl;axi4_initiator")
endforeach()

# A marker counts an atomic with read data once, at the later of its B and last R.
foreach(network IN ITEMS limit issue slots single ace5)
  add_test(NAME qos_marker_atomic_${network}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/qos_marker_atomic_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/qos_marker_atomic
      --network ${network})
  set_tests_properties(qos_marker_atomic_${network} PROPERTIES TIMEOUT 60 PROCESSORS 1
    LABELS "rtl;arbiter;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()

# A source that mixes atomics with reads finishes every request, in all orders of the two.
foreach(part IN ITEMS "axi5;axi5_target axi5_network axi5_marker_target axi5_marker_network"
    "ace5;ace5_target ace5_network ace5_marker_target ace5_marker_network"
    "pipes_1;issue_shaper forward_1 full_1 wide_4"
    "pipes;forward_2 full_2 backward_2 full_3")
  list(GET part 0 part_name)
  list(GET part 1 part_networks)
  separate_arguments(part_networks)
  add_test(NAME atomic_read_progress_${part_name}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/atomic_read_progress_bench.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/atomic_read_progress_${part_name}
      --network ${part_networks})
  set_tests_properties(atomic_read_progress_${part_name} PROPERTIES TIMEOUT 300 PROCESSORS 1
    LABELS "rtl;axi5;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
add_test(NAME atomic_read_progress_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/atomic_read_progress_formal.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/atomic_read_progress_formal
    --jobs 2)
set_tests_properties(atomic_read_progress_formal PROPERTIES TIMEOUT 300 PROCESSORS 2
  LABELS "formal;axi5;focused;release" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(2048 atomic_read_progress_formal)
target_link_libraries(nocloom_unit PRIVATE nocloom_io Catch2::Catch2WithMain Threads::Threads nlohmann_json::nlohmann_json)
target_include_directories(nocloom_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit)

function(nocloom_unit_shards name count timeout labels)
  math(EXPR last "${count} - 1")
  foreach(index RANGE ${last})
    set(test ${name}_${index})
    set(work ${CMAKE_CURRENT_BINARY_DIR}/unit/${test})
    file(MAKE_DIRECTORY ${work})
    add_test(NAME ${test} COMMAND nocloom_unit ${ARGN}
      --order lex --shard-count ${count} --shard-index ${index})
    set_tests_properties(${test} PROPERTIES WORKING_DIRECTORY ${work}
      TIMEOUT ${timeout} LABELS "${labels}")
  endforeach()
endfunction()

nocloom_unit_shards(axi4_config 4 180 "unit;config" "[axi4-config]")

# The unit binary is compute bound: an unoptimized build (Debug, or an empty
# build type in a parent project) runs it several times slower, so it gets a
# wider bound there. The top level defaults to Release. It is in the quick set:
# every unit case runs in seconds and catches contract changes before a full run.
# The bounds leave room for a shared two-core runner under parallel load.
if(CMAKE_BUILD_TYPE MATCHES "^(Debug|)$")
  set(NOCLOOM_UNIT_TIMEOUT 1800)
else()
  set(NOCLOOM_UNIT_TIMEOUT 600)
endif()
nocloom_unit_shards(unit 4 ${NOCLOOM_UNIT_TIMEOUT} "unit;quick")
add_test(NAME switch_graph COMMAND nocloom_unit "[switch-graph]")
set_tests_properties(switch_graph PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 30 LABELS "unit;switch_graph")
target_sources(nocloom_unit PRIVATE unit/route_cycles.cpp unit/external_components.cpp)
add_test(NAME route_cycle_report COMMAND nocloom_unit "[route-cycles]")
set_tests_properties(route_cycle_report PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 120 LABELS "unit;quick;edit" PROCESSORS 1)
add_test(NAME width_adapter COMMAND nocloom_unit "[width-adapter]")
set_tests_properties(width_adapter PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 30 LABELS "unit;width_adapter")
add_executable(nocloom_width_adapter_fixture generate_width_adapter.cpp)
target_link_libraries(nocloom_width_adapter_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_width_adapter_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
foreach(hop IN ITEMS "32;16" "16;8" "8;4")
  list(GET hop 0 wa_wide)
  list(GET hop 1 wa_narrow)
  add_test(NAME width_adapter_roundtrip_${wa_wide}x${wa_narrow}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_width_adapter.py
    --fixture $<TARGET_FILE:nocloom_width_adapter_fixture> --wide ${wa_wide} --narrow ${wa_narrow}
    --work ${CMAKE_CURRENT_BINARY_DIR}/width_adapter_roundtrip_${wa_wide}x${wa_narrow})
  set_tests_properties(width_adapter_roundtrip_${wa_wide}x${wa_narrow} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 LABELS "rtl;width_adapter")
  # The same hop with request runs, the fragments of every adapter in a generated network.
  add_test(NAME width_adapter_runs_${wa_wide}x${wa_narrow}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_width_adapter_runs.py
    --fixture $<TARGET_FILE:nocloom_width_adapter_fixture> --wide ${wa_wide} --narrow ${wa_narrow}
    --work ${CMAKE_CURRENT_BINARY_DIR}/width_adapter_runs_${wa_wide}x${wa_narrow})
  set_tests_properties(width_adapter_runs_${wa_wide}x${wa_narrow} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300
    LABELS "rtl;width_adapter;focused;ci")
endforeach()
foreach(hop IN ITEMS "64;32" "128;64")
  list(GET hop 0 wa_wide)
  list(GET hop 1 wa_narrow)
  add_test(NAME width_adapter_roundtrip_${wa_wide}x${wa_narrow}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_wide_adapter_roundtrip.py
    --fixture $<TARGET_FILE:nocloom_width_adapter_fixture> --wide ${wa_wide} --narrow ${wa_narrow}
    --work ${CMAKE_CURRENT_BINARY_DIR}/width_adapter_roundtrip_${wa_wide}x${wa_narrow})
  set_tests_properties(width_adapter_roundtrip_${wa_wide}x${wa_narrow} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 LABELS "rtl;width-adapter;ci")
endforeach()
add_test(NAME message_layout COMMAND nocloom_unit "[message]")
set_tests_properties(message_layout PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 30 LABELS "unit;message")
foreach(tool IN ITEMS iverilog yosys verilator)
  find_program(NOCLOOM_TOOL_${tool} ${tool})
  if(NOT NOCLOOM_TOOL_${tool} AND NOCLOOM_TEST_DEPS_REQUIRED)
    message(FATAL_ERROR "Required verification tool missing: ${tool}")
  endif()
endforeach()
if(NOCLOOM_TOOL_yosys)
  foreach(rule IN ITEMS X4 X5)
    add_test(NAME liveness_formal_local_${rule}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_liveness_formal.py
        --cli $<TARGET_FILE:nocloom_cli> --yosys ${NOCLOOM_TOOL_yosys}
        --work ${CMAKE_CURRENT_BINARY_DIR}/liveness_formal_local_${rule} --local-reads ${rule})
    set_tests_properties(liveness_formal_local_${rule} PROPERTIES TIMEOUT 180 LABELS "formal;liveness;ci")
    nocloom_test_memory(2816 liveness_formal_local_${rule})
  endforeach()
  add_test(NAME cdc_path_coverage
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/cdc_path_coverage.py
      --cli $<TARGET_FILE:nocloom_cli> --yosys ${NOCLOOM_TOOL_yosys}
      --work ${CMAKE_CURRENT_BINARY_DIR}/cdc_path_coverage --jobs 2 --suite standard)
  set_tests_properties(cdc_path_coverage PROPERTIES TIMEOUT 60 LABELS "structure;ci" PROCESSORS 2)
  add_test(NAME cdc_async_paths
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/cdc_path_coverage.py
      --cli $<TARGET_FILE:nocloom_cli> --yosys ${NOCLOOM_TOOL_yosys}
      --work ${CMAKE_CURRENT_BINARY_DIR}/cdc_async_paths --jobs 2 --suite async)
  set_tests_properties(cdc_async_paths PROPERTIES TIMEOUT 120 LABELS "structure;ci" PROCESSORS 2)
  add_test(NAME cdc_path_corpus
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/cdc_path_coverage.py
      --cli $<TARGET_FILE:nocloom_cli> --yosys ${NOCLOOM_TOOL_yosys}
      --work ${CMAKE_CURRENT_BINARY_DIR}/cdc_path_corpus --suite corpus)
  set_tests_properties(cdc_path_corpus PROPERTIES TIMEOUT 1800 LABELS "structure;release")
  nocloom_test_memory(4096 cdc_path_corpus)
  add_test(NAME stripe_yosys
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_bench.py
      --case yosys --cli $<TARGET_FILE:nocloom_cli> --yosys ${NOCLOOM_TOOL_yosys}
      --work ${CMAKE_CURRENT_BINARY_DIR}/stripe_yosys)
  set_tests_properties(stripe_yosys PROPERTIES TIMEOUT 180
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "structure;ci" PROCESSORS 1)
  # The area table of docs/read-write-paths.md, synthesized again (read_write_area.py).
  add_test(NAME read_write_area
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/read_write_area.py
      --cli $<TARGET_FILE:nocloom_cli> --yosys ${NOCLOOM_TOOL_yosys}
      --source ${PROJECT_SOURCE_DIR} --work ${CMAKE_CURRENT_BINARY_DIR}/read_write_area)
  set_tests_properties(read_write_area PROPERTIES
    TIMEOUT 1200 LABELS "structure;release" PROCESSORS 2)
endif()
foreach(case IN ITEMS cli install install_subdirectory)
  set(check ${case})
  set(case_toolchain)
  if(case MATCHES "^install")
    set(check install)
    list(APPEND case_toolchain --generator "${CMAKE_GENERATOR}")
    if(case STREQUAL "install_subdirectory")
      list(APPEND case_toolchain --install-scope subdirectory)
    else()
      list(APPEND case_toolchain --install-scope packaged)
    endif()
    if(CMAKE_TOOLCHAIN_FILE)
      list(APPEND case_toolchain --toolchain "${CMAKE_TOOLCHAIN_FILE}")
    endif()
    if(CMAKE_CXX_COMPILER)
      list(APPEND case_toolchain --compiler "${CMAKE_CXX_COMPILER}")
    endif()
    if(CMAKE_MAKE_PROGRAM)
      list(APPEND case_toolchain --make-program "${CMAKE_MAKE_PROGRAM}")
    endif()
  endif()
  add_test(NAME ${case} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py
    --case ${check} --cli $<TARGET_FILE:nocloom_cli> --source ${PROJECT_SOURCE_DIR}
    --build ${PROJECT_BINARY_DIR} ${case_toolchain}
    --work ${CMAKE_CURRENT_BINARY_DIR}/${case})
  set_tests_properties(${case} PROPERTIES TIMEOUT 600 LABELS integration
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
set_tests_properties(install PROPERTIES LABELS install PROCESSORS 2)
nocloom_test_memory(1024 install)
# The add_subdirectory consumer builds the core from source.
set_tests_properties(install_subdirectory PROPERTIES LABELS "install;release" PROCESSORS 4)
target_sources(nocloom_unit PRIVATE unit/ipxact.cpp)
add_test(NAME ipxact_structure COMMAND nocloom_unit "[ipxact]")
set_tests_properties(ipxact_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/reserved_names.cpp)
add_test(NAME reserved_names COMMAND nocloom_unit "[reserved-names]")
set_tests_properties(reserved_names PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 60 LABELS "unit;quick;ci")
# The IEEE 1685-2009 schema is not part of the source tree. Point NOCLOOM_IPXACT_SCHEMA_DIR at an
# unmodified copy of the published files (index.xsd and the files it includes) to register the
# schema validation of every example and test definition's component.
set(NOCLOOM_IPXACT_SCHEMA_DIR "" CACHE PATH "IEEE 1685-2009 schema directory (index.xsd)")
if(NOCLOOM_IPXACT_SCHEMA_DIR STREQUAL "")
  message(STATUS "NOT RUN: ipxact_schema (set NOCLOOM_IPXACT_SCHEMA_DIR to register it)")
else()
  find_program(NOCLOOM_TOOL_xmllint xmllint)
  if(NOT NOCLOOM_TOOL_xmllint OR NOT EXISTS ${NOCLOOM_IPXACT_SCHEMA_DIR}/index.xsd)
    message(FATAL_ERROR "ipxact_schema requires xmllint and ${NOCLOOM_IPXACT_SCHEMA_DIR}/index.xsd")
  endif()
  add_test(NAME ipxact_schema COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py
    --case ipxact --cli $<TARGET_FILE:nocloom_cli> --source ${PROJECT_SOURCE_DIR}
    --build ${PROJECT_BINARY_DIR} --schema ${NOCLOOM_IPXACT_SCHEMA_DIR}
    --xmllint ${NOCLOOM_TOOL_xmllint} --work ${CMAKE_CURRENT_BINARY_DIR}/ipxact_schema)
  set_tests_properties(ipxact_schema PROPERTIES TIMEOUT 900 LABELS integration
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endif()
# Library process boundary (no I/O, console output or exit), installed header
# surface, IR verifier and failed-generation emptiness, each with a control.
add_executable(nocloom_library_boundary_fixture library_boundary.cpp)
target_link_libraries(nocloom_library_boundary_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_library_boundary_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME library_boundary_facilities
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_verification_facilities.py
    --boundary $<TARGET_FILE:nocloom_library_boundary_fixture>
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR} --compiler ${CMAKE_CXX_COMPILER}
    "--include-dir=$<JOIN:$<TARGET_PROPERTY:nocloom_library_boundary_fixture,INCLUDE_DIRECTORIES>,;--include-dir=>"
    "--include-dir=$<JOIN:$<TARGET_PROPERTY:nocloom_core,INCLUDE_DIRECTORIES>,;--include-dir=>"
    "--include-dir=$<JOIN:$<TARGET_PROPERTY:nocloom_cli,INCLUDE_DIRECTORIES>,;--include-dir=>"
    --include-dir=${PROJECT_SOURCE_DIR}/src/core
    --core-library $<TARGET_FILE:nocloom_core>
    --io-library $<TARGET_FILE:nocloom_io>
    --config-library $<TARGET_FILE:nocloom_config>
    --yaml-library $<TARGET_FILE:yaml-cpp::yaml-cpp>
    --work ${CMAKE_CURRENT_BINARY_DIR}/library_boundary_facilities
  COMMAND_EXPAND_LISTS)
set_tests_properties(library_boundary_facilities PROPERTIES TIMEOUT 240 LABELS "facility;mutation")
if(TARGET nocloom_api_example)
  add_test(NAME api_example COMMAND nocloom_api_example)
  set_tests_properties(api_example PROPERTIES TIMEOUT 20 LABELS integration
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endif()








# Gray-count asynchronous FIFO crossing of clocked graphs.
target_sources(nocloom_unit PRIVATE unit/async_fifo.cpp)
add_test(NAME async_fifo_structure COMMAND nocloom_unit "[async_fifo]")
set_tests_properties(async_fifo_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 120 LABELS "unit;cdc")

add_executable(nocloom_async_fifo_fixture generate_async_fifo.cpp generate_fifo_levels.cpp)
target_link_libraries(nocloom_async_fifo_fixture PRIVATE nocloom_io nocloom_core nlohmann_json::nlohmann_json)
target_include_directories(nocloom_async_fifo_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
function(nocloom_fifo_simulation name case timeout tier)
  add_test(NAME async_fifo_${name}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_async_fifo.py --case ${case}
      --fixture $<TARGET_FILE:nocloom_async_fifo_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/async_fifo_${name} ${ARGN})
  set_tests_properties(async_fifo_${name} PROPERTIES TIMEOUT ${timeout}
    LABELS "rtl;cdc;async_fifo;${tier}"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endfunction()
add_test(NAME async_fifo_random COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/async_fifo_random.py)
set_tests_properties(async_fifo_random PROPERTIES TIMEOUT 120 LABELS "rtl;cdc;ci")
nocloom_fifo_simulation(ratios ratios 1800 release)
nocloom_fifo_simulation(throughput throughput 1800 release)
nocloom_fifo_simulation(ratio_controls ratio_controls 420 ci --ratio-shape offset --ratio-shape oneside)
nocloom_fifo_simulation(ratio_extremes ratio_controls 360 ci
  --ratio-shape fast_sender --ratio-shape fast_receiver --jobs 4)
set_tests_properties(async_fifo_ratio_extremes PROPERTIES PROCESSORS 4)
nocloom_test_memory(2048 async_fifo_ratio_extremes)
nocloom_fifo_simulation(faults faults 510 ci --fault-group capacity)
nocloom_fifo_simulation(receive_faults faults 390 ci --fault-group receive)
nocloom_fifo_simulation(reset_faults faults 180 ci --fault-group reset)
nocloom_fifo_simulation(gating_faults faults 180 ci --fault-group gating)
nocloom_fifo_simulation(reset_faults_repeat faults 540 release --fault-group repeated-resets)
set_tests_properties(async_fifo_faults async_fifo_receive_faults async_fifo_reset_faults
  async_fifo_gating_faults PROPERTIES PROCESSORS 2)
add_test(NAME endpoint_clock_gating_transactions
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_gate_bench.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/endpoint_clock_gating_transactions --jobs 4)
set_tests_properties(endpoint_clock_gating_transactions PROPERTIES TIMEOUT 600 PROCESSORS 4 LABELS "rtl;cdc;clock_gating;ci"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(4352 endpoint_clock_gating_transactions)
add_test(NAME address_selector_span
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/address_selector_span.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/address_selector_span)
set_tests_properties(address_selector_span PROPERTIES TIMEOUT 30 LABELS "rtl;edit"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# Keep proofs, covers and fault checks for one configuration in the same entry.
function(nocloom_async_fifo_proof suffix shapes)
  set(name async_fifo_formal${suffix})
  set(timeout 2400)
  set(labels "formal;cdc;async_fifo")
  if(suffix MATCHES "^_product_(64|128)_k1_distinct(_axi3)?$")
    set(timeout 900)
    list(APPEND labels focused)
    list(APPEND ARGN --timeout 360)
  elseif(suffix STREQUAL "_high_stage")
    set(timeout 600)
    list(APPEND labels focused)
    list(APPEND ARGN --timeout 360)
  endif()
  add_test(NAME ${name}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_async_fifo_formal.py
      --fixture $<TARGET_FILE:nocloom_async_fifo_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/${name} --jobs 2 --shapes ${shapes} ${ARGN})
  set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout} PROCESSORS 2
    LABELS "${labels}" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endfunction()
nocloom_async_fifo_proof("" fifo --check-driver)
nocloom_async_fifo_proof(_high_stage high_stage)
foreach(shapes IN ITEMS gate levels cells)
  nocloom_async_fifo_proof(_${shapes} ${shapes})
endforeach()
foreach(bits IN ITEMS 64 128)
  foreach(contexts RANGE 1 4)
    set(product product_${bits}_k${contexts}_distinct)
    nocloom_async_fifo_proof(_${product} product --only ${product})
  endforeach()
endforeach()
foreach(contexts RANGE 2 4)
  set(product product_64_k${contexts}_distinct_write_only)
  nocloom_async_fifo_proof(_${product} product --only ${product})
endforeach()
foreach(contexts IN ITEMS 1 4)
  foreach(mode IN ITEMS uniform distinct_axi3)
    set(product product_64_k${contexts}_${mode})
    nocloom_async_fifo_proof(_${product} product --only ${product})
  endforeach()
endforeach()

target_sources(nocloom_unit PRIVATE unit/related_clock.cpp unit/related_clock_public.cpp)
add_test(NAME related_clock_structure COMMAND nocloom_unit "[related-clock]")
set_tests_properties(related_clock_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 120 LABELS "unit;quick;cdc")
add_test(NAME related_clock_public_structure COMMAND nocloom_unit "[related-clock-public]")
set_tests_properties(related_clock_public_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 180 LABELS "unit;quick;cdc")
add_executable(nocloom_related_clock_fixture generate_related_clock.cpp)
target_include_directories(nocloom_related_clock_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_related_clock_fixture PRIVATE nocloom_core nlohmann_json::nlohmann_json)
add_test(NAME related_clock_transactions
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_related_clock.py
    --fixture $<TARGET_FILE:nocloom_related_clock_fixture>
    --nocloom $<TARGET_FILE:nocloom_cli> --jobs 4
    --work ${CMAKE_CURRENT_BINARY_DIR}/related_clock_transactions)
set_tests_properties(related_clock_transactions PROPERTIES TIMEOUT 900 PROCESSORS 4
  LABELS "rtl;focused;cdc" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

# The adapter contract and the process contract run as two entries. Each
# keeps its scratch directories in the build tree.
# These checks start many short processes. Use a hang limit with margin over
# the observed 110 seconds under processor and disk load.
set(NOCLOOM_FRAMEWORK_TIMEOUT 600)
add_test(NAME simulation_engine_contract COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_sim_engine.py Contract)
add_test(NAME simulation_process_contract COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_sim_engine.py ProcessContract)
set_tests_properties(simulation_engine_contract PROPERTIES
  TIMEOUT ${NOCLOOM_FRAMEWORK_TIMEOUT} PROCESSORS 4
  LABELS "unit;simulation" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(256 simulation_engine_contract)
set_tests_properties(simulation_process_contract PROPERTIES
  TIMEOUT ${NOCLOOM_FRAMEWORK_TIMEOUT}
  LABELS "unit;simulation" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})


add_test(NAME simulation_metrics_contract COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_sim_metrics.py)
set_tests_properties(simulation_metrics_contract PROPERTIES TIMEOUT ${NOCLOOM_FRAMEWORK_TIMEOUT}
  LABELS "unit;simulation" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

foreach(contract IN ITEMS runner history adaptive probe)
  add_test(NAME suite_${contract}_contract
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_suite_${contract}.py -v)
  set_tests_properties(suite_${contract}_contract PROPERTIES
    TIMEOUT ${NOCLOOM_FRAMEWORK_TIMEOUT} LABELS "unit;verification"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
set_tests_properties(suite_runner_contract suite_adaptive_contract PROPERTIES PROCESSORS 4)

# ---- burst composition: AXI4 burst exchange composition (internal profile) ----
target_sources(nocloom_unit PRIVATE unit/axi4_exchange.cpp)
add_test(NAME axi4_exchange_structure COMMAND nocloom_unit "[axi4-exchange]")
set_tests_properties(axi4_exchange_structure PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit
  TIMEOUT 60 LABELS "unit;axi4_exchange")


add_test(NAME wide_wrap_packet_limits COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/wrap_packet_limits.py $<TARGET_FILE:nocloom_cli> ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(wide_wrap_packet_limits PROPERTIES TIMEOUT 240 LABELS "rtl;focused;ci")
add_test(NAME wide_wrap_windows COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/wide_wrap_windows.py $<TARGET_FILE:nocloom_cli> ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(wide_wrap_windows PROPERTIES TIMEOUT 600 LABELS "rtl;focused;ci")
add_test(NAME wide_wrap_start_words COMMAND nocloom_unit "[wrap-start-words]")
set_tests_properties(wide_wrap_start_words PROPERTIES TIMEOUT 120 LABELS "unit;quick;ci")
add_test(NAME shadowed_mappings_wide
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shadowed_mappings.py
    --cli $<TARGET_FILE:nocloom_cli> --group wide
    --work ${CMAKE_CURRENT_BINARY_DIR}/shadowed_mappings_wide)
set_tests_properties(shadowed_mappings_wide PROPERTIES TIMEOUT 300 LABELS "rtl;focused;ci")

# Local hold-discipline proofs of the width adapter pair.
add_executable(nocloom_formal2_fixture generate_formal2_adapter.cpp)
target_link_libraries(nocloom_formal2_fixture PRIVATE nocloom_core nlohmann_json::nlohmann_json)
target_include_directories(nocloom_formal2_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME formal2_prepare COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/run_formal2.py --fixture $<TARGET_FILE:nocloom_formal2_fixture>
  --work ${CMAKE_CURRENT_BINARY_DIR}/formal2_prepared --case prepare)
set_tests_properties(formal2_prepare PROPERTIES TIMEOUT 120 LABELS "formal;formal_inputs")
add_test(NAME formal2_adapter_axioms COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/run_formal2.py --fixture $<TARGET_FILE:nocloom_formal2_fixture>
  --work ${CMAKE_CURRENT_BINARY_DIR}/formal2_adapter_axioms --case adapter_axioms)
set_tests_properties(formal2_adapter_axioms PROPERTIES TIMEOUT 900 LABELS "formal;local_safety")

# Tracked-byte conservation, stall stability and reset safety proofs for 64B/128B adapters.
add_executable(nocloom_wide_adapter_formal_fixture generate_wide_adapter_formal.cpp)
target_link_libraries(nocloom_wide_adapter_formal_fixture PRIVATE nocloom_core nlohmann_json::nlohmann_json)
target_include_directories(nocloom_wide_adapter_formal_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME wide_adapter_formal COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/run_wide_adapter_formal.py
  --fixture $<TARGET_FILE:nocloom_wide_adapter_formal_fixture>
  --work ${CMAKE_CURRENT_BINARY_DIR}/wide_adapter_formal --jobs 4)
set_tests_properties(wide_adapter_formal PROPERTIES
  TIMEOUT 900 LABELS "formal;release" PROCESSORS 2 FIXTURES_SETUP wide_adapter_records)
nocloom_test_memory(2048 wide_adapter_formal)
list(APPEND NOCLOOM_PROOF_RECORDS --records ${CMAKE_CURRENT_BINARY_DIR}/wide_adapter_formal/proof_records.json)
list(APPEND NOCLOOM_PROOF_REQUIRED_PROPERTIES
  --require-property wide_adapter.req.serializer.128x64
  --require-property wide_adapter.req.deserializer.64x128
  --require-property wide_adapter.req.serializer.64x32
  --require-property wide_adapter.req.deserializer.32x64
  --require-property wide_adapter.rsp.serializer.128x64
  --require-property wide_adapter.rsp.assembler.64x128
  --require-property wide_adapter.rsp.serializer.64x32
  --require-property wide_adapter.rsp.assembler.32x64
  --require-property wide_adapter.rsp.assembler.32x128
  --require-property wide_adapter.rsp.assembler.4x128
  --require-property wide_pipe.half.64B
  --require-property wide_pipe.half.128B
  --require-property wide_switch.output.64B
  --require-property wide_switch.output.128B)
list(APPEND NOCLOOM_PROOF_FIXTURES wide_adapter_records)
add_test(NAME wide_crossing_formal COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/run_wide_crossing_formal.py
  --fixture $<TARGET_FILE:nocloom_async_fifo_fixture>
  --work ${CMAKE_CURRENT_BINARY_DIR}/wide_crossing_formal --jobs 4)
set_tests_properties(wide_crossing_formal PROPERTIES
  TIMEOUT 1200 LABELS "formal;release" PROCESSORS 2 FIXTURES_SETUP wide_crossing_records)
nocloom_test_memory(2048 wide_crossing_formal)
list(APPEND NOCLOOM_PROOF_RECORDS --records ${CMAKE_CURRENT_BINARY_DIR}/wide_crossing_formal/proof_records.json)
list(APPEND NOCLOOM_PROOF_REQUIRED_PROPERTIES
  --require-property wide_crossing.tracked_bit.w1184.d10.n2
  --require-property wide_crossing.tracked_bit.w592.d10.n2
  --require-property wide_crossing.tracked_bit.w1184.d4.n2
  --require-property wide_crossing.tracked_bit.w592.d4.n2
  --require-property wide_crossing.tracked_bit.w1184.d3.n2
  --require-property wide_crossing.tracked_bit.w592.d3.n2
  --require-property wide_crossing.tracked_bit.w1184.d2.n2
  --require-property wide_crossing.tracked_bit.w592.d2.n2
  --require-property wide_crossing.half_pipe.w1184.d4.n2
  --require-property wide_crossing.half_pipe.w592.d4.n2
  --require-property wide_crossing.half_pipe.w1184.d2.n2
  --require-property wide_crossing.half_pipe.w592.d2.n2)
list(APPEND NOCLOOM_PROOF_FIXTURES wide_crossing_records)

# Internal aligned-burst master outlet checks.
target_sources(nocloom_unit PRIVATE unit/axi4_outlet.cpp)
target_sources(nocloom_unit PRIVATE unit/atomic_engine.cpp)
target_sources(nocloom_unit PRIVATE unit/axi4_width_cut.cpp)
add_test(NAME axi4_width_cut_structure COMMAND nocloom_unit "[axi4-width-cut]")
set_tests_properties(axi4_width_cut_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/converter_stages.cpp)
add_test(NAME converter_stages_structure COMMAND nocloom_unit "[converter-stages]")
set_tests_properties(converter_stages_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
# The fixture cases of every source width run as verif_axi4_width_cut_* (tests/verif).
add_test(NAME axi4_outlet_structure COMMAND nocloom_unit "[axi4-outlet]")
set_tests_properties(axi4_outlet_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")
# The outlet and the upsize merge run as verif_axi4_outlet_* and
# verif_axi4_upsize_* (tests/verif).

add_test(NAME axi4_public_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_public.py
    --build ${PROJECT_BINARY_DIR} --source ${PROJECT_SOURCE_DIR}
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_public_installed
    --compiler ${CMAKE_CXX_COMPILER})
set_tests_properties(axi4_public_installed PROPERTIES
  TIMEOUT 900 PROCESSORS 4 LABELS "rtl;axi4;installed;focused")

add_test(NAME axi4_address48_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_public.py
    --build ${PROJECT_BINARY_DIR} --source ${PROJECT_SOURCE_DIR}
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_address48_installed
    --compiler ${CMAKE_CXX_COMPILER} --address48)
set_tests_properties(axi4_address48_installed PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;installed;focused")

add_test(NAME axi4_endpoint_addresses_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_public.py
    --build ${PROJECT_BINARY_DIR} --source ${PROJECT_SOURCE_DIR}
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_endpoint_addresses_installed
    --compiler ${CMAKE_CXX_COMPILER} --heterogeneous)
set_tests_properties(axi4_endpoint_addresses_installed PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;installed;focused")

add_test(NAME axi4_mixed_ingress_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_public.py
    --build ${PROJECT_BINARY_DIR} --source ${PROJECT_SOURCE_DIR}
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_mixed_ingress_installed
    --compiler ${CMAKE_CXX_COMPILER} --mixed)
set_tests_properties(axi4_mixed_ingress_installed PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;installed;focused")





# Dedicated target-side AHB transfer sequencing.
target_sources(nocloom_unit PRIVATE unit/ahb_outlet.cpp)
add_executable(nocloom_axi4_packetizer_fixture generate_axi4_packetizer.cpp)
target_link_libraries(nocloom_axi4_packetizer_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_axi4_packetizer_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
# The splitter alone: packet order and B absorption under random ready.
add_test(NAME axi4_packetizer_order
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_packetizer.py
    --fixture $<TARGET_FILE:nocloom_axi4_packetizer_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_packetizer_order)
set_tests_properties(axi4_packetizer_order PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;focused")
add_test(NAME axi4_packetizer_multi
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_packetizer_multi.py
    --fixture $<TARGET_FILE:nocloom_axi4_packetizer_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_packetizer_multi)
set_tests_properties(axi4_packetizer_multi PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;focused"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME stripe_formal_sby
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/stripe_formal.py
    --fixture $<TARGET_FILE:nocloom_axi4_packetizer_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/stripe_formal_sby)
set_tests_properties(stripe_formal_sby PROPERTIES TIMEOUT 600 PROCESSORS 1
  LABELS "formal;focused" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(1536 stripe_formal_sby)

add_test(NAME ahb_outlet_structure COMMAND nocloom_unit "[ahb-outlet]")
set_tests_properties(ahb_outlet_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")

target_sources(nocloom_unit PRIVATE unit/ahb_public.cpp)
add_test(NAME ahb_public_structure COMMAND nocloom_unit "[ahb-public]")
set_tests_properties(ahb_public_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/ahb5_exclusive.cpp)
add_test(NAME ahb5_exclusive_structure COMMAND nocloom_unit "[ahb5-exclusive]")
set_tests_properties(ahb5_exclusive_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick;ci")
add_test(NAME ahb_public_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_ahb_public.py
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
    --compiler ${CMAKE_CXX_COMPILER} --work ${CMAKE_CURRENT_BINARY_DIR}/ahb_public_installed)
set_tests_properties(ahb_public_installed PROPERTIES TIMEOUT 900 LABELS "rtl;installed;focused")
add_test(NAME ahb_target_protocol
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_ahb_public.py
    --build ${PROJECT_BINARY_DIR} --source ${PROJECT_SOURCE_DIR}
    --compiler ${CMAKE_CXX_COMPILER} --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/ahb_target_protocol --protocol-only)
set_tests_properties(ahb_target_protocol PROPERTIES TIMEOUT 900 LABELS "rtl;ahb;focused")

target_sources(nocloom_unit PRIVATE unit/graph_axi.cpp)
add_test(NAME graph_axi_structure COMMAND nocloom_unit "[graph-axi]")
set_tests_properties(graph_axi_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")

target_sources(nocloom_unit PRIVATE unit/graph_example.cpp)
add_test(NAME graph_example_structure COMMAND nocloom_unit "[graph-example]")
set_tests_properties(graph_example_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
add_test(NAME graph_example_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_graph_example.py
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
    --compiler ${CMAKE_CXX_COMPILER} --work ${CMAKE_CURRENT_BINARY_DIR}/graph_example_installed)
set_tests_properties(graph_example_installed PROPERTIES TIMEOUT 900 LABELS "rtl;installed;focused")

add_test(NAME graph_selective_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_graph_example.py
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
    --compiler ${CMAKE_CXX_COMPILER} --work ${CMAKE_CURRENT_BINARY_DIR}/graph_selective_installed
    --selective)
set_tests_properties(graph_selective_installed PROPERTIES TIMEOUT 900 LABELS "rtl;installed;focused")
target_sources(nocloom_unit PRIVATE unit/selective_graph.cpp)

add_test(NAME graph_cross_installed
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_graph_example.py
    --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
    --compiler ${CMAKE_CXX_COMPILER} --work ${CMAKE_CURRENT_BINARY_DIR}/graph_cross_installed
    --cross)
set_tests_properties(graph_cross_installed PROPERTIES TIMEOUT 900 LABELS "rtl;installed;focused")


# Clock placement derives real graph segments before CDC lowering.
target_sources(nocloom_unit PRIVATE unit/exchange_clocking.cpp)
nocloom_unit_shards(exchange_clocking 8 180 "unit;quick;cdc" "[exchange-clocking]~[endpoint-gate-names]")
nocloom_unit_shards(exchange_clocking_endpoint_names 4 180 "unit;quick;cdc" "[endpoint-gate-names]")

# The clocked graph networks (internal, endpoints, twelve domains, clock
# ratios) run as verif_graph_clocked_* (tests/verif).
# Beat rates through one crossing per direction against the same network in one domain.
add_test(NAME graph_clocked_throughput
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_graph_clocked_throughput.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/graph_clocked_throughput)
set_tests_properties(graph_clocked_throughput PROPERTIES TIMEOUT 1800 LABELS "rtl;cdc;graph")

target_sources(nocloom_unit PRIVATE unit/graph_clocked_example.cpp)
nocloom_unit_shards(graph_clocked_example_structure 5 120 "unit;quick;cdc" "[graph-clocked-example]")
foreach(mode IN ITEMS endpoints twelve)
  add_test(NAME graph_clocked_installed_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_graph_clocked_example.py
      --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
      --compiler ${CMAKE_CXX_COMPILER} --work ${CMAKE_CURRENT_BINARY_DIR}/graph_clocked_installed_${mode}
      --mode ${mode})
  set_tests_properties(graph_clocked_installed_${mode} PROPERTIES TIMEOUT 600 LABELS "rtl;installed;cdc;focused")
endforeach()

target_sources(nocloom_unit PRIVATE unit/apb_burst_outlet.cpp)
add_test(NAME apb_burst_outlet_structure COMMAND nocloom_unit "[apb-burst-outlet]")
set_tests_properties(apb_burst_outlet_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")

foreach(dialect IN ITEMS apb3 apb2)
  foreach(check IN ITEMS scoreboard fault)
    add_test(NAME apb_write_contract_${dialect}_${check}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/apb_write_contract.py
        --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/apb_write_contract
        --dialect ${dialect} --check ${check})
    set_tests_properties(apb_write_contract_${dialect}_${check} PROPERTIES
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 45 LABELS "rtl;quick;ci")
  endforeach()
endforeach()

target_sources(nocloom_unit PRIVATE unit/apb_burst_example.cpp)
nocloom_unit_shards(apb_burst_example_structure 4 120 "unit;quick" "[apb-burst-example]")
foreach(mode IN ITEMS funnel graph clocked)
  add_test(NAME apb_burst_installed_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_apb_public.py
      --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
      --compiler ${CMAKE_CXX_COMPILER}
      --work ${CMAKE_CURRENT_BINARY_DIR}/apb_burst_installed_${mode}
      --mode ${mode})
  set_tests_properties(apb_burst_installed_${mode} PROPERTIES TIMEOUT 900 LABELS "rtl;installed;focused")
endforeach()
add_executable(nocloom_timeout_outlet_fixture generate_timeout_outlet.cpp)
target_link_libraries(nocloom_timeout_outlet_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_timeout_outlet_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME target_timeout_cycles
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/target_timeout_cycles.py
    --fixture $<TARGET_FILE:nocloom_timeout_outlet_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_timeout_cycles --jobs 2)
set_tests_properties(target_timeout_cycles PROPERTIES TIMEOUT 60 LABELS "rtl;focused;ci"
  PROCESSORS 2 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME target_timeout_formal_benches
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/timeout_formal_bench_test.py
    --fixture $<TARGET_FILE:nocloom_timeout_outlet_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_timeout_formal_benches)
set_tests_properties(target_timeout_formal_benches PROPERTIES TIMEOUT 60 LABELS "unit;quick"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
foreach(kind IN ITEMS apb4 apb3 axi4_lite ahb_lite axi4)
  # The AXI4-Lite outlet safety checks run bounded to 12 cycles. Expiry
  # reachability needs a 1030-frame trace and is covered by
  # verif_target_timeouts_negative. The other outlets are proved unbounded.
  # The AXI4 proof and directed expiry witness also run with two bursts in flight.
  if(kind STREQUAL "axi4_lite")
    set(formal_mode_args --mode bmc --depth 12 --tasks check)
  elseif(kind STREQUAL "axi4")
    set(formal_mode_args --capacities 1,2 --timeout 360)
  else()
    set(formal_mode_args)
  endif()
  add_test(NAME target_timeout_formal_${kind}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_timeout_formal.py
      --fixture $<TARGET_FILE:nocloom_timeout_outlet_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/target_timeout_formal_${kind} --kind ${kind}
      ${formal_mode_args})
  set_tests_properties(target_timeout_formal_${kind} PROPERTIES TIMEOUT 600 LABELS "formal;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
add_test(NAME target_timeout_formal_axi4_shared
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_timeout_formal.py
    --fixture $<TARGET_FILE:nocloom_timeout_outlet_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_timeout_formal_axi4_shared --kind axi4
    --tasks shared,shared_cover --cycles 16 --depth 60)
set_tests_properties(target_timeout_formal_axi4_shared PROPERTIES TIMEOUT 180 LABELS "formal;release"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# APB initiators mixed with AXI sources and supported target protocols.
foreach(apb_mode IN ITEMS graph tree clocked funnel apb4_tree timeout selective multi narrow narrow_clocked apb5 apb5_clocked apb5_data apb5_data_clocked)
  # The APB5 cases simulate two at a time on their two processors.
  set(apb_jobs)
  if(apb_mode MATCHES "^apb5")
    set(apb_jobs --jobs 2)
  endif()
  add_test(NAME apb_initiator_${apb_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_apb_initiator.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/apb_initiator_${apb_mode}
      --mode ${apb_mode} ${apb_jobs})
  set_tests_properties(apb_initiator_${apb_mode} PROPERTIES TIMEOUT 1200 LABELS "rtl;axi4;apb;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
set_tests_properties(apb_initiator_apb5 apb_initiator_apb5_clocked
  apb_initiator_apb5_data apb_initiator_apb5_data_clocked PROPERTIES
  LABELS "rtl;axi4;apb;focused;ci" PROCESSORS 2)
nocloom_test_memory(2048 apb_initiator_apb5 apb_initiator_apb5_clocked apb_initiator_apb5_data apb_initiator_apb5_data_clocked)
# AHB-Lite initiators: every HBURST, BUSY, ERROR, early ends and width conversion.
foreach(ahb_mode IN ITEMS switch wide clocked ahb5 ahb5_clocked cache)
  set(ahb_jobs)
  set(ahb_processors 2)
  if(ahb_mode STREQUAL "ahb5")
    set(ahb_jobs --jobs 4)
    set(ahb_processors 4)
  endif()
  add_test(NAME ahb_initiator_${ahb_mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_ahb_initiator.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ahb_initiator_${ahb_mode}
      --mode ${ahb_mode} ${ahb_jobs})
  set_tests_properties(ahb_initiator_${ahb_mode} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;ahb;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} PROCESSORS ${ahb_processors})
  nocloom_test_memory(9472 ahb_initiator_${ahb_mode})
endforeach()
set_property(TEST ahb_initiator_ahb5 ahb_initiator_cache APPEND PROPERTY LABELS ci)
foreach(ahb_mode IN ITEMS switch wide)
  add_test(NAME ahb_initiator_${ahb_mode}_net64
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_ahb_initiator.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/ahb_initiator_${ahb_mode}_net64
      --mode ${ahb_mode} --network-width 64)
  set_tests_properties(ahb_initiator_${ahb_mode}_net64 PROPERTIES TIMEOUT 300
    LABELS "rtl;axi4;ahb;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(2048 ahb_initiator_${ahb_mode}_net64)
endforeach()
foreach(mode IN ITEMS single mixed clocked)
  add_test(NAME ahb5_domain_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ahb5_domain.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ahb5_domain_${mode}
      --mode ${mode})
  set_tests_properties(ahb5_domain_${mode} PROPERTIES TIMEOUT 120 LABELS "rtl;ahb;focused;ci"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AHB5 exclusive transfers and user signals: AHB5 and AXI4 owners of network and target monitors,
# HAUSER, HWUSER and HRUSER through width conversion, on one clock and across clock domains.
add_test(NAME ahb5_exclusive_user
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ahb5_exclusive_user.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ahb5_exclusive_user)
set_tests_properties(ahb5_exclusive_user PROPERTIES TIMEOUT 300
  LABELS "rtl;axi4;ahb;focused;ci" PROCESSORS 2
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
nocloom_test_memory(1024 ahb5_exclusive_user)
add_test(NAME ahb5_exclusive_pair
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ahb5_exclusive_pair.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ahb5_exclusive_pair)
set_tests_properties(ahb5_exclusive_pair PROPERTIES TIMEOUT 120 LABELS "rtl;ahb;focused;ci"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} PROCESSORS 2)
nocloom_test_memory(1024 ahb5_exclusive_pair)
if(NOCLOOM_TOOL_yosys)
  add_test(NAME ahb5_exclusive_pair_formal
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ahb5_exclusive_pair.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ahb5_exclusive_pair_formal
      --yosys ${NOCLOOM_TOOL_yosys})
  set_tests_properties(ahb5_exclusive_pair_formal PROPERTIES TIMEOUT 240 LABELS "formal;ahb;ci"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  nocloom_test_memory(3072 ahb5_exclusive_pair_formal)
endif()
foreach(mode IN ITEMS single clocked zero pipeline wrap)
  add_test(NAME ahb5_response_user_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ahb5_response_user.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/ahb5_response_user_${mode}
      --mode ${mode})
  set_tests_properties(ahb5_response_user_${mode} PROPERTIES TIMEOUT 120
    LABELS "rtl;ahb;focused;ci" WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AXI3 initiators: two-bit AxLOCK, WID, width conversion and exclusive pairs; AXI3
# targets (axi3_target): WID in AW order with two bursts in flight, AxLOCK 0b01 in target mode.
foreach(axi3_case IN ITEMS initiator_switch:switch initiator_wide:wide target:target lock:lock)
  string(REPLACE ":" ";" axi3_parts ${axi3_case})
  list(GET axi3_parts 0 axi3_name)
  list(GET axi3_parts 1 axi3_mode)
  add_test(NAME axi3_${axi3_name}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi3.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi3_${axi3_name}
      --mode ${axi3_mode})
  set_tests_properties(axi3_${axi3_name} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;axi3;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Constant AxUSER bits at AXI4, AXI3 and AXI4-Lite targets of a network without user flags.
add_test(NAME constant_user_cli
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/constant_user.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/constant_user_cli
    --mode cli)
set_tests_properties(constant_user_cli PROPERTIES TIMEOUT 120 LABELS "config;quick;ci")
foreach(mode IN ITEMS axi4 axi4_timeout axi3 axi4_lite)
  add_test(NAME constant_user_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/constant_user.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/constant_user_${mode}
      --mode ${mode})
  set_tests_properties(constant_user_${mode} PROPERTIES TIMEOUT 120 LABELS "rtl;axi4;focused;ci"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Exclusive access (AXI A7.2): network monitors, target mode and the default.
foreach(mode IN ITEMS graph wide funnel split split_none)
  add_test(NAME exclusive_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_exclusive.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_${mode}
      --mode ${mode})
  set_tests_properties(exclusive_${mode} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Exclusive access: a read that overtakes a held write, and clearing ranges.
foreach(mode IN ITEMS graph wide)
  add_test(NAME exclusive_order_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_exclusive_order.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_order_${mode}
      --mode ${mode})
  set_tests_properties(exclusive_order_${mode} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Multiple outstanding bursts: per-ID source tracking and multi-burst AXI4 targets;
# the clocked modes cross two clock domains with the response tag in every FIFO.
foreach(mode IN ITEMS graph routes funnel first extremes many clocked clocked_slow clocked_fast
    clocked_extremes clocked_entry)
  add_test(NAME multi_outstanding_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_multi_outstanding.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/multi_outstanding_${mode}
      --mode ${mode})
  set_tests_properties(multi_outstanding_${mode} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  # The same scenarios with a W stream running ahead of AW and random target
  # AW/W/AR backpressure.
  add_test(NAME multi_outstanding_${mode}_wahead
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_multi_outstanding.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/multi_outstanding_${mode}_wahead --mode ${mode})
  set_tests_properties(multi_outstanding_${mode}_wahead PROPERTIES TIMEOUT 1800
    LABELS "rtl;axi4;focused" ENVIRONMENT NOCLOOM_MO_W_AHEAD=1
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# AXI4-Lite sources with shared read/write capacity: one ordering key per direction;
# with bounded packets, next to exclusive targets and at multi-transaction outlets.
foreach(mode IN ITEMS graph routes funnel mixed wide64 bounded exclusive multi_target clocked
    clocked_bounded perwidth)
  add_test(NAME lite_outstanding_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_lite_outstanding.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/lite_outstanding_${mode}
      --mode ${mode})
  set_tests_properties(lite_outstanding_${mode} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Exclusive access with several bursts in flight per source: contention,
# deterministic outcomes next to other IDs' traffic, and reset mid-flight.
foreach(mode IN ITEMS graph funnel)
  add_test(NAME exclusive_outstanding_${mode}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_exclusive_outstanding.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_outstanding_${mode}
      --mode ${mode})
  set_tests_properties(exclusive_outstanding_${mode} PROPERTIES TIMEOUT 1800 LABELS "rtl;axi4;focused"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
add_executable(nocloom_treadle_fixture generate_treadle.cpp)
target_link_libraries(nocloom_treadle_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_treadle_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
foreach(case IN ITEMS dynamic formal)
  add_test(NAME arbiter_library_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_treadle.py
      --fixture $<TARGET_FILE:nocloom_treadle_fixture>
      --work ${CMAKE_CURRENT_BINARY_DIR}/arbiter_library_${case} --case ${case})
  set_tests_properties(arbiter_library_${case} PROPERTIES TIMEOUT 3600 WORKING_DIRECTORY
    ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
set_tests_properties(arbiter_library_dynamic PROPERTIES LABELS "arbiter;rtl;focused")
set_tests_properties(arbiter_library_formal PROPERTIES LABELS "arbiter;formal" TIMEOUT 7200)

# Arbitration configuration; the networks under each policy run as
# verif_arbitration (tests/verif).
target_sources(nocloom_unit PRIVATE unit/arbitration.cpp unit/dependency_graph.cpp)
add_test(NAME arbitration_config COMMAND nocloom_unit "[arbitration-config]")
set_tests_properties(arbitration_config PROPERTIES TIMEOUT 120 LABELS "unit;config;arbiter")
target_sources(nocloom_unit PRIVATE unit/register_bank.cpp unit/log_bank_target.cpp
  unit/error_log.cpp)
add_executable(nocloom_register_window_definition register_window_definition.cpp)
target_link_libraries(nocloom_register_window_definition PRIVATE nocloom_core)
target_compile_options(nocloom_register_window_definition PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
add_test(NAME register_window_transactions
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/register_window.py
    --fixture $<TARGET_FILE:nocloom_register_window_definition>
    --work ${CMAKE_CURRENT_BINARY_DIR}/register_window)
set_tests_properties(register_window_transactions PROPERTIES TIMEOUT 180
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 1)
nocloom_test_memory(2560 register_window_transactions)
# One network per test: each simulation compiles alone and the tests run in parallel.
foreach(case IN ITEMS single backward audit32 sparse window_4m parts_none parts_audit parts_user
    parts_whole parts_revision parts_chain parts_two parts_every crossed_1250_3333
    crossed_3333_1250 crossed_2000_2000 crossed_1000_7919)
  add_test(NAME log_bank_access_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_bank_access.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/log_bank_access
      --case ${case})
  set_tests_properties(log_bank_access_${case} PROPERTIES TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 1
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
endforeach()
foreach(case IN ITEMS default_bank fixed_bank cut_revision alarm_fault)
  add_test(NAME log_bank_covered_access_${case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_bank_access.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/log_bank_covered_access
      --case covered_${case})
  set_tests_properties(log_bank_covered_access_${case} PROPERTIES TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} LABELS "rtl;focused;ci" PROCESSORS 1
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
endforeach()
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
add_executable(nocloom_log_clock_bindings log_clock_bindings.cpp)
target_include_directories(nocloom_log_clock_bindings PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_log_clock_bindings PRIVATE nocloom_io nlohmann_json::nlohmann_json)
target_compile_options(nocloom_log_clock_bindings PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)
set(log_clock_renaming_command
  ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/log_clock_bindings.py
  --fixture $<TARGET_FILE:nocloom_log_clock_bindings>
  --cli $<TARGET_FILE:nocloom_cli>
  --clocked-example ${PROJECT_SOURCE_DIR}/examples/axi4_graph_clocked.yaml
  --mode-example ${PROJECT_SOURCE_DIR}/examples/mode_remap.yaml)
add_test(NAME log_clock_renaming COMMAND ${log_clock_renaming_command}
  --work ${CMAKE_CURRENT_BINARY_DIR}/log_clock_renaming --cases boundaries)
set_tests_properties(log_clock_renaming PROPERTIES TIMEOUT 270
  LABELS "structure;quick;ci" PROCESSORS 1)
add_test(NAME log_clock_renaming_wide COMMAND ${log_clock_renaming_command}
  --work ${CMAKE_CURRENT_BINARY_DIR}/log_clock_renaming_wide --cases interior)
set_tests_properties(log_clock_renaming_wide PROPERTIES TIMEOUT 150 LABELS "structure;release")

add_test(NAME error_log_plan COMMAND nocloom_unit "[error-log]")
set_tests_properties(error_log_plan PROPERTIES TIMEOUT 120 LABELS "unit;edit")

add_test(NAME axi4_packetizer_multi_cdc
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_packetizer_multi_cdc.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_packetizer_multi_cdc)
set_tests_properties(axi4_packetizer_multi_cdc PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;focused;cdc"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})


add_executable(nocloom_axi4_width_cut_multi_fixture generate_axi4_width_cut_multi.cpp)
target_link_libraries(nocloom_axi4_width_cut_multi_fixture PRIVATE nocloom_core)
target_include_directories(nocloom_axi4_width_cut_multi_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME axi4_width_cut_multi
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_axi4_width_cut_multi.py
    --fixture $<TARGET_FILE:nocloom_axi4_width_cut_multi_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_width_cut_multi)
set_tests_properties(axi4_width_cut_multi PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;focused"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})


foreach(mode funnel graph)
  add_test(NAME exclusive_outstanding_${mode}_configuration
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_exclusive_outstanding.py
      --cli $<TARGET_FILE:nocloom_cli> --mode ${mode} --configuration-only
      --work ${CMAKE_CURRENT_BINARY_DIR}/exclusive_outstanding_${mode}_configuration)
  set_tests_properties(exclusive_outstanding_${mode}_configuration PROPERTIES TIMEOUT 180 LABELS "unit;quick")
endforeach()

add_test(NAME conversion_configuration
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_conversion_configuration.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/conversion_configuration)
set_tests_properties(conversion_configuration PROPERTIES TIMEOUT 180 LABELS "unit;quick")

add_executable(nocloom_mesh_topology_unit unit/mesh_topology.cpp)
target_include_directories(nocloom_mesh_topology_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_mesh_topology_unit PRIVATE nocloom_core Catch2::Catch2WithMain)
target_compile_options(nocloom_mesh_topology_unit PRIVATE $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>)

add_executable(nocloom_tree_topology_unit unit/tree_topology.cpp)
target_include_directories(nocloom_tree_topology_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_tree_topology_unit PRIVATE nocloom_core Catch2::Catch2WithMain)
add_test(NAME tree_topology_structure COMMAND nocloom_tree_topology_unit)
set_tests_properties(tree_topology_structure PROPERTIES TIMEOUT 60 LABELS "unit;topology")

add_executable(nocloom_path_report_unit unit/path_report.cpp)
target_include_directories(nocloom_path_report_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_path_report_unit PRIVATE nocloom_config nocloom_core
  nlohmann_json::nlohmann_json Catch2::Catch2WithMain)
target_compile_definitions(nocloom_path_report_unit PRIVATE NOCLOOM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME path_report_structure COMMAND nocloom_path_report_unit)
set_tests_properties(path_report_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick;ci")
add_test(NAME path_report_cli
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/path_report_cli.py
    --cli $<TARGET_FILE:nocloom_cli> --examples ${PROJECT_SOURCE_DIR}/examples
    --work ${CMAKE_CURRENT_BINARY_DIR}/path_report_cli)
set_tests_properties(path_report_cli PROPERTIES TIMEOUT 120 LABELS "config;quick;ci")
add_test(NAME path_report_separate_examples
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/path_report_cli.py
    --cli $<TARGET_FILE:nocloom_cli> --examples ${PROJECT_SOURCE_DIR}/examples
    --work ${CMAKE_CURRENT_BINARY_DIR}/path_report_separate_examples --separate-examples --jobs 4)
set_tests_properties(path_report_separate_examples PROPERTIES TIMEOUT 300 LABELS "config;ci"
  PROCESSORS 4)
add_test(NAME external_components_cli
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/external_components_cli.py
    --cli $<TARGET_FILE:nocloom_cli> --examples ${PROJECT_SOURCE_DIR}/examples
    --work ${CMAKE_CURRENT_BINARY_DIR}/external_components_cli)
set_tests_properties(external_components_cli PROPERTIES TIMEOUT 120 LABELS "config;quick;ci")
add_test(NAME component_wait_bench
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/component_wait_bench.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/component_wait_bench)
set_tests_properties(component_wait_bench PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  TIMEOUT 300 LABELS "rtl;focused;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1024 component_wait_bench)
add_test(NAME component_wait_formal
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/component_wait_formal.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/component_wait_formal)
set_tests_properties(component_wait_formal PROPERTIES TIMEOUT 900 LABELS "formal;focused")
nocloom_test_memory(2816 component_wait_formal)
# The synthesis inputs: the bundle sources, the kept wrapper modules, the preserve list and the
# cells of the CDC constraints after Yosys synthesis.
if(NOCLOOM_TOOL_yosys)
  add_test(NAME synthesis_inputs
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/synthesis_inputs.py
      --cli $<TARGET_FILE:nocloom_cli> --source ${PROJECT_SOURCE_DIR}
      --yosys ${NOCLOOM_TOOL_yosys} --work ${CMAKE_CURRENT_BINARY_DIR}/synthesis_inputs)
  set_tests_properties(synthesis_inputs PROPERTIES TIMEOUT 120 LABELS "config;quick;ci")
endif()
add_executable(nocloom_timing_results_unit unit/timing_results.cpp)
target_link_libraries(nocloom_timing_results_unit PRIVATE nocloom_config nocloom_core
  nlohmann_json::nlohmann_json Catch2::Catch2WithMain)
target_compile_definitions(nocloom_timing_results_unit PRIVATE NOCLOOM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
# One process per group of cases keeps each run well inside its time limit with sanitizers.
add_test(NAME timing_results_structure
  COMMAND nocloom_timing_results_unit "~[fit]~[plan]~[paths]~[rw]~[report]")
set_tests_properties(timing_results_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick;ci")
foreach(part IN ITEMS fit plan paths rw report)
  add_test(NAME timing_results_${part} COMMAND nocloom_timing_results_unit "[${part}]")
  set_tests_properties(timing_results_${part} PROPERTIES TIMEOUT 120 LABELS "unit;quick;ci")
endforeach()
add_test(NAME timing_results_cli
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/timing_results_cli.py
    --cli $<TARGET_FILE:nocloom_cli> --examples ${PROJECT_SOURCE_DIR}/examples
    --work ${CMAKE_CURRENT_BINARY_DIR}/timing_results_cli)
set_tests_properties(timing_results_cli PROPERTIES TIMEOUT 120 LABELS "config;quick;ci")
add_executable(nocloom_link_pipeline_unit unit/link_pipeline.cpp)
target_include_directories(nocloom_link_pipeline_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_link_pipeline_unit PRIVATE nocloom_config nocloom_core
  nlohmann_json::nlohmann_json Catch2::Catch2WithMain)
add_test(NAME link_pipeline_structure COMMAND nocloom_link_pipeline_unit)
set_tests_properties(link_pipeline_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")
target_sources(nocloom_unit PRIVATE unit/link_parity.cpp)
add_test(NAME link_parity_structure COMMAND nocloom_unit "[link-parity]")
set_tests_properties(link_parity_structure PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/unit TIMEOUT 120
  LABELS "unit;quick;ci" PROCESSORS 1)
# Link parity: equal traffic with and without parity, and single and double bit flips at every
# fault position (link_parity_bench.py). The full fault sweeps run at release, a sample in CI.
add_test(NAME link_parity_traffic
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_parity.py
    --cli $<TARGET_FILE:nocloom_cli> --traffic
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_parity_traffic)
set_tests_properties(link_parity_traffic PROPERTIES TIMEOUT 300 LABELS "rtl;focused;ci" PROCESSORS 1)
# Every header bit of decode miss answers with even and odd counts, with header parity alone and
# with both parts.
add_test(NAME link_parity_faults_miss
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_parity.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --faults miss --work ${CMAKE_CURRENT_BINARY_DIR}/link_parity_faults_miss)
set_tests_properties(link_parity_faults_miss PROPERTIES
  TIMEOUT 300 LABELS "rtl;focused;ci" PROCESSORS 1)
foreach(kind single clocked bypass sample wide wide_sample)
  set(parity_arguments --faults ${kind})
  set(parity_labels "rtl;release")
  if(kind STREQUAL "bypass")
    set(parity_arguments --faults single --bypass 1)
  elseif(kind STREQUAL "sample")
    set(parity_arguments --faults single --subset 37)
    set(parity_labels "rtl;focused;ci")
  elseif(kind STREQUAL "wide_sample")
    set(parity_arguments --faults wide --subset 397)
    set(parity_labels "rtl;focused;ci")
  endif()
  add_test(NAME link_parity_faults_${kind}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_parity.py
      --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
      ${parity_arguments} --work ${CMAKE_CURRENT_BINARY_DIR}/link_parity_faults_${kind})
  set_tests_properties(link_parity_faults_${kind} PROPERTIES
    TIMEOUT 600 LABELS "${parity_labels}" PROCESSORS 1)
endforeach()
add_test(NAME link_parity_log
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_parity_log.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_parity_log)
set_tests_properties(link_parity_log PROPERTIES TIMEOUT 120 LABELS "rtl;focused;ci" PROCESSORS 2)
add_executable(nocloom_link_pipeline_fixture generate_link_pipeline.cpp)
target_include_directories(nocloom_link_pipeline_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_link_pipeline_fixture PRIVATE nocloom_core)
add_test(NAME link_pipeline_transactions
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_pipeline.py
    --fixture $<TARGET_FILE:nocloom_link_pipeline_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_pipeline_transactions)
set_tests_properties(link_pipeline_transactions PROPERTIES TIMEOUT 300 LABELS "rtl;focused" PROCESSORS 4)
add_executable(nocloom_qos_pipeline_fixture generate_qos_pipeline.cpp)
target_include_directories(nocloom_qos_pipeline_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(nocloom_qos_pipeline_fixture PRIVATE nocloom_core)
add_test(NAME qos_pipeline_transactions
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_qos_pipeline.py
    --fixture $<TARGET_FILE:nocloom_qos_pipeline_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/qos_pipeline_transactions)
set_tests_properties(qos_pipeline_transactions PROPERTIES TIMEOUT 300 LABELS "rtl;focused" PROCESSORS 4)
add_test(NAME link_pipeline_network
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_pipeline.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/link_pipeline_network)
set_tests_properties(link_pipeline_network PROPERTIES TIMEOUT 900 LABELS "rtl;axi4;focused" PROCESSORS 4)
add_test(NAME link_pipeline_static_bypass
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_pipeline.py
    --cli $<TARGET_FILE:nocloom_cli> --static-bypass
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_pipeline_static_bypass)
set_tests_properties(link_pipeline_static_bypass PROPERTIES
  TIMEOUT 300 LABELS "rtl;axi4;focused;ci" PROCESSORS 2)
nocloom_test_memory(1024 link_pipeline_static_bypass)
add_test(NAME link_pipeline_stage_lists
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_pipeline.py
    --cli $<TARGET_FILE:nocloom_cli> --stage-lists
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_pipeline_stage_lists)
set_tests_properties(link_pipeline_stage_lists PROPERTIES
  TIMEOUT 600 LABELS "rtl;axi4;focused;ci" PROCESSORS 2)
add_test(NAME link_pipeline_config
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_link_pipeline.py
    --cli $<TARGET_FILE:nocloom_cli> --configuration-only
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_pipeline_config)
set_tests_properties(link_pipeline_config PROPERTIES TIMEOUT 120 LABELS "config;quick")

add_test(NAME fixed_qos_arbiter
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_fixed_qos.py
    --fixture $<TARGET_FILE:nocloom_treadle_fixture> --cli $<TARGET_FILE:nocloom_cli>
    --network-fixture $<TARGET_FILE:nocloom_verif_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/fixed_qos_arbiter)
set_tests_properties(fixed_qos_arbiter PROPERTIES TIMEOUT 600 PROCESSORS 4 LABELS "rtl;arbiter;focused")
add_test(NAME fixed_qos_axi
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_fixed_qos.py
    --fixture $<TARGET_FILE:nocloom_treadle_fixture> --cli $<TARGET_FILE:nocloom_cli>
    --network-fixture $<TARGET_FILE:nocloom_verif_fixture> --only axi
    --work ${CMAKE_CURRENT_BINARY_DIR}/fixed_qos_axi)
set_tests_properties(fixed_qos_axi PROPERTIES TIMEOUT 300 PROCESSORS 2 LABELS "rtl;arbiter;focused;ci")
# An upgrade packet waits in the network entry while the next request replaces its other fields.
foreach(width IN ITEMS 64 128)
  add_test(NAME qos_upgrade_width_${width}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/qos_upgrade_width_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/qos_upgrade_width
      --width ${width})
  set_tests_properties(qos_upgrade_width_${width} PROPERTIES TIMEOUT 60 PROCESSORS 1
    LABELS "rtl;arbiter;focused;ci")
endforeach()
foreach(shape IN ITEMS plain packets issue single unreachable common common_packets wide)
  add_test(NAME qos_upgrade_class_${shape}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/qos_upgrade_class_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/qos_upgrade_class
      --shape ${shape})
  set_tests_properties(qos_upgrade_class_${shape} PROPERTIES TIMEOUT 60 PROCESSORS 1
    LABELS "rtl;arbiter;focused;ci")
endforeach()
foreach(shape IN ITEMS miss_first hit_first unreachable)
  add_test(NAME miss_class_order_${shape}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/miss_class_order_bench.py
      --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/miss_class_order
      --shape ${shape})
  set_tests_properties(miss_class_order_${shape} PROPERTIES TIMEOUT 60 PROCESSORS 1
    LABELS "rtl;axi4;focused;ci")
endforeach()
add_test(NAME qos_endpoint_combinations
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/qos_endpoint_combinations.py
    --cli $<TARGET_FILE:nocloom_cli> --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/qos_endpoint_combinations)
set_tests_properties(qos_endpoint_combinations PROPERTIES
  TIMEOUT 240 PROCESSORS 2 LABELS "rtl;arbiter;focused;ci")
add_test(NAME shaper_byte_rate
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_shaper_byte_rate.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/shaper_byte_rate)
set_tests_properties(shaper_byte_rate PROPERTIES TIMEOUT 120 LABELS "rtl;arbiter;edit")
add_test(NAME fixed_qos_configuration COMMAND nocloom_unit "[fixed-qos]")
set_tests_properties(fixed_qos_configuration PROPERTIES TIMEOUT 120 LABELS "unit;config;arbiter")


add_test(NAME upsize_context_structure COMMAND nocloom_unit "[upsize-context]")
set_tests_properties(upsize_context_structure PROPERTIES TIMEOUT 60 LABELS "unit;quick")





add_test(NAME apb_cadence_structure COMMAND nocloom_unit "[apb-cadence]")
set_tests_properties(apb_cadence_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick")

# Artifact bytes must not depend on the run or on the compiler: C++ leaves
# argument evaluation order unspecified and GCC and Clang choose differently
# (verif_examples and verif_determinism_compilers, tests/verif/cases.cmake).
# The second compiler must come from the other family. Configure checks it
# the way the test uses it: a CMake project with the same generator and
# toolchain file builds a static library and a program that runs on this
# host. The test then reuses every tool path that check resolved
# (other_cxx_tools.cmake), so a different PATH when the test runs cannot
# swap in an archiver or linker that configure did not check. An explicit
# NOCLOOM_OTHER_CXX that fails is an error and is never replaced by a search
# of PATH. A host without a second compiler opts out with
# NOCLOOM_DETERMINISM_COMPILERS=OFF: the case is then not registered and
# configure says so; every other tool stays required.
option(NOCLOOM_DETERMINISM_COMPILERS "Register verif_determinism_compilers (needs a second C++20 compiler)" ON)
set(nocloom_other_cxx "")
set(nocloom_other_cxx_tools "")

function(nocloom_cxx_family id out)
  if(id STREQUAL "GNU")
    set(${out} GNU PARENT_SCOPE)
  elseif(id MATCHES "Clang")
    set(${out} Clang PARENT_SCOPE)
  else()
    set(${out} "${id}" PARENT_SCOPE)
  endif()
endfunction()

# Sets <prefix>_ok, <prefix>_reason, <prefix>_id and <prefix>_dir.
function(nocloom_probe_other_cxx candidate prefix)
  set(source ${CMAKE_CURRENT_BINARY_DIR}/other_cxx_probe/source)
  string(SHA256 key "${candidate}|${CMAKE_GENERATOR}|${CMAKE_MAKE_PROGRAM}|${CMAKE_TOOLCHAIN_FILE}|$ENV{PATH}")
  string(SUBSTRING ${key} 0 16 key)
  set(dir ${CMAKE_CURRENT_BINARY_DIR}/other_cxx_probe/${key})
  set(${prefix}_dir ${dir} PARENT_SCOPE)
  set(${prefix}_ok FALSE PARENT_SCOPE)
  set(toolchain "")
  if(CMAKE_TOOLCHAIN_FILE)
    set(toolchain -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE})
  endif()
  execute_process(COMMAND ${CMAKE_COMMAND} -S ${source} -B ${dir} -G ${CMAKE_GENERATOR}
      -DCMAKE_CXX_COMPILER=${candidate} -DCMAKE_BUILD_TYPE=Release
      -DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM} ${toolchain}
    RESULT_VARIABLE status OUTPUT_FILE ${dir}.configure.log ERROR_FILE ${dir}.configure.log)
  if(NOT status EQUAL 0)
    set(${prefix}_reason "CMake cannot configure a project with it (${dir}.configure.log)" PARENT_SCOPE)
    return()
  endif()
  execute_process(COMMAND ${CMAKE_COMMAND} --build ${dir}
    RESULT_VARIABLE status OUTPUT_FILE ${dir}.build.log ERROR_FILE ${dir}.build.log)
  if(NOT status EQUAL 0)
    set(${prefix}_reason "it cannot build a static library and a program (${dir}.build.log)" PARENT_SCOPE)
    return()
  endif()
  execute_process(COMMAND ${dir}/probe${CMAKE_EXECUTABLE_SUFFIX} RESULT_VARIABLE status
    OUTPUT_QUIET ERROR_QUIET)
  if(NOT status EQUAL 0)
    set(${prefix}_reason "the program it builds does not run on this host" PARENT_SCOPE)
    return()
  endif()
  file(READ ${dir}/compiler-id.txt id)
  set(${prefix}_id "${id}" PARENT_SCOPE)
  string(REGEX REPLACE " .*" "" id "${id}")
  nocloom_cxx_family("${id}" other)
  nocloom_cxx_family("${CMAKE_CXX_COMPILER_ID}" main)
  if(other STREQUAL main)
    set(${prefix}_reason "it is ${id} like the main compiler, and the check compares two compiler families"
      PARENT_SCOPE)
    return()
  endif()
  set(${prefix}_ok TRUE PARENT_SCOPE)
endfunction()

if(NOT NOCLOOM_DETERMINISM_COMPILERS)
  message(STATUS "NOT RUN: verif_determinism_compilers (NOCLOOM_DETERMINISM_COMPILERS=OFF)")
else()
  set(nocloom_probe_source ${CMAKE_CURRENT_BINARY_DIR}/other_cxx_probe/source)
  file(WRITE ${nocloom_probe_source}/CMakeLists.txt "cmake_minimum_required(VERSION 3.24)\n"
    "project(nocloom_other_cxx_probe LANGUAGES CXX)\n"
    "add_library(probe_text STATIC text.cpp)\n"
    "target_compile_features(probe_text PUBLIC cxx_std_20)\n"
    "add_executable(probe main.cpp)\n"
    "target_link_libraries(probe PRIVATE probe_text)\n"
    "file(WRITE \${CMAKE_BINARY_DIR}/compiler-id.txt \"\${CMAKE_CXX_COMPILER_ID} \${CMAKE_CXX_COMPILER_VERSION}\")\n")
  file(WRITE ${nocloom_probe_source}/text.cpp "#include <string>\n"
    "std::string probe_text() { return \"x\"; }\n")
  file(WRITE ${nocloom_probe_source}/main.cpp "#include <string>\n#include <vector>\n"
    "std::string probe_text();\n"
    "int main() { std::vector<std::string> v{probe_text()}; return v.size() == 1 && v[0] == \"x\" ? 0 : 1; }\n")
  nocloom_cxx_family("${CMAKE_CXX_COMPILER_ID}" nocloom_main_family)
  if(NOCLOOM_OTHER_CXX)
    set(nocloom_candidates ${NOCLOOM_OTHER_CXX})
  else()
    set(nocloom_candidates "")
    if(nocloom_main_family STREQUAL "GNU")
      set(nocloom_other_name clang++)
    elseif(nocloom_main_family STREQUAL "Clang")
      set(nocloom_other_name g++)
    else()
      set(nocloom_other_name "")
    endif()
    if(nocloom_other_name)
      string(REPLACE ":" ";" nocloom_dirs "$ENV{PATH}")
      foreach(dir IN LISTS nocloom_dirs)
        if(dir AND EXISTS ${dir}/${nocloom_other_name} AND NOT IS_DIRECTORY ${dir}/${nocloom_other_name})
          list(APPEND nocloom_candidates ${dir}/${nocloom_other_name})
        endif()
      endforeach()
    endif()
  endif()
  set(nocloom_rejected "")
  foreach(candidate IN LISTS nocloom_candidates)
    nocloom_probe_other_cxx(${candidate} nocloom_probe)
    if(nocloom_probe_ok)
      set(nocloom_other_cxx ${candidate})
      break()
    endif()
    message(STATUS "verif_determinism_compilers: rejected ${candidate}: ${nocloom_probe_reason}")
    string(APPEND nocloom_rejected "\n  ${candidate}: ${nocloom_probe_reason}")
  endforeach()
  if(nocloom_other_cxx)
    # The tools the probe configured with, for the test's own build.
    file(STRINGS ${nocloom_probe_dir}/CMakeCache.txt nocloom_tools REGEX "^CMAKE_[A-Z_]+:FILEPATH=.")
    set(nocloom_other_cxx_tools ${CMAKE_CURRENT_BINARY_DIR}/other_cxx_tools.cmake)
    set(nocloom_text "# Tools checked with ${nocloom_other_cxx} at configure time.\n")
    string(APPEND nocloom_text "set(CMAKE_MAKE_PROGRAM \"${CMAKE_MAKE_PROGRAM}\" CACHE FILEPATH \"\")\n")
    foreach(entry IN LISTS nocloom_tools)
      string(REGEX MATCH "^([A-Z_]+):FILEPATH=(.*)$" matched "${entry}")
      set(nocloom_tool ${CMAKE_MATCH_1})
      set(nocloom_path ${CMAKE_MATCH_2})
      if(NOT nocloom_tool STREQUAL "CMAKE_CXX_COMPILER" AND NOT nocloom_path MATCHES "-NOTFOUND$")
        string(APPEND nocloom_text "set(${nocloom_tool} \"${nocloom_path}\" CACHE FILEPATH \"\")\n")
      endif()
    endforeach()
    file(WRITE ${nocloom_other_cxx_tools} "${nocloom_text}")
    message(STATUS "verif_determinism_compilers: second compiler ${nocloom_other_cxx} (${nocloom_probe_id})")
  elseif(NOCLOOM_OTHER_CXX)
    message(FATAL_ERROR "NOCLOOM_OTHER_CXX does not work as the second compiler:${nocloom_rejected}")
  elseif(NOCLOOM_TEST_DEPS_REQUIRED)
    if(NOT nocloom_rejected)
      set(nocloom_rejected "\n  no candidate on PATH")
    endif()
    message(FATAL_ERROR "verif_determinism_compilers requires a second C++20 compiler of the other "
      "family that builds for this host. Set NOCLOOM_OTHER_CXX, or set "
      "NOCLOOM_DETERMINISM_COMPILERS=OFF to not register the case.${nocloom_rejected}")
  else()
    message(STATUS "NOT RUN: verif_determinism_compilers (no second compiler)")
  endif()
endif()

# The CI sample covers each protocol family, conversion, clock domains and
# the installed package. The edit and pre-commit selections also use these
# labels in the verification directory.
set(NOCLOOM_CI_CASES cli install verif_examples verif_soc_mixed
  axi4_public_installed multi_outstanding_graph multi_outstanding_clocked exclusive_graph
  verif_axi4_write_miss_answer verif_source_merge verif_qos_outstanding link_pipeline_network
  axi3_initiator_switch axi3_initiator_wide axi3_target axi3_lock
  lite_outstanding_graph lite_outstanding_clocked verif_lite_cut verif_lite_unaligned
  apb_initiator_graph apb_initiator_clocked verif_apb_target_widths verif_small_address
  ahb_initiator_switch ahb_initiator_wide ahb_initiator_clocked ahb_target_protocol
  width_adapter_roundtrip_32x16 verif_axi4_width_cut_128_32
  related_clock_transactions)
if(TARGET nocloom_api_example)
  list(APPEND NOCLOOM_CI_CASES api_example mesh_topology_transactions)
endif()
set(NOCLOOM_EDIT_CASES width_adapter_roundtrip_8x4
  axi4_clamp_refused_64_1 exclusive_axi3_cache)
set(NOCLOOM_RELEASE_CASES ahb_public_installed
  graph_clocked_installed_endpoints graph_clocked_installed_twelve ahb_initiator_ahb5_clocked
  arbiter_library_dynamic fixed_qos_arbiter)
set_property(GLOBAL PROPERTY NOCLOOM_CI_MISSING "${NOCLOOM_CI_CASES}")

function(nocloom_label_test_tiers)
  get_property(tests DIRECTORY PROPERTY TESTS)
  get_property(missing GLOBAL PROPERTY NOCLOOM_CI_MISSING)
  foreach(test IN LISTS tests)
    get_property(labels TEST ${test} PROPERTY LABELS)
    # A formal test runs at release unless it is light enough for the CI sample.
    if(("formal" IN_LIST labels AND NOT "ci" IN_LIST labels) OR "characterization" IN_LIST labels
        OR test IN_LIST NOCLOOM_RELEASE_CASES
        OR (NOCLOOM_RELEASE_PATTERN AND test MATCHES "${NOCLOOM_RELEASE_PATTERN}"))
      list(APPEND labels release)
    endif()
    if("release" IN_LIST labels)
      list(REMOVE_ITEM labels ci)
    else()
      if("quick" IN_LIST labels OR "edit" IN_LIST labels OR test IN_LIST NOCLOOM_EDIT_CASES)
        list(APPEND labels edit)
      endif()
      if("edit" IN_LIST labels OR "unit" IN_LIST labels OR "config" IN_LIST labels)
        list(APPEND labels precommit)
      endif()
      if("precommit" IN_LIST labels OR test IN_LIST NOCLOOM_CI_CASES)
        list(APPEND labels ci)
      endif()
    endif()
    # A test in no selection runs only with the full inventory: that is the release tier.
    if(NOT "ci" IN_LIST labels AND NOT "focused" IN_LIST labels AND NOT "full" IN_LIST labels
        AND NOT "release" IN_LIST labels)
      list(APPEND labels release)
    endif()
    list(REMOVE_DUPLICATES labels)
    set_property(TEST ${test} PROPERTY LABELS "${labels}")
    list(REMOVE_ITEM missing ${test})
  endforeach()
  set_property(GLOBAL PROPERTY NOCLOOM_CI_MISSING "${missing}")
endfunction()

add_test(NAME clock_parent_chain
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_parent_chain.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/clock_parent_chain)
set_tests_properties(clock_parent_chain PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  TIMEOUT 60 LABELS "rtl;edit" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")

# The directed constraints and two forced chains run as three entries.
add_test(NAME clock_edge_constraints
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_edge_constraints.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/clock_edge_constraints
    --cases constraints)
foreach(chain IN ITEMS 2_3 1_2_2)
  string(REPLACE "_" "-" chain_option ${chain})
  add_test(NAME clock_edge_constraints_chain_${chain}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_edge_constraints.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/clock_edge_constraints_chain_${chain}
      --cases chain-${chain_option})
endforeach()
set_tests_properties(clock_edge_constraints clock_edge_constraints_chain_2_3
  clock_edge_constraints_chain_1_2_2 PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  TIMEOUT 390 LABELS "rtl;focused;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1792 clock_edge_constraints clock_edge_constraints_chain_2_3
  clock_edge_constraints_chain_1_2_2)
add_test(NAME clock_edge_constraints_deep_chain
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_edge_constraints.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/clock_edge_constraints_deep_chain
    --cases deep-chain)
set_tests_properties(clock_edge_constraints_deep_chain PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  TIMEOUT 270 LABELS "rtl;focused;release" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")

add_test(NAME clock_qualified_period
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_qualified_period.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/clock_qualified_period)
set_tests_properties(clock_qualified_period PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  TIMEOUT 60 LABELS "rtl;focused;ci" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")

add_executable(nocloom_traffic_unit unit/traffic.cpp)
target_link_libraries(nocloom_traffic_unit PRIVATE nocloom_config nocloom_core
  Catch2::Catch2WithMain)
target_compile_definitions(nocloom_traffic_unit PRIVATE NOCLOOM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME traffic_structure COMMAND nocloom_traffic_unit)
set_tests_properties(traffic_structure PROPERTIES TIMEOUT 120 LABELS "unit;quick;ci")

add_test(NAME link_loads_cli
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/link_loads_cli.py
    --cli $<TARGET_FILE:nocloom_cli> --examples ${PROJECT_SOURCE_DIR}/examples/link_loads
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_loads_cli)
set_tests_properties(link_loads_cli PROPERTIES TIMEOUT 120 LABELS "config;quick;ci")
# The report against an independent model on 200 generated matrices.
add_test(NAME traffic_model
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/traffic_model.py
    --cli $<TARGET_FILE:nocloom_cli> --work ${CMAKE_CURRENT_BINARY_DIR}/traffic_model --jobs 4
    ${PROJECT_SOURCE_DIR}/examples/link_loads/single.yaml
    ${PROJECT_SOURCE_DIR}/examples/link_loads/shared.yaml
    ${PROJECT_SOURCE_DIR}/examples/link_loads/clocks.yaml
    ${PROJECT_SOURCE_DIR}/examples/link_loads/half.yaml
    ${PROJECT_SOURCE_DIR}/examples/link_loads/wide.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/separate.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/mixed.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/down.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/up.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/merge.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/packets.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/depth.yaml)
set_tests_properties(traffic_model PROPERTIES TIMEOUT 900 LABELS "config;ci" PROCESSORS 4)
nocloom_test_memory(2048 traffic_model link_loads_cli)
# The width adapters of the link load definitions send the runs of the count rule (SymbiYosys).
add_executable(nocloom_load_adapters_fixture generate_load_adapters.cpp)
target_link_libraries(nocloom_load_adapters_fixture PRIVATE nocloom_config nocloom_core
  nlohmann_json::nlohmann_json)
target_include_directories(nocloom_load_adapters_fixture PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME link_load_adapter_counts
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_load_adapter_counts.py
    --fixture $<TARGET_FILE:nocloom_load_adapters_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/link_load_adapter_counts --jobs 3
    ${PROJECT_SOURCE_DIR}/examples/link_loads/wide.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/down.yaml
    ${CMAKE_CURRENT_SOURCE_DIR}/link_loads/up.yaml)
set_tests_properties(link_load_adapter_counts PROPERTIES TIMEOUT 1800 PROCESSORS 3
  LABELS "formal;focused" ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(3072 link_load_adapter_counts)
# Large AXI4 and AXI3 target capacity simulation checks (K = 32, 64, 128, shared and split).
foreach(cap_case IN ITEMS k32_shared k32_split local_fairness folded_ids pooled_ids timeout_error
                          async_cdc axi3_k64 merge_k64 extended_edge)
  set(cap_extra_args)
  if(cap_case STREQUAL "local_fairness" OR cap_case STREQUAL "extended_edge")
    set(cap_extra_args --fixture $<TARGET_FILE:nocloom_verif_fixture>)
  endif()
  add_test(NAME target_capacity_${cap_case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_target_capacity.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/target_capacity_${cap_case}
      --case ${cap_case}
      ${cap_extra_args})
  set_tests_properties(target_capacity_${cap_case} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 360 PROCESSORS 1
    LABELS "rtl;axi4;focused;ci"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(1536 target_capacity_${cap_case})
endforeach()
add_test(NAME axi4_outlet_response_fairness
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/outlet_response_fairness.py
    --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --work ${CMAKE_CURRENT_BINARY_DIR}/axi4_outlet_response_fairness)
set_tests_properties(axi4_outlet_response_fairness PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 300 PROCESSORS 1
  LABELS "rtl;axi4;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1024 axi4_outlet_response_fairness)
foreach(cap_case IN ITEMS k64_shared k64_split k128_shared k128_split
                          separate_k128_shared separate_k128_split)
  add_test(NAME target_capacity_${cap_case}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_target_capacity.py
      --cli $<TARGET_FILE:nocloom_cli>
      --work ${CMAKE_CURRENT_BINARY_DIR}/target_capacity_${cap_case}
      --case ${cap_case})
  set_tests_properties(target_capacity_${cap_case} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 450 PROCESSORS 1
    LABELS "rtl;axi4;focused"
    ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
  nocloom_test_memory(2048 target_capacity_${cap_case})
endforeach()
add_test(NAME target_capacity_rate
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_target_capacity_rate.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_capacity_rate)
set_tests_properties(target_capacity_rate PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 450 PROCESSORS 1
  LABELS "rtl;axi4;focused;ci"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1536 target_capacity_rate)
add_test(NAME target_capacity_direct
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_target_capacity_rate.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_capacity_direct
    --mode direct)
set_tests_properties(target_capacity_direct PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 450 PROCESSORS 1
  LABELS "rtl;axi4;focused"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1536 target_capacity_direct)
add_test(NAME target_capacity_wrap_mix
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_target_capacity_rate.py
    --cli $<TARGET_FILE:nocloom_cli>
    --work ${CMAKE_CURRENT_BINARY_DIR}/target_capacity_wrap_mix
    --mode wrap-mix)
set_tests_properties(target_capacity_wrap_mix PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 450 PROCESSORS 1
  LABELS "rtl;axi4;focused"
  ENVIRONMENT "NOCLOOM_TEST_DEPS_REQUIRED=1")
nocloom_test_memory(1536 target_capacity_wrap_mix)
add_test(NAME target_capacity_formal_bind
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/formal/bind_target_capacity.py
    --fixture $<TARGET_FILE:nocloom_verif_fixture>
    --packetizer-fixture $<TARGET_FILE:nocloom_axi4_packetizer_fixture>
    --out-dir ${CMAKE_CURRENT_BINARY_DIR}/target_capacity_formal_bind
    --check-matrix)
set_tests_properties(target_capacity_formal_bind PROPERTIES
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} TIMEOUT 180 PROCESSORS 1
  LABELS "quick;formal;axi4;focused;ci")
nocloom_test_memory(512 target_capacity_formal_bind)
# Unified verification environment; see tests/verif/CMakeLists.txt.
add_subdirectory(verif)
# The resource specification for the memory reservations above.
get_property(nocloom_memory_largest GLOBAL PROPERTY NOCLOOM_TEST_MEMORY_LARGEST)
if(nocloom_memory_largest GREATER 0)
  add_test(NAME test_memory_specification
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/resource_spec.py
      --output ${CMAKE_CURRENT_BINARY_DIR}/test_memory.json --largest ${nocloom_memory_largest})
  set_tests_properties(test_memory_specification PROPERTIES TIMEOUT 30 LABELS "unit;quick"
    FIXTURES_SETUP nocloom_test_memory
    GENERATED_RESOURCE_SPEC_FILE ${CMAKE_CURRENT_BINARY_DIR}/test_memory.json)
endif()
add_test(NAME test_memory_specification_contract
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/resource_spec_test.py
    --work ${CMAKE_CURRENT_BINARY_DIR}/test_memory_specification_contract)
set_tests_properties(test_memory_specification_contract PROPERTIES TIMEOUT 60
  LABELS "unit;quick")
set_property(TEST formal2_adapter_axioms PROPERTY FIXTURES_SETUP formal2_records)
list(APPEND NOCLOOM_PROOF_RECORDS --records ${CMAKE_CURRENT_BINARY_DIR}/formal2_adapter_axioms/proof_records.json)
list(APPEND NOCLOOM_PROOF_REQUIRED_PROPERTIES
  --require-property adapter_axioms.serializer
  --require-property adapter_axioms.deserializer)
list(APPEND NOCLOOM_PROOF_FIXTURES formal2_records)
if(NOCLOOM_PROOF_RECORDS)
  add_test(NAME formal_claims_records
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/formal_claims_test.py
      --source ${PROJECT_SOURCE_DIR} --build ${PROJECT_BINARY_DIR}
      --work ${CMAKE_CURRENT_BINARY_DIR}/formal_claims_records
      --check-tree ${NOCLOOM_PROOF_RECORDS} ${NOCLOOM_PROOF_REQUIRED_PROPERTIES})
  set_tests_properties(formal_claims_records PROPERTIES TIMEOUT 300
    LABELS "formal;release" FIXTURES_REQUIRED "${NOCLOOM_PROOF_FIXTURES}")
endif()
nocloom_label_test_tiers()
get_property(nocloom_ci_missing GLOBAL PROPERTY NOCLOOM_CI_MISSING)
if(nocloom_ci_missing)
  message(FATAL_ERROR "The CI sample names tests that are not registered: ${nocloom_ci_missing}")
endif()
