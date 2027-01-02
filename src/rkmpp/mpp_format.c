// MPP passes AFBC flags outside the enumerator range of MppFrameFormat.
// Keep the full bit field in an unsigned integer on the C++ side. Use the
// SDK's C ABI only here, where the enum has a compatible integer type.
#include <rk_mpi.h>

RK_U32 rkmedia_mpp_get_format(MppFrame frame) {
  return (RK_U32)mpp_frame_get_fmt(frame);
}

void rkmedia_mpp_set_format(MppFrame frame, RK_U32 format) {
  mpp_frame_set_fmt(frame, (MppFrameFormat)format);
}
