# Benchmark binaries. LevelDB is a dependency of these binaries only; the engine library never links it.
#   lsm_bench      : this engine vs the conda-forge LevelDB 1.23 (GCC build)
#   lsm_bench_ctl  : this engine vs LevelDB 1.23 built from the GitHub tag with this compiler and flags
#                    (scripts/build_leveldb_control.sh), the control of SPEC 7.1
#   lsm_micro      : Google Benchmark microbenchmarks of single components
find_package(leveldb QUIET)
if(leveldb_FOUND)
  add_executable(lsm_bench lsm_bench.cc engine_lsm.cc engine_leveldb.cc)
  target_link_libraries(lsm_bench PRIVATE lsm leveldb::leveldb)
  target_include_directories(lsm_bench PRIVATE ${CMAKE_SOURCE_DIR}/src)
else()
  message(WARNING "LevelDB not found: lsm_bench is not built")
endif()

set(LSM_LEVELDB_CONTROL_DIR "${CMAKE_SOURCE_DIR}/data/leveldb-src-build" CACHE PATH "control LevelDB build dir")
set(LSM_LEVELDB_CONTROL_SRC "${CMAKE_SOURCE_DIR}/data/leveldb-src/leveldb-1.23" CACHE PATH "control LevelDB source dir")
if(EXISTS "${LSM_LEVELDB_CONTROL_DIR}/libleveldb.a")
  add_executable(lsm_bench_ctl lsm_bench.cc engine_lsm.cc engine_leveldb.cc)
  target_include_directories(lsm_bench_ctl BEFORE PRIVATE "${LSM_LEVELDB_CONTROL_SRC}/include" ${CMAKE_SOURCE_DIR}/src)
  target_compile_definitions(lsm_bench_ctl PRIVATE LSM_LEVELDB_CONTROL=1
    "LSM_LEVELDB_HELPER_HEADER=\"${LSM_LEVELDB_CONTROL_SRC}/util/env_posix_test_helper.h\"")
  target_link_libraries(lsm_bench_ctl PRIVATE lsm "${LSM_LEVELDB_CONTROL_DIR}/libleveldb.a")
endif()

find_package(benchmark QUIET)
if(benchmark_FOUND)
  add_executable(lsm_micro micro/micro.cc)
  target_link_libraries(lsm_micro PRIVATE lsm benchmark::benchmark)
  target_include_directories(lsm_micro PRIVATE ${CMAKE_SOURCE_DIR}/src)
endif()
