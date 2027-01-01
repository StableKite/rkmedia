#pragma once

#include <cstdlib>
#include <string>

// A hardware build may only have FFmpeg's Rockchip encoders installed.
inline std::string H264Parameters() {
  const char *codec = std::getenv("RKMEDIA_TEST_H264_ENCODER");
  return std::string("output_data_type=video:h264\nname=") +
         (codec && *codec ? codec : "libx264") + "\n";
}
