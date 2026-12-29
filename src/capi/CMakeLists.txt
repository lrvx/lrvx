# The runner and the live engine behind the Python module, as a library the
# tests link. python/ compiles lrvx_capi.cpp in and does not use this target.
add_library(lrvx_capi SHARED lrvx_capi.cpp)

target_link_libraries(lrvx_capi PRIVATE lrvx)
target_include_directories(lrvx_capi PUBLIC
  ${CMAKE_SOURCE_DIR}/include
)

set_target_properties(lrvx_capi PROPERTIES
  C_VISIBILITY_PRESET default
  CXX_VISIBILITY_PRESET default
  POSITION_INDEPENDENT_CODE ON
)

if(NOT MSVC)
  # LRVX_ARCH_OPT comes from the top-level CMakeLists.txt and honours
  # the LRVX_NATIVE option.
  set(_LRVX_CAPI_OPTS -O3)
  if(LRVX_LTO)
    list(APPEND _LRVX_CAPI_OPTS -flto)
  endif()
  if(LRVX_ARCH_OPT)
    list(APPEND _LRVX_CAPI_OPTS ${LRVX_ARCH_OPT})
  endif()
  target_compile_options(lrvx_capi PRIVATE
    $<$<CONFIG:Release>:${_LRVX_CAPI_OPTS}>
  )
endif()
