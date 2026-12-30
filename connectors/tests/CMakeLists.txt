# Connector integration tests. Build-only by default — they hit live
# exchange endpoints, so running them in CI without credentials is
# pointless. Pass -DLRVX_BUILD_CONNECTOR_INTEGRATION_TESTS=ON to
# generate them; pass -DLRVX_RUN_CONNECTOR_INTEGRATION_TESTS=ON to
# also register them with ctest.

# Same guard tests/CMakeLists.txt uses: with LRVX_FETCH_GTEST=ON the targets
# already exist, and an unconditional find_package fails the configure on a
# machine with no system GoogleTest.
if(NOT TARGET GTest::gtest)
  find_package(GTest REQUIRED)
endif()

option(LRVX_RUN_CONNECTOR_INTEGRATION_TESTS
       "Register connector integration tests with ctest" OFF)

file(GLOB UNIT_TEST_SOURCES CONFIGURE_DEPENDS unit_test_*.cpp)
set(TEST_SOURCES ${UNIT_TEST_SOURCES})
if(LRVX_BUILD_CONNECTOR_INTEGRATION_TESTS)
    file(GLOB INTEGRATION_TEST_SOURCES CONFIGURE_DEPENDS integration_test_*.cpp)
    list(APPEND TEST_SOURCES ${INTEGRATION_TEST_SOURCES})
endif()

foreach(test_src IN LISTS TEST_SOURCES)
    get_filename_component(test_name "${test_src}" NAME_WE)

    add_executable(${test_name} "${test_src}" $<TARGET_OBJECTS:lrvx_own_temp_dir>)

    target_link_libraries(${test_name}
        PRIVATE
            lrvx-connectors
            lrvx::lrvx
            GTest::gtest
            GTest::gtest_main
            ixwebsocket
            simdjson::simdjson
    )

    target_compile_features(${test_name} PRIVATE cxx_std_23)

    # Recorded venue responses (fixtures/), read by the offline tests.
    target_compile_definitions(${test_name} PRIVATE
        LRVX_CONNECTOR_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

    # The network tests read the venues' public endpoints themselves to
    # check what the connector loaded.
    if(test_name MATCHES "^integration_test_")
        target_link_libraries(${test_name} PRIVATE CURL::libcurl)
    endif()

    # unit_test_* are offline (no network) and always registered; the
    # integration_test_* ones hit live exchanges and stay opt-in.
    if(test_name MATCHES "^unit_test_")
        add_test(NAME ${test_name} COMMAND ${test_name})
    elseif(LRVX_RUN_CONNECTOR_INTEGRATION_TESTS)
        add_test(NAME ${test_name} COMMAND ${test_name})
    endif()
endforeach()

# Same two groups as at the end of tests/CMakeLists.txt: tests that assert
# elapsed time run alone and last, the longest one starts first.
foreach(name IN ITEMS
    unit_test_connector_health_stale
    unit_test_curl_transport_timeout
    unit_test_hyperliquid_trigger_orders
    unit_test_ix_ws_client_shutdown
    unit_test_ix_ws_client_stop_latency)
  if(TEST ${name})
    set_tests_properties(${name} PROPERTIES RUN_SERIAL ON COST -1)
  endif()
endforeach()
if(TEST unit_test_hl_signer_transport)
  set_tests_properties(unit_test_hl_signer_transport PROPERTIES COST 10)
endif()
