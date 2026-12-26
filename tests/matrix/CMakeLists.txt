# Track D: 6-Way Verification Matrix Test
add_test(
  NAME test_6way_matrix
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_6way_matrix.sh ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_6way_matrix PROPERTIES LABELS "matrix;e2e;holoscan")

# Negative CLI validation & Soft-RoCE env probe regression suite
add_test(
  NAME test_cli_validation
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_validation.sh ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_cli_validation PROPERTIES LABELS "matrix;cli")

# Live Linux UDP socket -> hml_reasm -> Holoscan C++ & Python DLPack E2E Test
add_test(
  NAME test_live_udp_pipeline
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_live_udp_pipeline.sh ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_live_udp_pipeline PROPERTIES
  TIMEOUT 120
  LABELS "matrix;e2e;holoscan;udp"
)

# Fail-closed self-check for the live Renode TAP -> Host DLPack bridge
add_test(
  NAME test_renode_tap_e2e_selfcheck
  COMMAND ${CMAKE_SOURCE_DIR}/renode/scripts/selfcheck_tap_e2e.sh
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_renode_tap_e2e_selfcheck PROPERTIES
  TIMEOUT 120
  LABELS "renode;matrix"
)

# True Live Renode STM32F767ZI -> Linux TAP (tap0) -> Holoscan & Python DLPack E2E
add_test(
  NAME test_renode_tap_live_e2e
  COMMAND ${CMAKE_SOURCE_DIR}/renode/scripts/run_renode_tap_live_e2e.sh --build-dir ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_renode_tap_live_e2e PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600
  LABELS "renode;holoscan;e2e;matrix;optional"
)

# Renode MCU to NVIDIA Holoscan Application Graph End-to-End Test
add_test(
  NAME test_renode_holoscan_e2e
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_renode_holoscan_e2e.sh ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)
set_tests_properties(test_renode_holoscan_e2e PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600
  LABELS "renode;holoscan;e2e;matrix"
)
