add_executable(DeviceTwinTest
  DeviceTwinTest.cpp
  BookMatchTest.cpp
  CatalogFrameTest.cpp
  ${REPO_ROOT}/lib/DeviceTwin/TwinTypes.cpp
  ${REPO_ROOT}/lib/DeviceTwin/TwinState.cpp
  ${REPO_ROOT}/lib/DeviceTwin/TwinCodec.cpp
  ${REPO_ROOT}/lib/DeviceTwin/TwinHost.cpp
  ${REPO_ROOT}/lib/DeviceTwin/TwinExecutor.cpp
  ${REPO_ROOT}/lib/DeviceTwin/TwinService.cpp
  ${REPO_ROOT}/lib/JsonParser/StreamingJsonParser.cpp
)

target_include_directories(DeviceTwinTest PRIVATE
  ${REPO_ROOT}/lib/DeviceTwin
  ${REPO_ROOT}/lib/JsonParser
)

target_link_libraries(DeviceTwinTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(DeviceTwinTest)
