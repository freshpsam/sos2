#ifndef SOS2_TOUCH_H
#define SOS2_TOUCH_H
#include "user_abi.h"

/* A report gives all contacts in panel coordinates. An empty report
 * establishes a lift. LOST cancels an uncertain gesture, and IDLE cancels
 * it and also establishes that there are no contacts left on the panel. */
enum touch_frame_state {
    TOUCH_FRAME_NONE, TOUCH_FRAME_REPORT, TOUCH_FRAME_LOST, TOUCH_FRAME_IDLE
};

struct touch_point { uint32_t x, y; };

struct touch_frame {
    enum touch_frame_state state;
    uint16_t active, off_panel;
    struct touch_point points[USER_TOUCH_CONTACT_MAX];
};
#endif
