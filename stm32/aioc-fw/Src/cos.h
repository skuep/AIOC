#ifndef COS_H_
#define COS_H_
#include "usb_hid.h"
#include "led.h"
static inline void COS_VirtualSetState(uint8_t state) {
    LED_SET(0, state);
    USB_HIDSetVCOS(state != 0);
}
#endif
