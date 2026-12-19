#include "io.h"
#include "usb_hid.h"
#include "usb_serial.h"
#include "settings.h"

static volatile uint8_t hid, serial, vptt, fox, uart, usbEnabled, shutdown, timedOut;
static uint8_t lastApplied;
static uint32_t started[2];
static uint8_t map(uint32_t src) {
    return ((settingsRegMap[SETTINGS_REG_AIOC_IOMUX0] & src) ? 1 : 0) |
           ((settingsRegMap[SETTINGS_REG_AIOC_IOMUX1] & src) ? 2 : 0);
}
uint8_t IO_VPTTMask(void) { return map(SETTINGS_REG_AIOC_IOMUX0_OUT1SRC_VPTT_MASK); }
static uint8_t uartMask(void) {
    /* Default protects PTT1 on HW1.0/1.1. HW1.2 split-pad users may
       deliberately disable lockout using the original SERIAL_CTRL register. */
    return uart ? ((settingsRegMap[SETTINGS_REG_SERIAL_CTRL] >> 8) & 3U) : 0;
}
static void apply(void) {
    uint8_t h = usbEnabled ? map(hid & 15U) : 0;
    uint8_t c = usbEnabled ? map((uint32_t)serial << 8) : 0;
    uint8_t v = usbEnabled && vptt ? IO_VPTTMask() : 0;
    uint8_t f = fox ? 1U : 0;
    uint8_t requested = h | c | v | f;
    timedOut &= requested;
    uint8_t next = shutdown ? 0 : (requested & ~uartMask() & ~timedOut);
    uint8_t changed = next ^ lastApplied;
    if (changed) {
        uint32_t now = HAL_GetTick();
        if (changed & 1) {
            if (next & 1) { IO_OUT_GPIO->BSRR = IO_OUT_PIN_1; started[0] = now; }
            else IO_OUT_GPIO->BRR = IO_OUT_PIN_1;
            LED_SET(1, next & 1);
        }
        if (changed & 2) {
            if (next & 2) { IO_OUT_GPIO->BSRR = IO_OUT_PIN_2; started[1] = now; }
            else IO_OUT_GPIO->BRR = IO_OUT_PIN_2;
            LED_SET(0, next & 2);
        }
        lastApplied = next;
    }
    settingsRegMap[SETTINGS_REG_INFO_AIOC0] =
        (settingsRegMap[SETTINGS_REG_INFO_AIOC0] & ~(0x01030000UL)) |
        ((uint32_t)next << 16) | (vptt ? 0x01000000UL : 0);
    settingsRegMap[EXP2_REG_PTT_SOURCES] = h | (c<<4) | (v<<8) | (f<<12) |
        ((uint32_t)uartMask()<<16) | ((uint32_t)timedOut<<20) | ((uint32_t)next<<24);
}
#define LOCK() uint32_t irq = __get_PRIMASK(); __disable_irq()
#define UNLOCK() __set_PRIMASK(irq)
void IO_SetHID(uint8_t gpio) { LOCK(); hid=gpio; apply(); UNLOCK(); }
void IO_SetSerial(bool dtr, bool rts) { LOCK(); serial=(dtr?1:0)|(rts?2:0)|((dtr&&!rts)?4:0)|((!dtr&&rts)?8:0); apply(); UNLOCK(); }
void IO_SetVPTT(bool active) { LOCK(); vptt=active; apply(); UNLOCK(); }
void IO_SetFox(bool active) { LOCK(); fox=active; apply(); UNLOCK(); }
void IO_SetUART(bool active) { LOCK(); uart=active; apply(); UNLOCK(); }
void IO_SetUSBEnabled(bool enabled) {
    LOCK(); usbEnabled=enabled; if (!enabled) { hid=serial=vptt=0; } apply(); UNLOCK();
}
void IO_Shutdown(void) { LOCK(); shutdown=1; hid=serial=vptt=fox=0; apply(); UNLOCK(); }
bool IO_VPTTBlocked(void) {
    uint8_t mask=IO_VPTTMask();
    return mask && (shutdown || !usbEnabled || ((mask & ~(uartMask()|timedOut)) == 0));
}
void IO_Task(void) {
    static uint32_t last;
    uint32_t tick=HAL_GetTick();
    if (tick==last) return;
    last=tick;
    LOCK();
    uint32_t limit=settingsRegMap[EXP2_REG_TX_LIMIT_S];
    if (limit > 3600) limit=3600;
    if (limit) {
        uint32_t now=HAL_GetTick();
        for (unsigned i=0;i<2;i++) if ((lastApplied & (1U<<i)) &&
            (uint32_t)(now-started[i]) >= limit*1000U) timedOut |= 1U<<i;
    }
    apply();
    UNLOCK();
}

/* EXTI only acknowledges the GPIO event. HID task samples both actual pins and
   combines them with VCOS, avoiding lost/overwritten simultaneous button bits. */
void IO_IN_EXTI_ISR(void) { EXTI->PR = IO_IN_PIN_1_EXTI_PR | IO_IN_PIN_2_EXTI_PR; }
