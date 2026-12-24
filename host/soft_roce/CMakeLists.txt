# M3b -- optional Soft-RoCE (rdma_rxe) verbs lab & live wire-interop verifier.
#
# Builds hml_rxe_interop (uses hml_verbs_rx + hml_rocev2; compiles cleanly with
# or without libibverbs-dev and fails closed with exit 77 if native libibverbs
# or an rdma_rxe device is unavailable at runtime). The library itself keeps
# building and testing green on machines with no RDMA hardware and no root.

add_executable(hml_rxe_interop
  hml_rxe_interop.c
  ${CMAKE_SOURCE_DIR}/host/roce_gen/hml_roce_wire_posix.c
)
target_include_directories(hml_rxe_interop PRIVATE
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/transports/rocev2
  ${CMAKE_SOURCE_DIR}/host/roce_gen
  ${CMAKE_SOURCE_DIR}/adapters/synthetic
  ${CMAKE_SOURCE_DIR}/host/verbs_rx
)
target_link_libraries(hml_rxe_interop PRIVATE
  hml_verbs_rx
  hml_rocev2
  hml_synth
  hml_core
  hml_protocol
  hml_port_posix
)

if(NOT HML_BUILD_TESTS)
  return()
endif()

# The top-level CMakeLists.txt calls enable_testing() *after* it adds this
# subdirectory, so add_test() below would be a no-op without a local call.
# enable_testing() is idempotent and directory-scoped: it only generates this
# directory's CTestTestfile.cmake, and the root CTestTestfile.cmake already
# carries subdirs("host/soft_roce") because of the guarded add_subdirectory().
enable_testing()

# ---- always on: the fail-closed self-check --------------------------------
add_test(NAME roce_lab_skip_path
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/skip_selfcheck.sh)
set_tests_properties(roce_lab_skip_path PROPERTIES
  ENVIRONMENT "HML_RXE_SKIP=1"
  TIMEOUT 120)

# ---- always on: the mock/simulated pipeline verification -------------------
add_test(NAME roce_lab_mock
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_lab.sh --mock)
set_tests_properties(roce_lab_mock PROPERTIES
  ENVIRONMENT "HML_LAB_MOCK=1"
  TIMEOUT 120)

# ---- opt-in only: the real lab --------------------------------------------
if(DEFINED ENV{HML_ENABLE_ROCE_LAB} OR HML_ENABLE_ROCE_LAB)
  add_test(NAME roce_lab
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_lab.sh)
  set_tests_properties(roce_lab PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT "HML_ENABLE_ROCE_LAB=1"
    TIMEOUT 600)
endif()
