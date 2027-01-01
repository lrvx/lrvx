add_executable(lrvx_demo
    src/main.cpp
    src/demo_connector.cpp
    src/demo_strategy.cpp
    src/demo_builder.cpp
)

target_include_directories(lrvx_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
                                            ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_link_libraries(lrvx_demo PRIVATE ${LRVX})

if(LRVX_ENABLE_BACKTEST)
  add_executable(backtest_demo src/backtest_demo.cpp)
  target_include_directories(backtest_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
                                                   ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(backtest_demo PRIVATE ${LRVX})

  add_executable(grid_search_demo src/grid_search_demo.cpp)
  target_include_directories(grid_search_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
                                                      ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(grid_search_demo PRIVATE ${LRVX})

  add_executable(cpp_sma_backtest ${PROJECT_SOURCE_DIR}/docs/examples/cpp_sma_backtest.cpp)
  target_link_libraries(cpp_sma_backtest PRIVATE ${LRVX})
  if(LRVX_BUILD_TESTS)
    add_test(NAME cpp_sma_backtest
      COMMAND cpp_sma_backtest ${PROJECT_SOURCE_DIR}/docs/examples/data/btcusdt_1m.csv)
    # The numbers Python's BacktestRunner.run_bars gives for the same strategy and file.
    set_tests_properties(cpp_sma_backtest PROPERTIES
      PASS_REGULAR_EXPRESSION "Trades : 58,.*Net PnL: -48\\.865[^0-9]")
  endif()
endif()

# Bar aggregator demos
add_executable(multi_timeframe_demo src/multi_timeframe_demo.cpp)
target_include_directories(multi_timeframe_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(multi_timeframe_demo PRIVATE ${LRVX})

add_executable(volume_profile_demo src/volume_profile_demo.cpp)
target_include_directories(volume_profile_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(volume_profile_demo PRIVATE ${LRVX})

add_executable(footprint_demo src/footprint_demo.cpp)
target_include_directories(footprint_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(footprint_demo PRIVATE ${LRVX})

add_executable(market_profile_demo src/market_profile_demo.cpp)
target_include_directories(market_profile_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(market_profile_demo PRIVATE ${LRVX})

# CEX (Cross-Exchange Coordination) demo
add_executable(cex_demo src/cex_demo.cpp)
target_include_directories(cex_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(cex_demo PRIVATE ${LRVX})

add_executable(cpp_multi_exchange ${PROJECT_SOURCE_DIR}/docs/examples/cpp_multi_exchange.cpp)
target_link_libraries(cpp_multi_exchange PRIVATE ${LRVX})
if(LRVX_BUILD_TESTS)
  add_test(NAME cpp_multi_exchange COMMAND cpp_multi_exchange)
  # Every line of it: one exchange alone gives 50000, 50010 and no arbitrage.
  set_tests_properties(cpp_multi_exchange PROPERTIES
    PASS_REGULAR_EXPRESSION "Best bid: 50100 on Bybit.*Best ask: 49910 on Kraken.*Arbitrage: 190.*Kraken: buy 1 XBTUSDT at 49910.*Bybit: sell 0\\.3 BTCUSDT at 50100.*Position on Kraken: 1[^0-9.].*Position on all exchanges: 0\\.7[^0-9].*PnL at 50200: 260[^0-9.].*Bybit: buy 2 MNTUSDT at 1\\.25[^0-9].*Kraken does not have MNTUSDT")
endif()

# Multi-agent venue simulation: several agents trading against one shared book
# through the venue matching engine (needs the venue module).
if(LRVX_BUILD_VENUE)
  add_executable(multi_agent_venue_demo src/multi_agent_venue_demo.cpp)
  target_include_directories(multi_agent_venue_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
  target_link_libraries(multi_agent_venue_demo PRIVATE lrvx::venue)
endif()
