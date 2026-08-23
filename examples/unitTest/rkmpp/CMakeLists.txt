#
# Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#

# vi: set noexpandtab syntax=cmake:

project(easymedia_rkmpp_test)


function(rkmedia_link_rkmpp_test target)
  if(BUILD_SHARED_LIBS OR NOT UNIX)
    target_link_libraries(${target} easymedia)
  else()
    # Static plugin factories are registered from translation-unit static
    # initializers. Force the complete archive into unit-test consumers so
    # the rkmpp encoder/decoder registrars are not discarded by the linker.
    target_link_libraries(${target} "-Wl,--whole-archive" easymedia
                          "-Wl,--no-whole-archive")
  endif()
endfunction()


set(CMAKE_CXX_STANDARD 11)

add_definitions(-DDEBUG)

if(RKMPP_ENCODER)
  set(RKMPP_ENC_TEST_SRC_FILES mpp_enc_test.cc)
  add_executable(rkmpp_enc_test ${RKMPP_ENC_TEST_SRC_FILES})
  add_dependencies(rkmpp_enc_test easymedia)
  rkmedia_link_rkmpp_test(rkmpp_enc_test)
  install(TARGETS rkmpp_enc_test RUNTIME DESTINATION "bin")
endif()

if(RKMPP_DECODER)
  set(RKMPP_DEC_TEST_SRC_FILES mpp_dec_test.cc)
  add_executable(rkmpp_dec_test ${RKMPP_DEC_TEST_SRC_FILES})
  add_dependencies(rkmpp_dec_test easymedia)
  rkmedia_link_rkmpp_test(rkmpp_dec_test)
  install(TARGETS rkmpp_dec_test RUNTIME DESTINATION "bin")
endif()
