# GoogleTest via FetchContent, pinned.
include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(ucache-unit-tests
  unit/crc32c_test.cc
  unit/xxh3_test.cc
  unit/sha256_test.cc
  unit/config_test.cc
  unit/announce_test.cc
  unit/copydetect_test.cc
  unit/log_test.cc
  unit/iobackend_test.cc
  unit/urlkey_test.cc
  unit/logical_name_test.cc
  unit/entry_names_test.cc
  unit/pagebitmap_test.cc
  unit/stats_test.cc
  unit/readerwait_test.cc
  unit/inuse_test.cc
  unit/source_marks_test.cc
  unit/cpucounters_test.cc
  unit/metafile_test.cc
  unit/fileentry_test.cc
  unit/read_rounding_test.cc
  unit/cachestore_test.cc
  unit/slotstore_test.cc
  unit/differential_test.cc
  unit/concurrency_test.cc
  unit/fault_test.cc
  unit/open_retry_test.cc
  unit/open_policy_test.cc
  unit/server_role_test.cc
  unit/root_check_test.cc
  unit/executor_test.cc
  unit/copyguard_test.cc
  unit/runlog_test.cc
  unit/cpubench_test.cc
  unit/history_json_test.cc
  unit/readfootprint_test.cc
  unit/origin_inflight_test.cc
  unit/keyseek_list_test.cc
  unit/publish_test.cc
  unit/pluginfile_test.cc
  unit/cluster_siblings_test.cc
  ${CMAKE_SOURCE_DIR}/src/plugin/Announce.cc  # pure identity strings (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/CopyDetect.cc # copy tools and copy engines (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/CopyGuard.cc  # the truncated-copy guard (pure policy)
  ${CMAKE_SOURCE_DIR}/src/plugin/OpenRetry.cc  # pure policy TU (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/OpenPolicy.cc # what an open's answer says (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/RootFormat.cc # a ROOT file's header and labels (pure parsing)
  ${CMAKE_SOURCE_DIR}/src/plugin/ServerRole.cc # a server's role and the table of them (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/Executor.cc   # thread pool (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/OriginInFlight.cc # per-server read counts (no XrdCl)
  ${CMAKE_SOURCE_DIR}/src/plugin/ClusterSiblings.cc # complete_chunks' choice of baskets (pure)
  ${CMAKE_SOURCE_DIR}/src/cli/RunLog.cc        # run reader (pure file parsing)
  ${CMAKE_SOURCE_DIR}/src/cli/HistoryJson.cc   # the history emitter (pure)
  ${CMAKE_SOURCE_DIR}/src/cli/CpuBench.cc      # the publish CPU workload
  ${CMAKE_SOURCE_DIR}/src/cli/Publish.cc       # redaction + hashes (pure; no network in tests)
)
target_link_libraries(ucache-unit-tests PRIVATE ucache-core ucache-core-testing gtest gtest_main
                                                ${CMAKE_DL_LIBS})
# Stand-in shared libraries for the copy detector's stack check: one exports
# XrdCl's copy-engine entry point under its real name, one carries the file
# name of gfal2's xrootd plugin, one is named like ROOT's I/O library. The test
# loads them by path, so it decides when each one appears.
foreach(fake xrdcl gfal rio)
  string(TOUPPER ${fake} FAKE)
  add_library(ucache-copyfake-${fake} SHARED unit/copydetect_fake.cc)
  target_compile_definitions(ucache-copyfake-${fake} PRIVATE UCACHE_FAKE_${FAKE}=1)
  # The frame the test looks for must really be on the stack.
  target_compile_options(ucache-copyfake-${fake} PRIVATE -fno-optimize-sibling-calls)
  set_target_properties(ucache-copyfake-${fake} PROPERTIES
                        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/copyfake)
  add_dependencies(ucache-unit-tests ucache-copyfake-${fake})
endforeach()
set_target_properties(ucache-copyfake-xrdcl PROPERTIES OUTPUT_NAME ucache_copyfake_xrdcl)
set_target_properties(ucache-copyfake-gfal PROPERTIES OUTPUT_NAME gfal_plugin_xrootd)
set_target_properties(ucache-copyfake-rio PROPERTIES OUTPUT_NAME RIO)
target_compile_definitions(ucache-unit-tests PRIVATE
  UCACHE_COPYFAKE_XRDCL="$<TARGET_FILE:ucache-copyfake-xrdcl>"
  UCACHE_COPYFAKE_GFAL="$<TARGET_FILE:ucache-copyfake-gfal>"
  UCACHE_COPYFAKE_RIO="$<TARGET_FILE:ucache-copyfake-rio>")
target_include_directories(ucache-unit-tests PRIVATE ${CMAKE_SOURCE_DIR}/src/plugin
                                                    ${CMAKE_SOURCE_DIR}/src/cli)
# The ROOT files under tests/data (the checks made at open read them with or without the codecs).
target_compile_definitions(ucache-unit-tests PRIVATE
                           UCACHE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if (TARGET ucache-transpose) # learner + seek-width + hole-verification contracts
  target_sources(ucache-unit-tests PRIVATE unit/learner_test.cc unit/transpose_width_test.cc
                 unit/transpose_hole_test.cc unit/rntuple_meta_test.cc
                 unit/rntuple_rewrite_test.cc unit/fill_layout_test.cc unit/readmap_test.cc
                 unit/slot_table_test.cc unit/store_layout_test.cc unit/store_maps_test.cc
                 unit/store_sweep_test.cc unit/frame_check_test.cc unit/fetch_check_test.cc
                 ${CMAKE_SOURCE_DIR}/src/plugin/FetchCheck.cc)
  target_link_libraries(ucache-unit-tests PRIVATE ucache-transpose)
  target_include_directories(ucache-unit-tests PRIVATE ${CMAKE_SOURCE_DIR}/src/cli) # CacheSource.h
  target_compile_definitions(ucache-unit-tests PRIVATE UCACHE_CPUBENCH_CODECS=1)
  target_include_directories(ucache-unit-tests PRIVATE ${UCACHE_LZMA_INC} ${UCACHE_ZSTD_INC})
endif()

# An Executor used from another translation unit's static initialization, before Executor.cc's
# own initializers have run (a plain program: nothing may run before its early object). Twice:
# with the thread test hook unset (inert), and at 0 (no thread anywhere: tasks run on the caller).
add_executable(ucache-executor-early-test unit/executor_early_test.cc
                                          ${CMAKE_SOURCE_DIR}/src/plugin/Executor.cc)
target_include_directories(ucache-executor-early-test PRIVATE ${CMAKE_SOURCE_DIR}/src/plugin)
target_link_libraries(ucache-executor-early-test PRIVATE ucache-core)
# Unset through `cmake -E env` (ENVIRONMENT_MODIFICATION needs CMake 3.22; the minimum is 3.20).
add_test(NAME executor-early-init
         COMMAND ${CMAKE_COMMAND} -E env --unset=UCACHE_TEST_THREAD_FAIL_AFTER
                 $<TARGET_FILE:ucache-executor-early-test>)
set_tests_properties(executor-early-init PROPERTIES TIMEOUT 60)
add_test(NAME executor-early-init-no-threads COMMAND ucache-executor-early-test)
set_tests_properties(executor-early-init-no-threads PROPERTIES TIMEOUT 60
                     ENVIRONMENT "UCACHE_TEST_THREAD_FAIL_AFTER=0")

add_executable(ucache-crash-harness crash/crash_harness.cc
                                    ${CMAKE_SOURCE_DIR}/src/cli/RunLog.cc) # records mode's reader
target_include_directories(ucache-crash-harness PRIVATE ${CMAKE_SOURCE_DIR}/src/cli)
target_link_libraries(ucache-crash-harness PRIVATE ucache-core)

# Multi-process eviction soak. Long-running; LABEL "soak" so the
# normal gate excludes it (run explicitly via `ctest -L soak`, tune with
# UCACHE_SOAK_SECONDS/PROCS/MAX_BYTES). Default duration is short (60s) so a
# stray full-`ctest` run is a smoke, not a 30-minute stall.
add_executable(ucache-soak-harness soak/soak_harness.cc)
target_link_libraries(ucache-soak-harness PRIVATE ucache-core)

include(GoogleTest)
gtest_discover_tests(ucache-unit-tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600)

# Crash suite as a ctest entry; iterations via UCACHE_CRASH_ITERS (default 200).
add_test(NAME crash-suite COMMAND ucache-crash-harness)
set_tests_properties(crash-suite PROPERTIES TIMEOUT 1800)
# The same for the per-file record file (torn lines, older readers).
add_test(NAME crash-suite-records COMMAND ucache-crash-harness records)
set_tests_properties(crash-suite-records PROPERTIES TIMEOUT 1800)

add_test(NAME soak-suite COMMAND ucache-soak-harness)
set_tests_properties(soak-suite PROPERTIES TIMEOUT 2400 LABELS soak)

# Plugin-level fuzz (needs a running origin; driven by tests/integration/).
if(UCACHE_BUILD_PLUGIN)
  # Copies through the plugin come out as the origin's bytes, and a reader in the
  # same process still caches (needs a running origin).
  add_executable(ucache-copy-probe integration/copy_probe.cc)
  target_include_directories(ucache-copy-probe SYSTEM PRIVATE ${XRDCL_INCLUDE_DIR})
  target_link_libraries(ucache-copy-probe PRIVATE ${XRDCL_LIBRARY})
  # The cache's own origin open keeps the reader's tried= (needs a running origin).
  add_executable(ucache-tried-probe integration/tried_probe.cc)
  target_include_directories(ucache-tried-probe SYSTEM PRIVATE ${XRDCL_INCLUDE_DIR})
  target_link_libraries(ucache-tried-probe PRIVATE ${XRDCL_LIBRARY})
  # Local files (root://local): read, cached and checked at every open, with no
  # server anywhere. Self-contained, so it is a ctest entry of its own.
  add_executable(ucache-local-probe integration/local_probe.cc)
  target_include_directories(ucache-local-probe SYSTEM PRIVATE ${XRDCL_INCLUDE_DIR})
  target_link_libraries(ucache-local-probe PRIVATE ${XRDCL_LIBRARY})
  add_test(NAME local-files COMMAND ucache-local-probe $<TARGET_FILE:XrdClUCache>)
  set_tests_properties(local-files PROPERTIES TIMEOUT 120)
  # A cold run is enough: a file with a replica, read once, is read again with its origin gone
  # (root://local, no server). Needs the replica tier, which needs the codecs.
  if (TARGET ucache-transpose)
    add_executable(ucache-warm-offline-probe integration/warm_offline_probe.cc)
    target_include_directories(ucache-warm-offline-probe SYSTEM PRIVATE ${XRDCL_INCLUDE_DIR})
    target_link_libraries(ucache-warm-offline-probe PRIVATE ${XRDCL_LIBRARY})
    add_test(NAME warm-offline COMMAND ucache-warm-offline-probe $<TARGET_FILE:XrdClUCache>
                                       ${CMAKE_CURRENT_SOURCE_DIR}/data/replica_fixture.root
                                       $<TARGET_FILE:ucache>)
    set_tests_properties(warm-offline PROPERTIES TIMEOUT 120)
  endif()
  add_executable(ucache-plugin-fuzz integration/plugin_fuzz.cc)
  target_include_directories(ucache-plugin-fuzz SYSTEM PRIVATE ${XRDCL_INCLUDE_DIR})
  target_link_libraries(ucache-plugin-fuzz PRIVATE ${XRDCL_LIBRARY})
  # Under the thread sanitizer the harness keeps every symbol of its own local. Its
  # instrumented static libraries carry out-of-line copies of inline std:: code (the
  # shared_ptr release); exported, libXrdCl binds to them, so the sanitizer sees one side
  # of libXrdCl's reference counting and not the other and reports a race in libXrdCl's
  # own close, in every run.
  if (UCACHE_SANITIZE MATCHES "thread" AND NOT APPLE)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/plugin_fuzz_local.map "{ local: *; };\n")
    target_link_options(ucache-plugin-fuzz PRIVATE
                        "LINKER:--version-script=${CMAKE_CURRENT_BINARY_DIR}/plugin_fuzz_local.map")
  endif()
  if (TARGET ucache-transpose) # the seed's basket map drives a TTree-shaped fill stream
    target_link_libraries(ucache-plugin-fuzz PRIVATE ucache-transpose)
    target_compile_definitions(ucache-plugin-fuzz PRIVATE UCACHE_FUZZ_HAVE_TRANSPOSE=1)
  endif()
endif()

# Transposer mutational fuzz: parser/builder fail-open under hostile
# bytes. The buffer stage is self-contained; the file stage runs when
# UCACHE_FUZZ_FILE points at a small ROOT-written seed (the local gate
# runner wires one in where `root` can generate it).
if(TARGET ucache-transpose)
  add_executable(ucache-transpose-fuzz fuzz/transpose_fuzz.cc)
  target_link_libraries(ucache-transpose-fuzz PRIVATE ucache-transpose)
  add_test(NAME transpose-fuzz COMMAND ucache-transpose-fuzz)
  set_tests_properties(transpose-fuzz PROPERTIES TIMEOUT 900)
endif()
