#pragma once
enum { UVC_CONTROL_LOOP_ONCE = 1, UVC_CONTROL_CHECK_STRAIGHT = 2 };
void uvc_control_run(int mode);
void uvc_control_join(int mode);
